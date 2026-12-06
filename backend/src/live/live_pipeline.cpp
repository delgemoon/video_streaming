#include "live/live_pipeline.hpp"
#include "core/log.hpp"

#include "core/util.hpp"
#include "live/rtsp_transport.hpp"
#include "media/gst_util.hpp"
#include "media/ladder.hpp"
#include "media/transcoder.hpp"
#include "observability/vsp_metrics.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <format>
#include <gst/app/gstappsink.h>
#include <gst/app/gstappsrc.h>
#include <gst/gst.h>
#include <gst/pbutils/pbutils.h>
#include <spdlog/spdlog.h>

namespace vsp {

using namespace std::chrono_literals;

// One muxed output (rendition) feeding a packager owned by the LiveOutput.
struct LivePipeline::Branch {
    Rendition rendition;
    std::shared_ptr<CmafPackager> packager;
    GstElement* appsink = nullptr;
    bool passthrough = false;
    std::atomic<uint64_t> out_frames{0};
    uint64_t last_out_frames = 0;
    std::atomic<double> out_fps{0};
    LivePipeline* owner = nullptr;
};

namespace {

constexpr size_t kFlvTagHeader = 11;
constexpr size_t kFlvPrevSize = 4;
constexpr uint64_t kBacklogDropBytes = 24ull * 1024 * 1024;
constexpr uint64_t kBacklogResumeBytes = 4ull * 1024 * 1024;

struct TagAlloc {
    GstBuffer* buffer = nullptr;
    GstMapInfo map{};
};

// Reference caps identifying our "decoded at wall clock" stamp meta.
GstCaps* decoded_stamp_caps() {
    static GstCaps* caps = gst_caps_new_empty_simple("timestamp/x-vsp-decoded-wall");
    return caps;
}

int64_t wall_ns() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::system_clock::now().time_since_epoch()).count();
}

GstFlowReturn on_new_sample(GstAppSink* sink, gpointer user) {
    auto* branch = static_cast<LivePipeline::Branch*>(user);
    GstSample* sample = gst_app_sink_pull_sample(sink);
    if (!sample) return GST_FLOW_OK;
    if (GstBuffer* buf = gst_sample_get_buffer(sample)) {
        GstMapInfo map;
        if (gst_buffer_map(buf, &map, GST_MAP_READ)) {
            branch->packager->feed(map.data, map.size);
            gst_buffer_unmap(buf, &map);
        }
    }
    gst_sample_unref(sample);
    return GST_FLOW_OK;
}

void put24(uint8_t* p, uint32_t v) { p[0] = (v >> 16) & 0xff; p[1] = (v >> 8) & 0xff; p[2] = v & 0xff; }
void put32(uint8_t* p, uint32_t v) { p[0] = v >> 24; put24(p + 1, v & 0xffffff); }

std::string caps_name(GstPad* pad) {
    gst::ptr<GstCaps> caps(gst_pad_get_current_caps(pad));
    if (!caps) caps.reset(gst_pad_query_caps(pad, nullptr));
    if (!caps || gst_caps_is_empty(caps.get()) || gst_caps_is_any(caps.get())) return {};
    return gst_structure_get_name(gst_caps_get_structure(caps.get(), 0));
}

std::string caps_str(GstPad* pad) {
    gst::ptr<GstCaps> caps(gst_pad_get_current_caps(pad));
    if (!caps) return "?";
    gchar* s = gst_caps_to_string(caps.get());
    std::string out = s ? s : "?";
    g_free(s);
    if (out.size() > 200) out = out.substr(0, 200) + "…";
    return out;
}

// RTP payload → (depayloader, output media type). Empty = unsupported.
std::pair<const char*, const char*> depay_for(const std::string& media, const std::string& enc) {
    if (media == "video") {
        if (enc == "H264") return {"rtph264depay", "video/x-h264"};
        if (enc == "H265") return {"rtph265depay", "video/x-h265"};
        if (enc == "MP4V-ES") return {"rtpmp4vdepay", "video/mpeg"};
        if (enc == "JPEG") return {"rtpjpegdepay", "image/jpeg"};
        if (enc == "VP8") return {"rtpvp8depay", "video/x-vp8"};
        if (enc == "VP9") return {"rtpvp9depay", "video/x-vp9"};
    } else if (media == "audio") {
        if (enc == "MPEG4-GENERIC") return {"rtpmp4gdepay", "audio/mpeg"};
        if (enc == "MP4A-LATM") return {"rtpmp4adepay", "audio/mpeg"};
        if (enc == "PCMA") return {"rtppcmadepay", "audio/x-alaw"};
        if (enc == "PCMU") return {"rtppcmudepay", "audio/x-mulaw"};
        if (enc == "OPUS") return {"rtpopusdepay", "audio/x-opus"};
        if (enc == "MPA") return {"rtpmpadepay", "audio/mpeg"};
        if (enc == "L16") return {"rtpL16depay", "audio/x-raw"};
        if (enc == "G726-32" || enc == "G726") return {"rtpg726depay", "audio/x-adpcm"};
    }
    return {nullptr, nullptr};
}

} // namespace

// ---------------------------------------------------------------------------------------------
// PtsRing / LatencyWindow

void LivePipeline::PtsRing::note(uint64_t pts, int64_t wall) {
    auto& s = slots[(pts / 1000) % N];   // ns → µs granularity spreads consecutive frames
    s.pts.store(pts, std::memory_order_relaxed);
    s.wall_ns.store(wall, std::memory_order_release);
}

int64_t LivePipeline::PtsRing::lookup(uint64_t pts) const {
    const auto& s = slots[(pts / 1000) % N];
    int64_t w = s.wall_ns.load(std::memory_order_acquire);
    return s.pts.load(std::memory_order_relaxed) == pts ? w : 0;
}

void LivePipeline::LatencyWindow::add(double x) {
    v[head] = x;
    head = (head + 1) % N;
    if (n < N) ++n;
    last = x;
    ++total;
}

StageLatency LivePipeline::LatencyWindow::snapshot() const {
    StageLatency s;
    s.samples = total;
    s.last_s = last;
    if (n) {
        std::array<double, N> tmp = v;
        auto mid = tmp.begin() + static_cast<std::ptrdiff_t>(n / 2);
        std::nth_element(tmp.begin(), mid, tmp.begin() + static_cast<std::ptrdiff_t>(n));
        s.p50_s = *mid;
    }
    return s;
}

// ---------------------------------------------------------------------------------------------

LivePipeline::LivePipeline(LivePipelineConfig cfg) : cfg_(std::move(cfg)) {
    if (!cfg_.output) throw std::invalid_argument("LivePipeline needs a LiveOutput");
}

LivePipeline::~LivePipeline() {
    stopping_ = true;
    if (pipeline_) gst_element_set_state(pipeline_, GST_STATE_NULL);
    if (bus_thread_.joinable()) {
        // The bus thread owns a shared_ptr to us; if it is releasing the last reference it cannot
        // join itself.
        if (bus_thread_.get_id() == std::this_thread::get_id()) bus_thread_.detach();
        else bus_thread_.join();
    }
    if (pipeline_) gst_object_unref(pipeline_);
}

LiveInfo LivePipeline::info() const {
    std::lock_guard lk(mu_);
    return info_;
}

