#include "live/live_manager.hpp"
#include "core/log.hpp"

#include "core/util.hpp"
#include "media/transcoder.hpp"
#include "observability/system_stats.hpp"
#include "observability/vsp_metrics.hpp"

#include <boost/asio/as_tuple.hpp>
#include <boost/asio/co_spawn.hpp>
#include <boost/asio/detached.hpp>
#include <boost/asio/post.hpp>
#include <boost/asio/use_awaitable.hpp>
#include <chrono>
#include <format>
#include <spdlog/spdlog.h>

namespace vsp {

namespace asio = boost::asio;
using namespace std::chrono_literals;

namespace {
constexpr size_t kMaxEvents = 200;
constexpr const char* kStates[] = {"idle", "connecting", "live", "reconnecting", "error"};
} // namespace

nlohmann::json LiveEvent::to_json() const {
    return {{"at", util::iso8601(at_ms)}, {"level", level}, {"message", message}};
}

// ---------------------------------------------------------------------------------------------

LiveManager::LiveManager(const Config& cfg, Database& db, EventBroker& broker, const EncoderDetection& enc,
                         PlaylistRegistry& playlists, asio::io_context& ioc)
    : cfg_(cfg), db_(db), broker_(broker), enc_(enc), playlists_(playlists), ioc_(ioc) {
    // Anything not idle in the DB from a previous run is stale.
    for (auto s : db_.list_live()) {
        if (s.status != LiveStatus::Idle && s.status != LiveStatus::Error) {
            s.status = LiveStatus::Idle;
            s.publisher.clear();
            s.current_video_id.clear();
            s.error = "server restarted while live";
            s.ended_at = util::now_ms();
            s.updated_at = s.ended_at;
            db_.update_live(s);
        }
    }
}

LiveManager::~LiveManager() { shutdown(); }

void LiveManager::start() {
    asio::co_spawn(ioc_, stats_loop(), asio::detached);
    for (const auto& s : db_.list_live()) {
        if (s.is_rtsp() && s.enabled) {
            std::string err;
            if (start_stream(s.id, err)) SPDLOG_INFO("live '{}': autostarted RTSP pull", s.name);
            else SPDLOG_WARN("live '{}': autostart failed: {}", s.name, err);
        }
    }
}

void LiveManager::shutdown() {
    std::vector<std::string> ids;
    {
        std::lock_guard lk(mu_);
        if (shutting_down_) return;
        shutting_down_ = true;
        for (auto& [id, s] : sessions_) {
            s->stop_requested = true;
            if (s->timer) s->timer->cancel();
            if (s->request.close) s->request.close();
            if (s->pipeline) s->pipeline->stop();
            ids.push_back(id);
        }
    }
    for (int i = 0; i < 100; ++i) {
        bool any = false;
        {
            std::lock_guard lk(mu_);
            for (auto& [id, s] : sessions_) if (s->pipeline) any = true;
        }
        if (!any) break;
        std::this_thread::sleep_for(50ms);
    }
    for (const auto& id : ids) finalize(id, "server shutdown");
}

std::string LiveManager::ingest_url(const std::string& host, const LiveStream& s) const {
    if (s.is_rtsp()) return s.masked_source_url();
    std::string h = host;
    if (!cfg_.public_base_url.empty()) {
        auto p = cfg_.public_base_url.find("://");
        h = p == std::string::npos ? cfg_.public_base_url : cfg_.public_base_url.substr(p + 3);
        if (auto slash = h.find('/'); slash != std::string::npos) h = h.substr(0, slash);
        if (auto colon = h.rfind(':'); colon != std::string::npos && h.find(']') == std::string::npos) h = h.substr(0, colon);
    }
    if (h.empty()) h = "127.0.0.1";
    return std::format("rtmp://{}:{}/{}/{}", h, cfg_.rtmp_port, cfg_.rtmp_app, s.stream_key);
}

LiveStream LiveManager::create(const CreateParams& p) {
    LiveStream s;
    s.id = util::generate_id();
    s.name = p.name.empty() ? (p.source_type == "rtsp" ? "RTSP camera" : "Live stream") : p.name;
    s.stream_key = util::generate_id().substr(0, 24);
    s.source_type = p.source_type == "rtsp" ? "rtsp" : "rtmp";
    s.source_url = p.source_url;
    s.rtsp_transport = p.rtsp_transport.empty() ? "tcp" : p.rtsp_transport;
    s.rtsp_latency_ms = p.rtsp_latency_ms;
    s.output_height = p.output_height;
    s.output_fps = p.output_fps;
    s.output_variants = p.output_variants;
    s.record = p.record;
    s.renditions = p.renditions;
    s.enabled = s.is_rtsp() && p.enabled;
    s.created_at = s.updated_at = util::now_ms();
    db_.insert_live(s);
    publish_stream(s);
    if (s.enabled) {
        std::string err;
        if (!start_stream(s.id, err)) SPDLOG_WARN("live '{}': start failed: {}", s.name, err);
        if (auto fresh = db_.get_live(s.id)) return *fresh;
    }
    return s;
}

bool LiveManager::is_active(const std::string& id) const {
    std::lock_guard lk(mu_);
    return sessions_.contains(id);
}

void LiveManager::publish_stream(const LiveStream& s) { broker_.publish("live.updated", s.to_json()); }

void LiveManager::persist(Session& s, const std::function<void(LiveStream&)>& mutate) {
    auto rec = db_.get_live(s.stream_id);
    if (!rec) return;
    mutate(*rec);
    rec->updated_at = util::now_ms();
    db_.update_live(*rec);
    publish_stream(*rec);
}

void LiveManager::log_event(Session& s, const std::string& level, const std::string& msg,
                            std::source_location location) {
    LiveEvent e{util::now_ms(), level, msg};
    s.events.push_back(e);
    if (s.events.size() > kMaxEvents) s.events.pop_front();
    // Preserve the pipeline's original call site across the asynchronous handoff.
    const auto lvl = level == "error" ? spdlog::level::err : level == "warn" ? spdlog::level::warn : spdlog::level::info;
    spdlog::log(log::source(location), lvl, "[live {}] {}", s.name, msg);
    nlohmann::json j = e.to_json();
    j["stream_id"] = s.stream_id;
    broker_.publish("live.event", j);
    if (s.span) s.span->add_event(msg.substr(0, 120));
}

void LiveManager::set_state(Session& s, LiveStatus st, const std::string& detail) {
    s.state = st;
    const std::string cur = to_string(st);
    for (const char* name : kStates) metrics::M().live_state->with({s.name, name})->set(name == cur ? 1 : 0);
    persist(s, [&](LiveStream& r) {
        r.status = st;
        if (!detail.empty()) r.error = detail;
        else if (st == LiveStatus::Live) r.error.clear();
    });
}

std::unique_ptr<LiveManager::Session> LiveManager::make_session(const LiveStream& stream, LiveSourceKind kind) {
    auto s = std::make_unique<Session>();
    s->stream_id = stream.id;
    s->name = stream.name;
    s->kind = kind;
    s->video_id = util::generate_id();
    s->started_at = util::now_ms();
    s->output = std::make_shared<LiveOutput>(cfg_.media_dir() / s->video_id, cfg_.live_segment_ms, cfg_.live_part_ms,
                                             stream.record ? 0 : cfg_.live_window_segments, stream.name,
                                             [this](const std::filesystem::path& p, const PlaylistUpdate& u) {
                                                 if (u.final) playlists_.remove(p);
                                                 else playlists_.publish(p, u);
                                             });
    s->span = trace::T().start("live.session", trace::SpanKind::Server);
    s->span->set_attribute("stream.id", stream.id);
    s->span->set_attribute("stream.name", stream.name);
    s->span->set_attribute("source.type", to_string(kind));
    s->span->set_attribute("recording.id", s->video_id);
    return s;
}

// ---------------------------------------------------------------------------------------------
// pipeline lifecycle

std::shared_ptr<LivePipeline> LiveManager::spawn_pipeline(Session& s, const LiveStream& stream) {
    LivePipelineConfig pc;
    pc.source = s.kind;
    pc.rtsp_url = stream.source_url;
    pc.rtsp_transport = stream.rtsp_transport;
    pc.rtsp_latency_ms = stream.rtsp_latency_ms;
    pc.rtsp_timeout_s = cfg_.live_rtsp_timeout_s;
    pc.output = s.output;
    pc.name = stream.name;
    pc.segment_ms = cfg_.live_segment_ms;
    pc.passthrough = cfg_.live_passthrough;
    pc.output_height = stream.output_height;
    pc.output_fps = stream.output_fps;
    pc.output_variants = stream.output_variants;
    pc.renditions = stream.renditions.empty() ? cfg_.live_renditions : stream.renditions;
    pc.audio_bitrate_kbps = cfg_.audio_bitrate_kbps;
    pc.encoder = enc_.video;
    pc.audio_encoder = enc_.audio_element;
    pc.stall_timeout_s = cfg_.live_stall_timeout_s;
    pc.connect_timeout_s = cfg_.live_connect_timeout_s;
    const std::string sid = s.stream_id;
    pc.on_event = [this, sid](const std::string& level, const std::string& msg, std::source_location location) {
        // Called from GStreamer threads and from inside start(); never while mu_ is held by this
        // same thread except through start() below, which we handle by deferring.
        asio::post(ioc_, [this, sid, level, msg, location] {
            std::lock_guard lk(mu_);
            auto it = sessions_.find(sid);
            if (it != sessions_.end()) log_event(*it->second, level, msg, location);
        });
    };

    auto pipeline = std::make_shared<LivePipeline>(std::move(pc));
    std::weak_ptr<LivePipeline> weak = pipeline;
    pipeline->start([this, sid](const LiveInfo& info) { on_pipeline_state(sid, info); },
                    [this, sid, weak](const LiveEndInfo& end) {
                        // hop to the io thread so we never re-enter mu_ from the bus thread while
                        // the pipeline destructor might be waiting on it
                        auto which = weak.lock();
                        asio::post(ioc_, [this, sid, which, end] { on_pipeline_end(sid, which, end); });
                    });
    s.pipeline = pipeline;
    s.connected_at = 0;
    return pipeline;
}

bool LiveManager::start_stream(const std::string& id, std::string& error) {
    auto stream = db_.get_live(id);
    if (!stream) { error = "live stream not found"; return false; }
    if (!stream->is_rtsp()) { error = "only RTSP sources are started by the server; RTMP streams start when a publisher connects"; return false; }
    if (stream->source_url.empty()) { error = "source_url is empty"; return false; }

    std::lock_guard lk(mu_);
    if (shutting_down_) { error = "server is shutting down"; return false; }
    if (sessions_.contains(id)) { error = "stream is already active"; return false; }

    auto s = make_session(*stream, LiveSourceKind::Rtsp);
    s->span->set_attribute("source.url", stream->masked_source_url());
    Session& ref = *s;
    sessions_[id] = std::move(s);
    metrics::M().live_streams->get()->set(static_cast<double>(sessions_.size()));

    persist(ref, [&](LiveStream& r) {
        r.enabled = true;
        r.current_video_id = ref.video_id;
        r.publisher = r.masked_source_url();
        r.started_at = ref.started_at;
        r.ended_at = 0;
        r.sessions += 1;
        r.error.clear();
        r.width = r.height = 0;
        r.fps = 0;
        r.live_renditions.clear();
    });
    set_state(ref, LiveStatus::Connecting);
    log_event(ref, "info", "connecting to " + stream->masked_source_url());
    try {
        spawn_pipeline(ref, *stream);
    } catch (const std::exception& e) {
        error = std::string("cannot start pipeline: ") + e.what();
        log_event(ref, "error", error);
        schedule_reconnect(ref, error);
    }
    return true;
}

std::shared_ptr<rtmp::MediaSink> LiveManager::on_publish(const rtmp::PublishRequest& req, std::string& reason) {
    auto reject = [&](const std::string& why) {
        reason = why;
        metrics::M().live_sessions_total->with({"rejected"})->inc();
        return std::shared_ptr<rtmp::MediaSink>();
    };
    if (!cfg_.rtmp_app.empty() && req.app != cfg_.rtmp_app)
        return reject(std::format("unknown application '{}' (expected '{}')", req.app, cfg_.rtmp_app));
    auto stream = db_.get_live_by_key(req.stream_name);
    if (!stream) return reject("unknown stream key");
    if (stream->is_rtsp()) return reject("this stream is an RTSP pull source, not an RTMP ingest");

    std::lock_guard lk(mu_);
    if (shutting_down_) return reject("server is shutting down");
    auto it = sessions_.find(stream->id);
    Session* s = nullptr;
    bool resumed = false;
    if (it != sessions_.end()) {
        if (it->second->pipeline) return reject("stream is already live");
        s = it->second.get();            // publisher returning within the grace window
        if (s->timer) s->timer->cancel();
        resumed = true;
    } else {
        auto ns = make_session(*stream, LiveSourceKind::Rtmp);
        s = ns.get();
        sessions_[stream->id] = std::move(ns);
        metrics::M().live_streams->get()->set(static_cast<double>(sessions_.size()));
    }
    s->request = req;
    s->stop_requested = false;
    s->span->set_attribute("publisher", req.remote);

    std::shared_ptr<LivePipeline> pipeline;
    try {
        pipeline = spawn_pipeline(*s, *stream);
    } catch (const std::exception& e) {
        reason = std::string("cannot start pipeline: ") + e.what();
        log_event(*s, "error", reason);
        if (!resumed) {
            sessions_.erase(stream->id);
            metrics::M().live_streams->get()->set(static_cast<double>(sessions_.size()));
        }
        metrics::M().live_sessions_total->with({"rejected"})->inc();
        return nullptr;
    }
    if (resumed) {
        s->pending_reconnect = true;
        log_event(*s, "info", std::format("publisher reconnected from {} (continuing with a discontinuity)", req.remote));
    } else {
        log_event(*s, "info", std::format("publisher connected from {}", req.remote));
    }
    persist(*s, [&](LiveStream& r) {
        r.current_video_id = s->video_id;
        r.publisher = req.remote;
        if (!resumed) {
            r.started_at = s->started_at;
            r.ended_at = 0;
            r.sessions += 1;
            r.width = r.height = 0;
            r.fps = 0;
            r.live_renditions.clear();
        }
        r.error.clear();
    });
    set_state(*s, LiveStatus::Connecting);
    return pipeline;
}

void LiveManager::on_pipeline_state(const std::string& id, const LiveInfo& info) {
    std::lock_guard lk(mu_);
    auto it = sessions_.find(id);
    if (it == sessions_.end()) return;
    Session& s = *it->second;
    s.last_info = info;
    if (info.master_ready && s.state != LiveStatus::Live) {
        s.connected_at = util::now_ms();
        const bool was_reconnect = s.attempt > 0 || s.pending_reconnect;
        s.attempt = 0;
        s.pending_reconnect = false;
        metrics::M().live_reconnect_attempt->with({s.name})->set(0);
        if (was_reconnect) {
            ++s.reconnects;
            metrics::M().live_reconnects_total->with({s.name, "ok"})->inc();
            persist(s, [](LiveStream& r) { r.reconnects += 1; });
        }
        set_state(s, LiveStatus::Live);
        log_event(s, "info", std::format("live: {}x{} @ {:.3g} fps, {} rendition(s), decoder {}", info.width,
                                         info.height, info.fps, info.renditions.size(),
                                         info.decoder.empty() ? "none (passthrough only)" : info.decoder));
        if (s.span && !s.announced) {
            s.span->add_event("master_playlist_published");
            s.span->set_attribute("source.width", static_cast<int64_t>(info.width));
            s.span->set_attribute("source.height", static_cast<int64_t>(info.height));
            s.span->set_attribute("source.fps", info.fps);
            s.announced = true;
        }
    }
    persist(s, [&](LiveStream& r) {
        r.width = info.width;
        r.height = info.height;
        r.fps = info.fps;
        r.video_codec = info.video_codec;
        r.audio_codec = info.audio_codec;
        r.live_renditions = info.renditions;
    });
}

void LiveManager::on_pipeline_end(const std::string& id, std::shared_ptr<LivePipeline> which, const LiveEndInfo& end) {
    std::unique_lock lk(mu_);
    auto it = sessions_.find(id);
    if (it == sessions_.end()) return;
    Session& s = *it->second;
    if (which && s.pipeline && s.pipeline != which) return;   // stale pipeline from before a rebuild
    s.pipeline.reset();

    if (s.stop_requested || shutting_down_) {
        lk.unlock();
        finalize(id, end.error);
        return;
    }
    // a failed reconnect attempt is not a new disconnect; it is tracked via attempt/reconnects_total
    const bool was_connected = end.had_media || s.attempt == 0;
    if (was_connected) ++s.disconnects;
    else metrics::M().live_reconnects_total->with({s.name, "failed"})->inc();

    if (!end.restart_reason.empty()) {
        s.format_changes += which ? which->stats().format_changes : 1;
        if (was_connected) metrics::M().live_disconnects_total->with({s.name, "format_change"})->inc();
        log_event(s, "warn", "rebuilding pipeline: " + end.restart_reason);
        if (s.kind == LiveSourceKind::Rtsp) {
            if (auto stream = db_.get_live(id)) {
                try {
                    spawn_pipeline(s, *stream);
                    s.pending_reconnect = true;
                    set_state(s, LiveStatus::Connecting);
                    return;
                } catch (const std::exception& e) {
                    log_event(s, "error", std::string("rebuild failed: ") + e.what());
                }
            }
            schedule_reconnect(s, end.restart_reason);
        } else {
            // RTMP: our sink is gone; drop the publisher so it reconnects (OBS does automatically).
            if (s.request.close) s.request.close();
            schedule_grace(s);
        }
        return;
    }

    std::string reason = end.error.empty() ? (s.kind == LiveSourceKind::Rtmp ? "publisher_disconnected" : "eos")
                                           : end.error.substr(0, end.error.find(':'));
    if (reason.size() > 40) reason.resize(40);
    if (was_connected) metrics::M().live_disconnects_total->with({s.name, reason})->inc();
    if (s.kind == LiveSourceKind::Rtsp) schedule_reconnect(s, end.error.empty() ? "source ended the stream" : end.error, was_connected);
    else schedule_grace(s);
}

void LiveManager::schedule_reconnect(Session& s, const std::string& reason, bool was_connected) {
    if (cfg_.live_reconnect_max && s.attempt >= cfg_.live_reconnect_max) {
        log_event(s, "error", std::format("giving up after {} reconnect attempts: {}", s.attempt, reason));
        const std::string id = s.stream_id;
        asio::post(ioc_, [this, id, reason] { finalize(id, "reconnect limit reached: " + reason); });
        return;
    }
    ++s.attempt;
    unsigned delay = std::min<unsigned>(cfg_.live_reconnect_backoff_max_s, 1u << std::min(s.attempt - 1, 6u));
    metrics::M().live_reconnect_attempt->with({s.name})->set(s.attempt);
    set_state(s, LiveStatus::Reconnecting, reason);
    log_event(s, "warn", std::format("{} ({}); reconnect #{} in {}s", was_connected ? "disconnected" : "reconnect failed",
                                     reason, s.attempt, delay));
    s.timer = std::make_unique<asio::steady_timer>(ioc_, std::chrono::seconds(delay));
    const std::string id = s.stream_id;
    s.timer->async_wait([this, id](const boost::system::error_code& ec) {
        if (!ec) attempt_reconnect(id);
    });
}

void LiveManager::schedule_grace(Session& s) {
    set_state(s, LiveStatus::Reconnecting, "waiting for publisher");
    log_event(s, "warn", std::format("publisher disconnected; keeping the stream open {}s for a reconnect", cfg_.live_rtmp_grace_s));
    s.timer = std::make_unique<asio::steady_timer>(ioc_, std::chrono::seconds(cfg_.live_rtmp_grace_s));
    const std::string id = s.stream_id;
    s.timer->async_wait([this, id](const boost::system::error_code& ec) {
        if (ec) return;
        bool finish = false;
        {
            std::lock_guard lk(mu_);
            auto it = sessions_.find(id);
            finish = it != sessions_.end() && !it->second->pipeline;
        }
        if (finish) finalize(id, "");
    });
}

void LiveManager::attempt_reconnect(const std::string& id) {
    std::lock_guard lk(mu_);
    auto it = sessions_.find(id);
    if (it == sessions_.end() || it->second->stop_requested || shutting_down_) return;
    Session& s = *it->second;
    auto stream = db_.get_live(id);
    if (!stream || !stream->enabled) {
        asio::post(ioc_, [this, id] { finalize(id, ""); });
        return;
    }
    log_event(s, "info", std::format("reconnect attempt #{} → {}", s.attempt, stream->masked_source_url()));
    set_state(s, LiveStatus::Connecting);
    try {
        spawn_pipeline(s, *stream);
    } catch (const std::exception& e) {
        metrics::M().live_reconnects_total->with({s.name, "failed"})->inc();
        schedule_reconnect(s, std::string("cannot start pipeline: ") + e.what(), false);
    }
}

bool LiveManager::stop(const std::string& id) {
    std::shared_ptr<LivePipeline> p;
    rtmp::PublishRequest req;
    bool had_pipeline = false;
    {
        std::lock_guard lk(mu_);
        auto it = sessions_.find(id);
        if (it == sessions_.end()) {
            // not active: still clear the RTSP enable flag so it won't autostart
            if (auto s = db_.get_live(id); s && s->is_rtsp() && s->enabled) {
                s->enabled = false;
                s->updated_at = util::now_ms();
                db_.update_live(*s);
                publish_stream(*s);
                return true;
            }
            return false;
        }
        Session& s = *it->second;
        s.stop_requested = true;
        if (s.timer) s.timer->cancel();
        log_event(s, "info", "stop requested");
        persist(s, [](LiveStream& r) { r.enabled = false; });
        p = s.pipeline;
        req = s.request;
        had_pipeline = p != nullptr;
    }
    if (req.close) req.close();
    if (p) p->stop();
    if (!had_pipeline) finalize(id, "");
    return true;
}

void LiveManager::finalize(const std::string& id, const std::string& error) {
    std::unique_ptr<Session> s;
    {
        std::lock_guard lk(mu_);
        auto it = sessions_.find(id);
        if (it == sessions_.end()) return;
        s = std::move(it->second);
        sessions_.erase(it);
        past_events_[id] = s->events;
        metrics::M().live_streams->get()->set(static_cast<double>(sessions_.size()));
    }
    if (s->timer) s->timer->cancel();
    if (s->pipeline) s->pipeline->stop();
    s->output->finish_all();
    std::error_code ec;
    for (const auto& entry : std::filesystem::directory_iterator(s->output->dir(), ec))
        if (entry.is_directory(ec)) playlists_.remove(entry.path() / "index.m3u8");

    const int64_t now = util::now_ms();
    const double duration = s->output->duration_s();
    auto stream = db_.get_live(id);
    const bool record = stream ? stream->record : false;
    metrics::M().live_sessions_total->with({error.empty() ? "ok" : "error"})->inc();
    metrics::M().live_session_duration->get()->observe((now - s->started_at) / 1000.0);
    for (const char* name : kStates) metrics::M().live_state->remove({s->name, name});
    metrics::M().live_reconnect_attempt->remove({s->name});
    metrics::M().live_ingest_bitrate->remove({s->name});

    if (record && duration > 0.5) {
        Video v;
        v.id = s->video_id;
        v.title = std::format("{} — {}", s->name, util::iso8601(s->started_at).substr(0, 16));
        v.description = std::format("Live recording ({}{})", to_string(s->kind),
                                    s->reconnects ? std::format(", {} reconnect(s)", s->reconnects) : "");
        v.original_filename = "live-recording";
        v.status = VideoStatus::Ready;
        v.duration_ms = static_cast<int64_t>(duration * 1000);
        v.width = s->last_info.width;
        v.height = s->last_info.height;
        v.fps = s->last_info.fps;
        v.video_codec = s->last_info.video_codec;
        v.audio_codec = s->last_info.audio_codec;
        for (const auto& [name, p] : s->output->all()) {
            Rendition r;
            for (const auto& lr : s->last_info.renditions) if (lr.name == name) r = lr;
            if (r.name.empty()) {
                r.name = name;
                r.kind = name == "audio" ? "audio" : "video";
                r.path = name == "audio" ? "a_" + std::to_string(cfg_.audio_bitrate_kbps) + "k" : "v_" + name;
            }
            auto st = p->stats();
            r.codecs = st.codec;
            r.measured_bandwidth = st.peak_bandwidth;
            r.measured_avg_bandwidth = st.avg_bandwidth;
            v.renditions.push_back(r);
        }
        v.encoder_used = cfg_.live_passthrough ? "passthrough+" + enc_.video.element : enc_.video.element;
        v.progress = 1.0;
        v.options.keep_source = false;
        v.created_at = s->started_at;
        v.updated_at = now;
        for (const auto& entry : std::filesystem::recursive_directory_iterator(s->output->dir(), ec))
            if (entry.is_regular_file(ec)) v.size_bytes += static_cast<int64_t>(entry.file_size(ec));
        if (!v.renditions.empty()) write_master_playlist(s->output->dir(), v.renditions, v.fps);
        db_.insert_video(v);
        broker_.publish("video.updated", v.to_json());
        SPDLOG_INFO("live '{}' recorded as video {} ({:.1f}s, {} reconnect(s))", s->name, v.id, duration, s->reconnects);
    } else {
        std::filesystem::remove_all(s->output->dir(), ec);
    }

    if (s->span) {
        s->span->set_attribute("duration_s", (now - s->started_at) / 1000.0);
        s->span->set_attribute("reconnects", static_cast<int64_t>(s->reconnects));
        s->span->set_attribute("disconnects", static_cast<int64_t>(s->disconnects));
        if (!error.empty()) s->span->set_status(trace::Status::Error, error);
        else s->span->set_status(trace::Status::Ok);
        s->span->end();
    }
    if (stream) {
        stream->status = error.empty() ? LiveStatus::Idle : LiveStatus::Error;
        stream->publisher.clear();
        stream->current_video_id.clear();
        if (record && duration > 0.5) stream->last_video_id = s->video_id;
        stream->ended_at = now;
        stream->updated_at = now;
        stream->error = error;
        // A source failure disables the pull so it won't autostart into the same error; a server
        // shutdown is not the source's fault — keep `enabled` so it resumes on the next start.
        if (stream->is_rtsp() && !error.empty() && !shutting_down_) stream->enabled = false;
        if (shutting_down_) stream->status = LiveStatus::Idle;
        db_.update_live(*stream);
        publish_stream(*stream);
    }
    LiveEvent e{now, error.empty() ? "info" : "error",
                std::format("session ended after {:.1f}s{}", (now - s->started_at) / 1000.0, error.empty() ? "" : ": " + error)};
    nlohmann::json j = e.to_json();
    j["stream_id"] = id;
    broker_.publish("live.event", j);
    SPDLOG_INFO("live '{}' ended{} after {:.1f}s", s->name, error.empty() ? "" : " (" + error + ")", duration);
}

// ---------------------------------------------------------------------------------------------
// stats

nlohmann::json LiveManager::stats_json(const Session& s) const {
    const int64_t now = util::now_ms();
    nlohmann::json j{{"stream_id", s.stream_id},
                     {"state", to_string(s.state)},
                     {"source_type", to_string(s.kind)},
                     {"uptime_s", (now - s.started_at) / 1000.0},
                     {"connected_s", s.connected_at ? (now - s.connected_at) / 1000.0 : 0.0},
                     {"reconnects", s.reconnects},
                     {"disconnects", s.disconnects},
                     {"attempt", s.attempt},
                     {"generation", s.output->attach_generation()},
                     {"duration_s", s.output->duration_s()},
                     {"bytes_in", 0}, {"video_frames", 0}, {"encode_fps", 0.0}, {"input_fps", 0.0},
                     {"queued_bytes", 0}};
    if (s.pipeline) {
        auto st = s.pipeline->stats();
        auto info = s.pipeline->info();
        j["bytes_in"] = st.bytes_in;
        j["ingest_bps"] = s.rate_bps;
        j["video_frames"] = st.video_frames;
        j["encode_fps"] = st.input_fps;
        j["input_fps"] = st.input_fps;
        j["nominal_fps"] = st.nominal_fps;
        j["output_fps"] = st.output_fps;
        j["queued_bytes"] = st.queued_bytes;
        j["gop_s"] = st.gop_s;
        j["dropped_tags"] = st.dropped_tags;
        j["format_changes"] = s.format_changes + st.format_changes;
        j["width"] = info.width;
        j["height"] = info.height;
        j["decoder"] = info.decoder;
        j["seconds_to_first_frame"] = st.seconds_to_first_frame;
        nlohmann::json lat = nlohmann::json::object();
        for (const auto& [k, v] : st.latency) lat[k] = {{"p50_s", v.p50_s}, {"last_s", v.last_s}, {"samples", v.samples}};
        j["latency"] = lat;
    }
    return j;
}

nlohmann::json LiveManager::live_stats(const std::string& id) const {
    std::lock_guard lk(mu_);
    auto it = sessions_.find(id);
    if (it == sessions_.end()) return nullptr;
    return stats_json(*it->second);
}

std::vector<LiveEvent> LiveManager::events(const std::string& id, size_t limit) const {
    std::lock_guard lk(mu_);
    const std::deque<LiveEvent>* ev = nullptr;
    if (auto it = sessions_.find(id); it != sessions_.end()) ev = &it->second->events;
    else if (auto pit = past_events_.find(id); pit != past_events_.end()) ev = &pit->second;
    if (!ev) return {};
    size_t n = std::min(limit, ev->size());
    return {ev->end() - static_cast<std::ptrdiff_t>(n), ev->end()};
}

nlohmann::json LiveManager::pipeline_description(const std::string& id) const {
    std::lock_guard lk(mu_);
    auto it = sessions_.find(id);
    if (it == sessions_.end() || !it->second->pipeline) return nlohmann::json::array();
    return it->second->pipeline->info().pipeline;
}

asio::awaitable<void> LiveManager::stats_loop() {
    asio::steady_timer timer(co_await asio::this_coro::executor);
    auto& sys = SystemStats::global();
    for (;;) {
        timer.expires_after(2s);
        auto [ec] = co_await timer.async_wait(asio::as_tuple(asio::use_awaitable));
        if (ec) co_return;
        auto system = sys.sample();
        std::vector<nlohmann::json> out;
        {
            std::lock_guard lk(mu_);
            for (auto& [id, s] : sessions_) {
                auto j = stats_json(*s);
                if (s->pipeline) {
                    // windowed rate (since the previous tick) so bitrate changes show immediately
                    const uint64_t bytes = j.value("bytes_in", uint64_t{0});
                    const int64_t now = util::now_ms();
                    double bps = 0;
                    if (s->rate_at_ms && now > s->rate_at_ms && bytes >= s->rate_bytes)
                        bps = static_cast<double>(bytes - s->rate_bytes) * 8000.0 / static_cast<double>(now - s->rate_at_ms);
                    else
                        bps = static_cast<double>(bytes) * 8 / std::max(1.0, j.value("connected_s", 1.0));
                    s->rate_bytes = bytes;
                    s->rate_at_ms = now;
                    s->rate_bps = bps;
                    j["ingest_bps"] = bps;
                    metrics::M().live_ingest_bitrate->with({s->name})->set(bps);
                }
                out.push_back(std::move(j));
            }
        }
        nlohmann::json sysj = system.to_json();
        for (auto& j : out) {
            j["system"] = sysj;
            broker_.publish("live.stats", j);
        }
        broker_.publish("system.stats", sysj);
    }
}

} // namespace vsp