std::vector<Rendition> LivePipeline::current_renditions() const {
    std::lock_guard lk(mu_);
    std::vector<Rendition> out;
    for (const auto& b : branches_) {
        Rendition r = b->rendition;
        auto st = b->packager->stats();
        r.codecs = st.codec;
        r.measured_bandwidth = st.peak_bandwidth;
        r.measured_avg_bandwidth = st.avg_bandwidth;
        out.push_back(r);
    }
    return out;
}

LiveStats LivePipeline::stats() const {
    LiveStats s;
    s.bytes_in = bytes_in_.load();
    s.video_frames = frames_.load();
    s.input_fps = s.encode_fps = fps_now_.load();
    s.gop_s = gop_s_.load();
    s.dropped_tags = dropped_.load();
    s.format_changes = format_changes_.load();
    s.first_frame_seen = first_frame_ms_.load() != 0;
    if (first_frame_ms_.load()) s.seconds_to_first_frame = (first_frame_ms_.load() - started_ms_) / 1000.0;
    if (cfg_.source == LiveSourceKind::Rtmp && src_) {
        guint64 lvl = 0;
        g_object_get(src_, "current-level-bytes", &lvl, nullptr);
        s.queued_bytes = lvl;
    }
    {
        std::lock_guard lk(mu_);
        s.nominal_fps = info_.fps;
        for (const auto& b : branches_) if (b->rendition.kind == "video") s.output_fps[b->rendition.name] = b->out_fps.load();
    }
    s.duration_s = cfg_.output->duration_s();
    {
        std::lock_guard lk(lat_mu_);
        for (const auto& [k, w] : latency_) s.latency[k] = w.snapshot();
    }
    return s;
}

void LivePipeline::event(const char* level, const std::string& msg, std::source_location location) {
    // the owner (LiveManager) logs + fans out events; log directly only when running standalone
    if (cfg_.on_event) {
        cfg_.on_event(level, msg, location);
        return;
    }
    const auto severity = std::string_view(level) == "error" ? spdlog::level::err
                        : std::string_view(level) == "warn" ? spdlog::level::warn : spdlog::level::info;
    spdlog::log(log::source(location), severity, "[live {}] {}", cfg_.name, msg);
}

void LivePipeline::describe(const std::string& line) {
    std::lock_guard lk(mu_);
    info_.pipeline.push_back(line);
}

void LivePipeline::observe_stage(const std::string& stage, const std::string& rendition, double s) {
    if (s < 0 || s > 60) return;
    metrics::M().live_stage_latency->with({cfg_.name, stage, rendition})->observe(s);
    std::lock_guard lk(lat_mu_);
    latency_[rendition.empty() ? stage : stage + "/" + rendition].add(s);
}

// ---------------------------------------------------------------------------------------------
// start / stop

void LivePipeline::start(StateFn on_state, EndFn on_end) {
    on_state_ = std::move(on_state);
    on_end_ = std::move(on_end);
    started_ms_ = util::now_ms();
    cfg_.output->begin_generation();

    pipeline_ = gst_pipeline_new(("live-" + cfg_.name).c_str());
    build_source();

    if (gst_element_set_state(pipeline_, GST_STATE_PLAYING) == GST_STATE_CHANGE_FAILURE)
        throw std::runtime_error("live pipeline refused to start");
    started_ = true;
    metrics::M().gst_pipelines->with({"live"})->inc();
    bus_thread_ = std::thread([self = shared_from_this()] { self->bus_loop(); });
    event("info", std::format("pipeline started ({} source, segment {}ms, passthrough {}, generation {})",
                              to_string(cfg_.source), cfg_.segment_ms, cfg_.passthrough, cfg_.output->attach_generation()));
}

void LivePipeline::build_source() {
    if (cfg_.source == LiveSourceKind::Rtmp) {
        src_ = gst::make("appsrc", "src");
        flvdemux_ = gst::make("flvdemux", "demux");
        gst::ptr<GstCaps> caps(gst_caps_new_empty_simple("video/x-flv"));
        g_object_set(src_, "caps", caps.get(), "stream-type", GST_APP_STREAM_TYPE_STREAM, "is-live", TRUE, "format",
                     GST_FORMAT_BYTES, "do-timestamp", FALSE, "block", FALSE, "max-bytes", guint64{0}, "emit-signals",
                     FALSE, nullptr);
        gst_bin_add_many(GST_BIN(pipeline_), src_, flvdemux_, nullptr);
        gst::link_or_throw(src_, flvdemux_);
        g_signal_connect(flvdemux_, "pad-added",
                         G_CALLBACK(+[](GstElement*, GstPad* pad, gpointer self) {
                             auto* p = static_cast<LivePipeline*>(self);
                             p->on_stream_pad(pad, caps_name(pad));
                         }),
                         this);
        describe("rtmp publisher → appsrc(FLV) → flvdemux");
        return;
    }

    // ---- RTSP
    src_ = gst::make("rtspsrc", "src");
    g_object_set(src_, "location", cfg_.rtsp_url.c_str(), "latency", cfg_.rtsp_latency_ms, "drop-on-latency", TRUE,
                 "is-live", TRUE, "do-rtcp", TRUE, "ntp-sync", FALSE, "add-reference-timestamp-meta", TRUE,
                 "timeout", guint64{cfg_.rtsp_timeout_s} * G_USEC_PER_SEC,
                 "tcp-timeout", guint64{cfg_.rtsp_timeout_s} * G_USEC_PER_SEC, "retry", 5u,
                 "teardown-timeout", guint64{500} * GST_MSECOND, nullptr);
    const auto protocols = rtsp_protocol_flags(cfg_.rtsp_transport);
    if (!protocols) throw std::invalid_argument("invalid RTSP transport: " + cfg_.rtsp_transport);
    gst_util_set_object_arg(G_OBJECT(src_), "protocols", std::string(*protocols).c_str());
    event("info", std::format("RTSP allowed transports: {} (GStreamer negotiation order: UDP, multicast, TCP)",
                              *protocols));
    gst_bin_add(GST_BIN(pipeline_), src_);
    g_signal_connect(src_, "pad-added",
                     G_CALLBACK(+[](GstElement*, GstPad* pad, gpointer self) {
                         static_cast<LivePipeline*>(self)->on_rtsp_pad(pad);
                     }),
                     this);
    // Accept video and audio streams only (ONVIF metadata, application/* etc. are declined).
    g_signal_connect(src_, "select-stream",
                     G_CALLBACK(+[](GstElement*, guint num, GstCaps* caps, gpointer self) -> gboolean {
                         const GstStructure* s = gst_caps_get_structure(caps, 0);
                         const gchar* media = gst_structure_get_string(s, "media");
                         const gchar* enc = gst_structure_get_string(s, "encoding-name");
                         bool ok = media && (g_str_equal(media, "video") || g_str_equal(media, "audio"));
                         auto* p = static_cast<LivePipeline*>(self);
                         p->event("info", std::format("rtsp stream #{} {} {} → {}", num, media ? media : "?",
                                                      enc ? enc : "?", ok ? "accepted" : "ignored"));
                         return ok;
                     }),
                     this);
    std::string safe_url = cfg_.rtsp_url;
    if (auto at = safe_url.find('@'); at != std::string::npos) {
        auto scheme = safe_url.find("://");
        if (scheme != std::string::npos) safe_url = safe_url.substr(0, scheme + 3) + "***@" + safe_url.substr(at + 1);
    }
    describe(std::format("rtspsrc({}, {}, latency {}ms)", safe_url, cfg_.rtsp_transport, cfg_.rtsp_latency_ms));
}

void LivePipeline::stop() {
    if (!started_ || stopping_.exchange(true)) return;
    event("info", "stopping");
    if (cfg_.source == LiveSourceKind::Rtmp && src_) gst_app_src_end_of_stream(GST_APP_SRC(src_));
    // RTSP: the bus loop sees stopping_ and tears the pipeline down.
}

void LivePipeline::fail(const std::string& why) {
    {
        std::lock_guard lk(mu_);
        if (error_.empty()) error_ = why;
    }
    stopping_ = true;
}

void LivePipeline::request_restart(const std::string& why) {
    {
        std::lock_guard lk(mu_);
        if (restart_reason_.empty()) restart_reason_ = why;
    }
    stopping_ = true;
}

// ---------------------------------------------------------------------------------------------
// rtmp::MediaSink — called on the RTMP I/O thread

rtmp::MessageBuffer LivePipeline::allocate(uint8_t, uint32_t len) {
    auto* a = new TagAlloc;
    a->buffer = gst_buffer_new_allocate(nullptr, kFlvTagHeader + len + kFlvPrevSize, nullptr);
    gst_buffer_map(a->buffer, &a->map, GST_MAP_WRITE);
    return rtmp::MessageBuffer{a->map.data + kFlvTagHeader, len, a};
}

void LivePipeline::on_media(uint8_t type, uint32_t ts, rtmp::MessageBuffer buf) {
    std::unique_ptr<TagAlloc> a(static_cast<TagAlloc*>(buf.user));
    uint8_t* p = a->map.data;
    p[0] = type;
    put24(p + 1, buf.length);
    put24(p + 4, ts & 0xffffff);
    p[7] = (ts >> 24) & 0xff;
    put24(p + 8, 0);
    put32(p + kFlvTagHeader + buf.length, static_cast<uint32_t>(kFlvTagHeader + buf.length));
    gst_buffer_unmap(a->buffer, &a->map);
    bytes_in_ += buf.length;

    // Overload protection: drop whole tags until the next keyframe if the encoders fall behind.
    static thread_local bool dropping = false;
    if (src_) {
        guint64 lvl = 0;
        g_object_get(src_, "current-level-bytes", &lvl, nullptr);
        if (!dropping && lvl > kBacklogDropBytes) {
            dropping = true;
            event("warn", std::format("encoder backlog {} MiB, dropping until next keyframe", lvl >> 20));
        }
        if (dropping) {
            bool key = type == 9 && buf.length > 0 && ((buf.data[0] >> 4) & 0x7) == 1;
            if (key && lvl < kBacklogResumeBytes) dropping = false;
            else {
                ++dropped_;
                metrics::M().live_dropped_tags_total->with({cfg_.name})->inc();
                gst_buffer_unref(a->buffer);
                return;
            }
        }
    }
    push_tag(a->buffer);
}

void LivePipeline::on_data(uint32_t ts, const uint8_t* amf, size_t len) {
    // Only the first onMetaData is forwarded: flvdemux (1.28) re-initialises its tracks on every
    // metadata tag and drops the AAC codec data, which silences the audio from then on.
    if (metadata_sent_.exchange(true)) return;
    GstBuffer* b = gst_buffer_new_allocate(nullptr, kFlvTagHeader + len + kFlvPrevSize, nullptr);
    GstMapInfo m;
    gst_buffer_map(b, &m, GST_MAP_WRITE);
    m.data[0] = 18;
    put24(m.data + 1, static_cast<uint32_t>(len));
    put24(m.data + 4, ts & 0xffffff);
    m.data[7] = (ts >> 24) & 0xff;
    put24(m.data + 8, 0);
    std::memcpy(m.data + kFlvTagHeader, amf, len);
    put32(m.data + kFlvTagHeader + len, static_cast<uint32_t>(kFlvTagHeader + len));
    gst_buffer_unmap(b, &m);
    push_tag(b);
}

void LivePipeline::on_end(const std::string& reason) {
    event("info", "publisher ended: " + reason);
    stop();
}

void LivePipeline::push_flv_header() {
    static const uint8_t hdr[13] = {'F', 'L', 'V', 1, 0x05, 0, 0, 0, 9, 0, 0, 0, 0};
    if (const char* dir = std::getenv("VSP_DUMP_FLV_DIR")) {
        dump_ = std::make_unique<std::ofstream>(std::filesystem::path(dir) / (cfg_.name + ".flv"), std::ios::binary);
        dump_->write(reinterpret_cast<const char*>(hdr), sizeof hdr);
    }
    gst_app_src_push_buffer(GST_APP_SRC(src_), gst_buffer_new_memdup(hdr, sizeof hdr));
}

void LivePipeline::push_tag(GstBuffer* tag) {
    if (!started_ || stopping_ || cfg_.source != LiveSourceKind::Rtmp) {
        gst_buffer_unref(tag);
        return;
    }
    if (!header_sent_.exchange(true)) push_flv_header();
    if (dump_) {
        GstMapInfo m;
        if (gst_buffer_map(tag, &m, GST_MAP_READ)) {
            dump_->write(reinterpret_cast<const char*>(m.data), static_cast<std::streamsize>(m.size));
            gst_buffer_unmap(tag, &m);
        }
    }
    gst_app_src_push_buffer(GST_APP_SRC(src_), tag);
}

// ---------------------------------------------------------------------------------------------
// dynamic graph construction (GStreamer streaming threads)

void LivePipeline::on_rtsp_pad(GstPad* pad) {
    gst::ptr<GstCaps> caps(gst_pad_get_current_caps(pad));
    if (!caps) caps.reset(gst_pad_query_caps(pad, nullptr));
    if (!caps || gst_caps_is_empty(caps.get())) return;
    const GstStructure* s = gst_caps_get_structure(caps.get(), 0);
    if (!gst_structure_has_name(s, "application/x-rtp")) return;
    const gchar* media = gst_structure_get_string(s, "media");
    const gchar* enc = gst_structure_get_string(s, "encoding-name");
    int clock = 0;
    gst_structure_get_int(s, "clock-rate", &clock);
    auto [depay_name, out_type] = depay_for(media ? media : "", enc ? enc : "");
    if (!depay_name) {
        event("warn", std::format("unsupported RTP payload {} {} — ignored", media ? media : "?", enc ? enc : "?"));
        return;
    }
    if (!gst::has_factory(depay_name)) {
        event("warn", std::format("depayloader {} not installed — {} ignored", depay_name, enc));
        return;
    }
    GstElement* depay = gst::make(depay_name, std::string("depay_") + (media ? media : "x"));
    gst_bin_add(GST_BIN(pipeline_), depay);
    gst_element_sync_state_with_parent(depay);
    gst::ptr<GstPad> sink(gst_element_get_static_pad(depay, "sink"));
    if (GST_PAD_LINK_FAILED(gst_pad_link(pad, sink.get()))) {
        event("error", std::format("cannot link rtspsrc {} pad to {}", media, depay_name));
        return;
    }
    describe(std::format("rtspsrc[{} {} @{}Hz] → {}", media, enc, clock, depay_name));
    event("info", std::format("rtsp {} stream: {} ({} Hz) via {}", media, enc, clock, depay_name));
    gst::ptr<GstPad> src(gst_element_get_static_pad(depay, "src"));
    on_stream_pad(src.get(), out_type);
}

void LivePipeline::on_stream_pad(GstPad* pad, const std::string& name) {
    SPDLOG_DEBUG("[live {}] stream pad {} ({})", cfg_.name, GST_PAD_NAME(pad), name);

    if (name.starts_with("video/") || name.starts_with("image/")) {
        if (video_built_.exchange(true)) {
            event("warn", "second video track ignored");
            return;
        }
        GstElement* q = gst::make("queue", "vq_in");
        g_object_set(q, "max-size-buffers", 0u, "max-size-bytes", 0u, "max-size-time", guint64{2} * GST_SECOND, nullptr);
        GstElement* parse = nullptr;
        GstElement* vcaps = gst::make("capsfilter", "vcaps_in");
        video_is_h264_ = name == "video/x-h264";
        video_is_h265_ = name == "video/x-h265";
        std::string chain;
        if (video_is_h264_) {
            parse = gst::make("h264parse", "vparse");
            g_object_set(parse, "config-interval", -1, nullptr);   // SPS/PPS before every keyframe (passthrough)
            gst::set_caps(vcaps, "video/x-h264,stream-format=avc,alignment=au");
            chain = "h264parse(config-interval=-1) → caps(avc,au)";
        } else if (video_is_h265_) {
            parse = gst::make("h265parse", "vparse");
            g_object_set(parse, "config-interval", -1, nullptr);
            gst::set_caps(vcaps, "video/x-h265,stream-format=hvc1,alignment=au");
            chain = "h265parse(config-interval=-1) → caps(hvc1,au)";
        } else {
            parse = gst::make("identity", "vparse");
            gst::set_caps(vcaps, "ANY");
            chain = "identity";
        }
        video_tee_ = gst::make("tee", "vtee");
        g_object_set(video_tee_, "allow-not-linked", TRUE, nullptr);
        gst_bin_add_many(GST_BIN(pipeline_), q, parse, vcaps, video_tee_, nullptr);
        gst::link_chain(q, parse, vcaps, video_tee_);
        for (GstElement* e : {q, parse, vcaps, video_tee_}) gst_element_sync_state_with_parent(e);
        describe(std::format("[{}] → queue → {} → tee[video]", name, chain));
        install_ingress_probe(video_tee_);

        // Caps probe stays armed: first caps build the branches, later ones are format changes.
        gst::ptr<GstPad> src(gst_element_get_static_pad(vcaps, "src"));
        gst_pad_add_probe(
            src.get(), GST_PAD_PROBE_TYPE_EVENT_DOWNSTREAM,
            +[](GstPad* p, GstPadProbeInfo* info, gpointer self) -> GstPadProbeReturn {
                if (GST_EVENT_TYPE(GST_PAD_PROBE_INFO_EVENT(info)) != GST_EVENT_CAPS) return GST_PAD_PROBE_OK;
                auto* lp = static_cast<LivePipeline*>(self);
                bool first;
                {
                    std::lock_guard lk(lp->mu_);
                    first = lp->info_.width == 0;
                }
                lp->on_video_caps(p, first);
                return GST_PAD_PROBE_OK;
            },
            this, nullptr);

        gst::ptr<GstPad> sink(gst_element_get_static_pad(q, "sink"));
        gst_pad_link(pad, sink.get());
        return;
    }

    if (name.starts_with("audio/")) {
        if (audio_built_.exchange(true)) {
            event("warn", "second audio track ignored");
            return;
        }
        GstElement* q = gst::make("queue", "aq_in");
        g_object_set(q, "max-size-buffers", 0u, "max-size-bytes", 0u, "max-size-time", guint64{2} * GST_SECOND, nullptr);
        gst_bin_add(GST_BIN(pipeline_), q);
        gst_element_sync_state_with_parent(q);
        gst::ptr<GstPad> sink(gst_element_get_static_pad(q, "sink"));
        gst_pad_link(pad, sink.get());
        if (cfg_.source == LiveSourceKind::Rtsp) {
            gst_pad_add_probe(
                sink.get(), GST_PAD_PROBE_TYPE_BUFFER,
                +[](GstPad*, GstPadProbeInfo* info, gpointer selfp) -> GstPadProbeReturn {
                    static_cast<LivePipeline*>(selfp)->bytes_in_ += gst_buffer_get_size(GST_PAD_PROBE_INFO_BUFFER(info));
                    return GST_PAD_PROBE_OK;
                },
                this, nullptr);
        }

        bool aac = name == "audio/mpeg";
        {
            std::lock_guard lk(mu_);
            info_.has_audio = true;
            info_.audio_codec = aac ? "AAC" : name;
        }
        GstElement* tail = q;
        std::string chain = "queue";
        if (!aac) {
            GstElement* dec = gst::make("decodebin3", "adec");
            GstElement* conv = gst::make("audioconvert", "aconv");
            GstElement* res = gst::make("audioresample", "ares");
            GstElement* caps = gst::make("capsfilter", "acaps");
            GstElement* enc = gst::make(cfg_.audio_encoder.c_str(), "aenc");
            gst::set_caps(caps, "audio/x-raw,rate=48000,channels=2");
            configure_audio_encoder(enc, cfg_.audio_encoder, cfg_.audio_bitrate_kbps);
            gst_bin_add_many(GST_BIN(pipeline_), dec, conv, res, caps, enc, nullptr);
            gst::link_or_throw(q, dec);
            gst::link_chain(conv, res, caps, enc);
            g_signal_connect(dec, "pad-added",
                             G_CALLBACK(+[](GstElement*, GstPad* p, gpointer convp) {
                                 gst::ptr<GstPad> s(gst_element_get_static_pad(static_cast<GstElement*>(convp), "sink"));
                                 if (!gst_pad_is_linked(s.get())) gst_pad_link(p, s.get());
                             }),
                             conv);
            for (GstElement* e : {dec, conv, res, caps, enc}) gst_element_sync_state_with_parent(e);
            tail = enc;
            chain += std::format(" → decodebin3 → audioconvert → audioresample(48k/2ch) → {}({}kbps)",
                                 cfg_.audio_encoder, cfg_.audio_bitrate_kbps);
        }
        GstElement* aparse = gst::make("aacparse", "aparse");
        gst_bin_add(GST_BIN(pipeline_), aparse);
        gst::link_or_throw(tail, aparse);
        gst_element_sync_state_with_parent(aparse);
        chain += " → aacparse";

        Rendition a;
        a.name = "audio";
        a.kind = "audio";
        a.bitrate_kbps = cfg_.audio_bitrate_kbps;
        a.path = "a_" + std::to_string(cfg_.audio_bitrate_kbps) + "k";
        add_mux_branch("audio", a, aparse, "audio_%u", false);
        describe(std::format("[{}] → {} → mp4mux → packager {}", name, chain, a.path));
        event("info", std::format("audio: {}{}", aac ? "AAC" : name, aac ? " (remuxed)" : " (re-encoded to AAC)"));
        return;
    }
    event("info", "ignoring stream " + name);
}

// Ingress probe on the video tee: counts frames, measures fps / GOP, stamps arrival time for the
// packagers (e2e latency) and the PTS ring (decode latency), and reads RTCP-derived reference
// timestamps for camera→server network latency when the source provides them.
void LivePipeline::install_ingress_probe(GstElement* tee) {
    gst::ptr<GstPad> tsink(gst_element_get_static_pad(tee, "sink"));
    gst_pad_add_probe(
        tsink.get(), GST_PAD_PROBE_TYPE_BUFFER,
        +[](GstPad*, GstPadProbeInfo* info, gpointer selfp) -> GstPadProbeReturn {
            auto* self = static_cast<LivePipeline*>(selfp);
            GstBuffer* buf = GST_PAD_PROBE_INFO_BUFFER(info);
            const int64_t now_ms = util::now_ms();
            const int64_t now_ns = wall_ns();
            self->frames_.fetch_add(1, std::memory_order_relaxed);
            self->last_frame_ms_.store(now_ms, std::memory_order_relaxed);
            if (self->cfg_.source == LiveSourceKind::Rtsp) self->bytes_in_ += gst_buffer_get_size(buf);
            int64_t expected = 0;
            if (self->first_frame_ms_.compare_exchange_strong(expected, now_ms)) {
                double secs = (now_ms - self->started_ms_) / 1000.0;
                metrics::M().live_connect_duration->with({to_string(self->cfg_.source)})->observe(secs);
                self->event("info", std::format("first video frame after {:.2f}s", secs));
            }
            if (GST_BUFFER_PTS_IS_VALID(buf)) self->ingress_ring_.note(GST_BUFFER_PTS(buf), now_ns);
            {
                std::lock_guard lk(self->mu_);
                for (auto& b : self->branches_) b->packager->note_input_arrival(now_ns / 1000);
            }
            if (!GST_BUFFER_FLAG_IS_SET(buf, GST_BUFFER_FLAG_DELTA_UNIT)) {
                int64_t prev = self->last_keyframe_ns_.exchange(now_ns);
                if (prev) {
                    double gop = (now_ns - prev) / 1e9;
                    self->gop_s_.store(gop);
                    metrics::M().live_source_gop_seconds->with({self->cfg_.name})->set(gop);
                }
            }
            // RFC 7273 / RTCP SR reference timestamp (rtspsrc add-reference-timestamp-meta)
            if (self->cfg_.source == LiveSourceKind::Rtsp) {
                static GstCaps* ntp_caps = gst_caps_new_empty_simple("timestamp/x-ntp");
                static GstCaps* unix_caps = gst_caps_new_empty_simple("timestamp/x-unix");
                if (GstReferenceTimestampMeta* m = gst_buffer_get_reference_timestamp_meta(buf, unix_caps)) {
                    double lat = (now_ns - static_cast<int64_t>(m->timestamp)) / 1e9;
                    if (lat > -1 && lat < 10) self->observe_stage("network", "", std::max(0.0, lat));
                } else if (GstReferenceTimestampMeta* mn = gst_buffer_get_reference_timestamp_meta(buf, ntp_caps)) {
                    // NTP epoch 1900 → unix: subtract 70 years in ns
                    constexpr int64_t kNtpToUnixNs = 2208988800LL * 1000000000LL;
                    double lat = (now_ns - (static_cast<int64_t>(mn->timestamp) - kNtpToUnixNs)) / 1e9;
                    if (lat > -1 && lat < 10) self->observe_stage("network", "", std::max(0.0, lat));
                }
            }
            return GST_PAD_PROBE_OK;
        },
        this, nullptr);
}

void LivePipeline::on_video_caps(GstPad* src, bool first) {
    gst::ptr<GstCaps> caps(gst_pad_get_current_caps(src));
    if (!caps) return;
    const GstStructure* s = gst_caps_get_structure(caps.get(), 0);
    int w = 0, h = 0, fn = 0, fd = 1;
    gst_structure_get_int(s, "width", &w);
    gst_structure_get_int(s, "height", &h);
    gst_structure_get_fraction(s, "framerate", &fn, &fd);
    if (w <= 0 || h <= 0) {
        if (first) event("warn", "video caps without dimensions: " + caps_str(src));
        return;
    }
    double fps = fd > 0 && fn > 0 ? static_cast<double>(fn) / fd : 0;
    gchar* desc = gst_pb_utils_get_codec_description(caps.get());
    std::string codec = desc ? desc : gst_structure_get_name(s);
    g_free(desc);

    if (first) {
        {
            std::lock_guard lk(mu_);
            info_.width = w;
            info_.height = h;
            info_.fps = fps;
            info_.video_codec = codec;
        }
        metrics::M().live_source_width->with({cfg_.name})->set(w);
        metrics::M().live_source_height->with({cfg_.name})->set(h);
        metrics::M().live_nominal_fps->with({cfg_.name})->set(fps);
        event("info", std::format("video {}x{} @ {}/{} fps, {}", w, h, fn, fd, codec));
        try {
            build_video_branches(w, h, fn, fd);
        } catch (const std::exception& e) {
            fail(std::string("cannot build live branches: ") + e.what());
        }
        return;
    }

    // ---- mid-stream caps change
    int ow, oh;
    double ofps;
    std::string ocodec;
    {
        std::lock_guard lk(mu_);
        ow = info_.width;
        oh = info_.height;
        ofps = info_.fps;
        ocodec = info_.video_codec;
    }
    if (ow == w && oh == h && ocodec == codec && std::fabs(ofps - fps) < 0.01) return;   // benign re-announce
    ++format_changes_;
    if (ow != w || oh != h || ocodec != codec) {
        const char* kind = ocodec != codec ? "codec" : "resolution";
        metrics::M().live_format_changes_total->with({cfg_.name, kind})->inc();
        event("warn", std::format("source {} changed {}x{} {} → {}x{} {}; rebuilding pipeline", kind, ow, oh, ocodec,
                                  w, h, codec));
        // Passthrough muxers cannot follow a resolution/codec change; rebuild with a discontinuity.
        request_restart(std::format("{} changed to {}x{} {}", kind, w, h, codec));
        return;
    }
    metrics::M().live_format_changes_total->with({cfg_.name, "framerate"})->inc();
    metrics::M().live_nominal_fps->with({cfg_.name})->set(fps);
    {
        std::lock_guard lk(mu_);
        info_.fps = fps;
    }
    event("info", std::format("source frame rate changed {:.3g} → {:.3g} fps", ofps, fps));
    if (on_state_) on_state_(info());
}

LivePipeline::Branch* LivePipeline::add_mux_branch(const std::string& rendition_name, Rendition rendition,
                                                   GstElement* upstream, const char* mux_pad_template,
                                                   bool passthrough) {
    auto b = std::make_unique<Branch>();
    b->rendition = std::move(rendition);
    b->passthrough = passthrough;
    b->owner = this;
    b->packager = cfg_.output->attach(b->rendition);
    {
        const std::string rn = b->rendition.name;
        b->packager->set_part_latency_listener([this, rn](double e2e, double pkg) {
            if (e2e >= 0) observe_stage("e2e", rn, e2e);
            if (pkg >= 0) observe_stage("package", rn, pkg);
        });
    }

    GstElement* q = gst::make("queue", "mq_" + rendition_name);
    GstElement* mux = gst::make("mp4mux", "mux_" + rendition_name);
    GstElement* sink = gst::make("appsink", "sink_" + rendition_name);
    g_object_set(q, "max-size-buffers", 0u, "max-size-bytes", 0u, "max-size-time", guint64{3} * GST_SECOND, nullptr);
    // mp4mux fragments at the LL-HLS part cadence owned by the output
    g_object_set(mux, "fragment-duration", static_cast<guint>(cfg_.output->part_ms()), "streamable", TRUE, nullptr);
    g_object_set(sink, "sync", FALSE, "async", FALSE, "max-buffers", 64u, "emit-signals", FALSE, nullptr);
    GstAppSinkCallbacks cbs{};
    cbs.new_sample = on_new_sample;
    gst_app_sink_set_callbacks(GST_APP_SINK(sink), &cbs, b.get(), nullptr);
    gst_bin_add_many(GST_BIN(pipeline_), q, mux, sink, nullptr);
    gst::link_or_throw(upstream, q);
    if (!gst_element_link_pads(q, "src", mux, mux_pad_template))
        throw std::runtime_error("cannot link " + rendition_name + " to mp4mux");
    gst::link_or_throw(mux, sink);

    // mux-input probe: encode latency (video) + timestamp for packaging latency
    gst::ptr<GstPad> qsink(gst_element_get_static_pad(q, "sink"));
    gst_pad_add_probe(
        qsink.get(), GST_PAD_PROBE_TYPE_BUFFER,
        +[](GstPad*, GstPadProbeInfo* info, gpointer bp) -> GstPadProbeReturn {
            auto* br = static_cast<Branch*>(bp);
            GstBuffer* buf = GST_PAD_PROBE_INFO_BUFFER(info);
            const int64_t now_ns = wall_ns();
            br->packager->note_mux_input(now_ns / 1000);
            if (br->rendition.kind == "video") {
                br->out_frames.fetch_add(1, std::memory_order_relaxed);
                if (!br->passthrough) {
                    if (GstReferenceTimestampMeta* m = gst_buffer_get_reference_timestamp_meta(buf, decoded_stamp_caps()))
                        br->owner->observe_stage("encode", br->rendition.name, (now_ns - static_cast<int64_t>(m->timestamp)) / 1e9);
                }
            }
            return GST_PAD_PROBE_OK;
        },
        b.get(), nullptr);

    for (GstElement* e : {q, mux, sink}) gst_element_sync_state_with_parent(e);
    b->appsink = sink;
    Branch* raw = b.get();
    std::lock_guard lk(mu_);
    branches_.push_back(std::move(b));
    return raw;
}

void LivePipeline::build_video_branches(int width, int height, int fps_n, int fps_d) {
    double fps = cfg_.output_fps ? cfg_.output_fps : fps_d > 0 && fps_n > 0 ? static_cast<double>(fps_n) / fps_d : 30.0;
    if (fps > 60) fps = 60;
    const int gop = std::max(1, static_cast<int>(std::lround(fps * cfg_.segment_ms / 1000.0)));
    const bool custom_output = cfg_.output_height || cfg_.output_fps || !cfg_.output_variants.empty();
    const bool can_passthrough = !custom_output && cfg_.passthrough && (video_is_h264_.load() || video_is_h265_.load());

    if (can_passthrough) {
        Rendition r;
        r.name = "source";
        r.kind = "video";
        r.width = width;
        r.height = height;
        r.bitrate_kbps = 0;
        r.path = "v_source";
        add_mux_branch("source", r, video_tee_, "video_%u", true);
        describe(std::format("tee[video] → queue → mp4mux → packager v_source (passthrough {})",
                             video_is_h265_ ? "HEVC" : "H.264"));
    }

    ProbeResult pr;
    pr.width = width;
    pr.height = height;
    pr.fps_n = fps_n;
    pr.fps_d = fps_d > 0 ? fps_d : 1;
    pr.has_video = true;
    TranscodeOptions opts;
    opts.renditions = cfg_.renditions;
    std::vector<Rendition> tiers;
    if (!cfg_.output_variants.empty()) {
        for (const auto& variant : cfg_.output_variants) {
            Rendition r;
            r.height = static_cast<int>(variant.height);
            r.width = std::max(2, static_cast<int>(std::lround(static_cast<double>(width) * r.height / height / 2.0)) * 2);
            r.fps = variant.fps;
            r.name = std::format("{}p_{}fps", variant.height, variant.fps);
            r.path = "v_" + r.name;
            r.kind = "video";
            r.bitrate_kbps = static_cast<unsigned>(std::clamp(
                (r.height * r.height * 0.0035 + 300.0) * r.fps / 30.0, 300.0, 8000.0));
            tiers.push_back(r);
        }
    } else if (custom_output) {
        Rendition r;
        r.height = cfg_.output_height ? static_cast<int>(cfg_.output_height) : height;
        r.width = std::max(2, static_cast<int>(std::lround(static_cast<double>(width) * r.height / height / 2.0)) * 2);
        r.name = std::format("{}p", r.height);
        r.kind = "video";
        r.fps = cfg_.output_fps;
        r.bitrate_kbps = static_cast<unsigned>(std::clamp(r.height * r.height * 0.0035 + 300.0, 300.0, 8000.0));
        r.path = "v_" + r.name;
        tiers.push_back(r);
    } else {
        for (auto& r : build_renditions(pr, opts, cfg_.audio_bitrate_kbps)) {
            if (r.kind != "video") continue;
            if (can_passthrough && r.height >= height) continue;
            tiers.push_back(r);
        }
    }
    if (!can_passthrough && tiers.empty()) {
        Rendition r;
        r.name = std::format("{}p", height);
        r.kind = "video";
        r.width = width;
        r.height = height;
        r.bitrate_kbps = static_cast<unsigned>(std::clamp(height * height * 0.0035 + 300.0, 300.0, 8000.0));
        r.path = "v_" + r.name;
        tiers.push_back(r);
    }

    if (!tiers.empty()) {
        GstElement* q = gst::make("queue", "dq");
        g_object_set(q, "max-size-buffers", 0u, "max-size-bytes", 0u, "max-size-time", guint64{2} * GST_SECOND, nullptr);
        GstElement* dec = gst::make("decodebin3", "vdec");
        GstElement* conv = gst::make("videoconvert", "vconv");
        GstElement* rcaps = gst::make("capsfilter", "rcaps");
        raw_tee_ = gst::make("tee", "rtee");
        g_object_set(conv, "n-threads", 4u, nullptr);
        g_object_set(raw_tee_, "allow-not-linked", TRUE, nullptr);
        gst::set_caps(rcaps, std::format("video/x-raw,format={}", cfg_.encoder.raw_format));
        gst_bin_add_many(GST_BIN(pipeline_), q, dec, conv, rcaps, raw_tee_, nullptr);
        gst::link_or_throw(video_tee_, q);
        gst::link_or_throw(q, dec);
        g_signal_connect(dec, "pad-added",
                         G_CALLBACK(+[](GstElement* db, GstPad* p, gpointer selfp) {
                             auto* self = static_cast<LivePipeline*>(selfp);
                             GstElement* conv = gst_bin_get_by_name(GST_BIN(self->pipeline_), "vconv");
                             gst::ptr<GstPad> s(gst_element_get_static_pad(conv, "sink"));
                             if (!gst_pad_is_linked(s.get())) gst_pad_link(p, s.get());
                             gst_object_unref(conv);
                             GstIterator* it = gst_bin_iterate_recurse(GST_BIN(db));
                             GValue v = G_VALUE_INIT;
                             while (gst_iterator_next(it, &v) == GST_ITERATOR_OK) {
                                 auto* e = GST_ELEMENT(g_value_get_object(&v));
                                 if (GstElementFactory* f = gst_element_get_factory(e)) {
                                     const gchar* klass = gst_element_factory_get_metadata(f, GST_ELEMENT_METADATA_KLASS);
                                     if (klass && g_strrstr(klass, "Decoder/Video")) {
                                         std::string name = gst_plugin_feature_get_name(GST_PLUGIN_FEATURE(f));
                                         {
                                             std::lock_guard lk(self->mu_);
                                             self->info_.decoder = name;
                                         }
                                         self->event("info", "video decoder: " + name);
                                     }
                                 }
                                 g_value_reset(&v);
                             }
                             g_value_unset(&v);
                             gst_iterator_free(it);
                         }),
                         this);
        gst::link_chain(conv, rcaps, raw_tee_);
        // decode-stage probe on the raw tee input
        gst::ptr<GstPad> rsink(gst_element_get_static_pad(raw_tee_, "sink"));
        gst_pad_add_probe(
            rsink.get(), GST_PAD_PROBE_TYPE_BUFFER,
            +[](GstPad*, GstPadProbeInfo* info, gpointer selfp) -> GstPadProbeReturn {
                auto* self = static_cast<LivePipeline*>(selfp);
                GstBuffer* buf = GST_PAD_PROBE_INFO_BUFFER(info);
                if (!GST_BUFFER_PTS_IS_VALID(buf)) return GST_PAD_PROBE_OK;
                const int64_t now = wall_ns();
                const uint64_t pts = GST_BUFFER_PTS(buf);
                if (int64_t t0 = self->ingress_ring_.lookup(pts)) self->observe_stage("decode", "", (now - t0) / 1e9);
                // Encoders re-base PTS, so a PTS lookup downstream is unreliable; attach the wall
                // clock as a reference-timestamp meta, which GstVideoEncoder copies to its output.
                buf = gst_buffer_make_writable(buf);
                GST_PAD_PROBE_INFO_DATA(info) = buf;
                gst_buffer_add_reference_timestamp_meta(buf, decoded_stamp_caps(), static_cast<GstClockTime>(now),
                                                        GST_CLOCK_TIME_NONE);
                return GST_PAD_PROBE_OK;
            },
            this, nullptr);
        for (GstElement* e : {q, dec, conv, rcaps, raw_tee_}) gst_element_sync_state_with_parent(e);
        describe(std::format("tee[video] → queue → decodebin3 → videoconvert({}) → tee[raw]", cfg_.encoder.raw_format));

        for (const auto& r : tiers) {
            const auto fixed_fps = static_cast<unsigned>(r.fps);
            const int rendition_gop = fixed_fps ? std::max(1, static_cast<int>(
                std::lround(r.fps * cfg_.segment_ms / 1000.0))) : gop;
            GstElement* eq = gst::make("queue", "q_" + r.name);
            GstElement* scale = gst::make("videoscale", "scale_" + r.name);
            GstElement* rate = fixed_fps ? gst::make("videorate", "rate_" + r.name) : nullptr;
            GstElement* scaps = gst::make("capsfilter", "scaps_" + r.name);
            GstElement* enc = gst::make(cfg_.encoder.element.c_str(), "enc_" + r.name);
            GstElement* ecaps = gst::make("capsfilter", "ecaps_" + r.name);
            GstElement* parse = gst::make("h264parse", "parse_" + r.name);
            GstElement* pcaps = gst::make("capsfilter", "pcaps_" + r.name);
            g_object_set(eq, "max-size-buffers", 0u, "max-size-bytes", 0u, "max-size-time", guint64{1} * GST_SECOND, nullptr);
            g_object_set(scale, "method", 1, "add-borders", FALSE, "n-threads", 2u, nullptr);
            std::string caps = std::format("video/x-raw,width={},height={},pixel-aspect-ratio=1/1", r.width, r.height);
            if (fixed_fps) caps += std::format(",framerate={}/1", fixed_fps);
            gst::set_caps(scaps, caps);
            configure_video_encoder(enc, cfg_.encoder, r.bitrate_kbps, rendition_gop, /*low_latency=*/true);
            gst::set_caps(ecaps, cfg_.encoder.hardware || cfg_.encoder.element == "x264enc" ? "video/x-h264,profile=high"
                                                                                           : "video/x-h264");
            gst::set_caps(pcaps, "video/x-h264,stream-format=avc,alignment=au");
            gst_bin_add_many(GST_BIN(pipeline_), eq, scale, scaps, enc, ecaps, parse, pcaps, nullptr);
            if (rate) gst_bin_add(GST_BIN(pipeline_), rate);
            gst::link_or_throw(raw_tee_, eq);
            if (rate) gst::link_chain(eq, scale, rate, scaps, enc, ecaps, parse, pcaps);
            else gst::link_chain(eq, scale, scaps, enc, ecaps, parse, pcaps);
            for (GstElement* e : {eq, scale, scaps, enc, ecaps, parse, pcaps}) gst_element_sync_state_with_parent(e);
            if (rate) gst_element_sync_state_with_parent(rate);
            add_mux_branch(r.name, r, pcaps, "video_%u", false);
            describe(std::format("tee[raw] → videoscale({}x{}){} → {}({} kbps, gop {}) → h264parse → mp4mux → packager {}",
                                 r.width, r.height, fixed_fps ? std::format(" → videorate({} fps)", fixed_fps) : "",
                                 cfg_.encoder.element, r.bitrate_kbps, rendition_gop, r.path));
        }
        event("info", std::format("{} ABR tier(s) encoded with {}", tiers.size(), cfg_.encoder.element));
    }

    // Dump the graph when GST_DEBUG_DUMP_DOT_DIR is set (no-op otherwise).
    GST_DEBUG_BIN_TO_DOT_FILE(GST_BIN(pipeline_), GST_DEBUG_GRAPH_SHOW_ALL, ("live-" + cfg_.name).c_str());
    {
        std::lock_guard lk(mu_);
        for (const auto& line : info_.pipeline) SPDLOG_INFO("[live {}]   {}", cfg_.name, line);
    }
}

// ---------------------------------------------------------------------------------------------

void LivePipeline::publish_master(bool measured) {
    std::vector<Rendition> rends;
    {
        std::lock_guard lk(mu_);
        for (const auto& b : branches_) {
            auto st = b->packager->stats();
            if (!st.has_init) continue;
            Rendition r = b->rendition;
            r.codecs = st.codec;
            if (measured || b->passthrough || r.bitrate_kbps == 0) {
                r.measured_bandwidth = st.peak_bandwidth;
                r.measured_avg_bandwidth = st.avg_bandwidth;
            }
            if (b->passthrough && r.measured_bandwidth == 0) r.measured_bandwidth = r.measured_avg_bandwidth = 6'000'000;
            rends.push_back(r);
        }
    }
    if (rends.empty()) return;
    double fps;
    {
        std::lock_guard lk(mu_);
        fps = info_.fps;
    }
    write_master_playlist(cfg_.output->dir(), rends, cfg_.output_fps ? cfg_.output_fps : fps);
    LiveInfo snapshot;
    {
        std::lock_guard lk(mu_);
        info_.renditions = rends;
        info_.master_ready = true;
        snapshot = info_;
    }
    if (on_state_) on_state_(snapshot);
}

void LivePipeline::bus_loop() {
    gst::ptr<GstBus> bus(gst_element_get_bus(pipeline_));
    auto last_tick = std::chrono::steady_clock::now();
    auto last_master = last_tick;
    uint64_t last_frames = 0;
    size_t published_branches = 0;
    bool eos = false;
    auto stop_requested_at = std::chrono::steady_clock::time_point::min();

    while (!eos) {
        GstMessage* msg = gst_bus_timed_pop_filtered(
            bus.get(), 200 * GST_MSECOND,
            static_cast<GstMessageType>(GST_MESSAGE_EOS | GST_MESSAGE_ERROR | GST_MESSAGE_WARNING |
                                        GST_MESSAGE_ELEMENT));
        if (msg) {
            switch (GST_MESSAGE_TYPE(msg)) {
            case GST_MESSAGE_EOS:
                eos = true;
                if (!stopping_) event("info", "source signalled end of stream");
                break;
            case GST_MESSAGE_ERROR: {
                metrics::M().gst_errors_total->with({"live"})->inc();
                // short message for state/events; the GStreamer debug detail goes to the log only
                GError* err = nullptr;
                gchar* dbg = nullptr;
                gst_message_parse_error(msg, &err, &dbg);
                std::string brief = std::format("{}: {}", GST_OBJECT_NAME(msg->src), err ? err->message : "unknown");
                if (cfg_.source == LiveSourceKind::Rtsp && err && std::strstr(err->message, "No supported stream was found"))
                    brief += std::format(" (allowed transport: {}; check camera transport, SDP and installed GStreamer plugins)",
                                         cfg_.rtsp_transport);
                if (dbg) SPDLOG_DEBUG("[live {}] gst error detail: {}", cfg_.name, dbg);
                g_free(dbg);
                if (err) g_error_free(err);
                fail(brief);
                eos = true;
                break;
            }
            case GST_MESSAGE_WARNING: {
                GError* w = nullptr;
                gst_message_parse_warning(msg, &w, nullptr);
                metrics::M().gst_warnings_total->with({"live"})->inc();
                event("warn", std::format("{}: {}", GST_OBJECT_NAME(msg->src), w ? w->message : "?"));
                if (w) g_error_free(w);
                break;
            }
            case GST_MESSAGE_ELEMENT: {
                // rtspsrc posts structured messages on reconnect-worthy conditions
                const GstStructure* s = gst_message_get_structure(msg);
                if (s && (gst_structure_has_name(s, "GstRTSPSrcTimeout") || gst_structure_has_name(s, "GstUDPSrcTimeout")))
                    fail("rtsp receive timeout");
                break;
            }
            default: break;
            }
            gst_message_unref(msg);
        }

        auto now = std::chrono::steady_clock::now();
        if (stopping_ && stop_requested_at == std::chrono::steady_clock::time_point::min()) {
            stop_requested_at = now;
            if (cfg_.source == LiveSourceKind::Rtsp) break;   // no EOS to drain; tear down now
        }
        if (stopping_ && now - stop_requested_at > 5s) {
            event("warn", "EOS did not arrive within 5s, forcing shutdown");
            break;
        }
        if (!error_.empty() || !restart_reason_.empty()) break;

        if (now - last_tick >= 500ms) {
            double dt = std::chrono::duration<double>(now - last_tick).count();
            uint64_t f = frames_.load(std::memory_order_relaxed);
            fps_now_.store(static_cast<double>(f - last_frames) / dt);
            metrics::M().live_encode_fps->with({cfg_.name})->set(fps_now_.load());
            metrics::M().live_input_fps->with({cfg_.name})->set(fps_now_.load());
            metrics::M().live_frames_total->with({cfg_.name})->inc(static_cast<double>(f - last_frames));
            metrics::M().live_uptime_seconds->with({cfg_.name})->set((util::now_ms() - started_ms_) / 1000.0);
            if (cfg_.source == LiveSourceKind::Rtmp && src_) {
                guint64 lvl = 0;
                g_object_get(src_, "current-level-bytes", &lvl, nullptr);
                metrics::M().live_backlog_bytes->with({cfg_.name})->set(static_cast<double>(lvl));
            }
            {
                std::lock_guard lk(mu_);
                for (auto& b : branches_) {
                    if (b->rendition.kind != "video") continue;
                    uint64_t of = b->out_frames.load(std::memory_order_relaxed);
                    b->out_fps.store(static_cast<double>(of - b->last_out_frames) / dt);
                    b->last_out_frames = of;
                    metrics::M().live_output_fps->with({cfg_.name, b->rendition.name})->set(b->out_fps.load());
                }
                std::lock_guard lk2(lat_mu_);
                for (const auto& [k, w] : latency_) {
                    auto slash = k.find('/');
                    auto st = w.snapshot();
                    if (st.p50_s >= 0)
                        metrics::M().live_stage_latency_p50->with({cfg_.name, k.substr(0, slash),
                                                                   slash == std::string::npos ? "" : k.substr(slash + 1)})->set(st.p50_s);
                }
            }
            last_frames = f;
            last_tick = now;

            // ---- watchdogs
            const int64_t now_ms = util::now_ms();
            if (!first_frame_ms_.load() && cfg_.connect_timeout_s &&
                now_ms - started_ms_ > static_cast<int64_t>(cfg_.connect_timeout_s) * 1000) {
                metrics::M().live_stall_total->with({cfg_.name})->inc();
                fail(std::format("no video received within {}s", cfg_.connect_timeout_s));
            } else if (first_frame_ms_.load() && cfg_.stall_timeout_s &&
                       now_ms - last_frame_ms_.load() > static_cast<int64_t>(cfg_.stall_timeout_s) * 1000) {
                metrics::M().live_stall_total->with({cfg_.name})->inc();
                fail(std::format("stalled: no video frames for {}s", cfg_.stall_timeout_s));
            }

            size_t ready = 0, total = 0;
            {
                std::lock_guard lk(mu_);
                total = branches_.size();
                for (const auto& b : branches_) if (b->packager->has_init()) ++ready;
            }
            if (ready && ready == total && (ready != published_branches || now - last_master >= 10s)) {
                publish_master(ready == published_branches);
                published_branches = ready;
                last_master = now;
            }
        }
    }

    gst_element_set_state(pipeline_, GST_STATE_NULL);
    metrics::M().gst_pipelines->with({"live"})->dec();
    for (auto* fam : {metrics::M().live_encode_fps, metrics::M().live_input_fps, metrics::M().live_backlog_bytes,
                      metrics::M().live_uptime_seconds, metrics::M().live_source_gop_seconds})
        fam->remove({cfg_.name});
    {
        std::lock_guard lk(mu_);
        for (auto& b : branches_) {
            metrics::M().live_output_fps->remove({cfg_.name, b->rendition.name});
            b->packager->set_part_latency_listener(nullptr);
        }
    }
    // Packagers are NOT finished here: the LiveOutput owner decides (reconnect vs. end of session).
    if (error_.empty() && restart_reason_.empty()) publish_master(true);
    ended_ = true;
    LiveEndInfo end;
    {
        std::lock_guard lk(mu_);
        end.error = error_;
        end.restart_reason = restart_reason_;
    }
    end.had_media = first_frame_ms_.load() != 0;
    event(end.error.empty() ? "info" : "error",
          std::format("pipeline finished{}{}", end.error.empty() ? "" : ": " + end.error,
                      end.restart_reason.empty() ? "" : " (restart: " + end.restart_reason + ")"));
    if (on_end_) on_end_(end);
}

} // namespace vsp
