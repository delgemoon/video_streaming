#pragma once

// Live ingest pipeline: turns one source (an RTMP publisher pushing FLV, or an RTSP camera the
// server pulls from) into LL-HLS renditions in real time.
//
//   RTMP: appsrc(FLV) → flvdemux ─┐
//   RTSP: rtspsrc → rtp*depay ────┴─ video → parse → tee ─┬─ [passthrough] → mp4mux → packager "source"
//                                 │                       └─ decode → videoconvert → tee ─┬─ scale → enc → mp4mux → packager "720p"
//                                 │                                                       └─ …
//                                 └─ audio → (decode → encode)? → aacparse → mp4mux → packager "audio"
//
// Branches are built when the first video caps arrive so the ABR ladder matches the real source.
// Packagers are owned by a LiveOutput shared across pipeline restarts (reconnects, format changes).
//
// Observability: a PTS→wall-clock ring at ingress plus pad probes after decode, after each encoder
// and at each muxer input give per-stage latencies (network/decode/encode/package/e2e); frame
// counters give measured input/output fps; the caps probe stays armed to detect mid-stream format
// changes; a watchdog detects stalls. Everything is exported as Prometheus metrics and surfaced via
// LiveStats, and notable events are reported through an event callback.

#include "live/live_output.hpp"
#include "live/rtmp/sink.hpp"
#include "media/encoder_detect.hpp"
#include "storage/models.hpp"

#include <array>
#include <atomic>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <source_location>
#include <string>
#include <thread>
#include <vector>

typedef struct _GstElement GstElement;
typedef struct _GstPad GstPad;
typedef struct _GstBuffer GstBuffer;

namespace vsp {

enum class LiveSourceKind { Rtmp, Rtsp };
inline const char* to_string(LiveSourceKind k) { return k == LiveSourceKind::Rtsp ? "rtsp" : "rtmp"; }

struct LivePipelineConfig {
    LiveSourceKind source = LiveSourceKind::Rtmp;
    std::string rtsp_url;
    std::string rtsp_transport = "tcp";    // allowed RTSP lower transports, or auto
    unsigned rtsp_latency_ms = 200;        // jitterbuffer depth
    unsigned rtsp_timeout_s = 10;          // no RTP data / TCP read timeout before rtspsrc errors

    std::shared_ptr<LiveOutput> output;    // shared across reconnects
    std::string name;
    unsigned segment_ms = 2000;
    bool passthrough = true;
    unsigned output_height = 0;
    unsigned output_fps = 0;
    std::vector<OutputVariant> output_variants;
    std::vector<std::string> renditions;   // encoded tiers, e.g. {"720p","480p"}; filtered to < source height
    unsigned audio_bitrate_kbps = 128;
    EncoderInfo encoder;
    std::string audio_encoder;
    unsigned stall_timeout_s = 10;         // no video frames for this long → fail (manager reconnects)
    unsigned connect_timeout_s = 20;       // no first frame within this long → fail

    using EventFn = std::function<void(const std::string& level, const std::string& message, std::source_location)>;
    EventFn on_event;                      // info/warn/error notable events for the stream log
};

struct LiveInfo {
    int width = 0, height = 0;
    double fps = 0;                        // nominal (caps)
    std::string video_codec, audio_codec;
    bool has_audio = false;
    std::vector<Rendition> renditions;
    bool master_ready = false;
    std::string decoder;                   // element chosen by decodebin3 for the ABR branch
    std::vector<std::string> pipeline;     // human-readable graph description, one line per chain
};

struct StageLatency {
    double p50_s = -1;                     // -1 = no samples yet
    double last_s = -1;
    uint64_t samples = 0;
};

struct LiveStats {
    uint64_t bytes_in = 0;
    uint64_t video_frames = 0;
    uint64_t queued_bytes = 0;             // RTMP appsrc backlog (should stay near 0)
    double input_fps = 0;                  // measured at ingress
    double nominal_fps = 0;
    std::map<std::string, double> output_fps;        // rendition → encoded fps
    double gop_s = 0;                      // measured keyframe interval
    uint64_t dropped_tags = 0;
    double duration_s = 0;                 // media time packaged so far (this output)
    double encode_fps = 0;                 // legacy alias of input_fps for existing clients
    // stage latencies: "network" (camera clock→server, RTSP only), "decode", and per rendition
    // "encode/<r>", "package/<r>", "e2e/<r>"
    std::map<std::string, StageLatency> latency;
    uint64_t format_changes = 0;
    bool first_frame_seen = false;
    double seconds_to_first_frame = -1;
};

struct LiveEndInfo {
    std::string error;                     // empty = clean stop / EOS
    std::string restart_reason;            // non-empty = pipeline asked to be rebuilt (format change)
    bool had_media = false;                // at least one video frame was processed
};

class LivePipeline : public rtmp::MediaSink, public std::enable_shared_from_this<LivePipeline> {
public:
    struct Branch;
    using StateFn = std::function<void(const LiveInfo&)>;         // master playlist published / info changed
    using EndFn = std::function<void(const LiveEndInfo&)>;        // pipeline stopped

    explicit LivePipeline(LivePipelineConfig cfg);
    ~LivePipeline() override;

    void start(StateFn on_state, EndFn on_end);
    void stop();                      // graceful: EOS (RTMP) / teardown (RTSP)
    LiveInfo info() const;
    LiveStats stats() const;
    std::vector<Rendition> current_renditions() const;   // with measured bandwidths and codecs
    LiveSourceKind source() const { return cfg_.source; }

    // rtmp::MediaSink
    rtmp::MessageBuffer allocate(uint8_t type, uint32_t len) override;
    void on_media(uint8_t type, uint32_t timestamp_ms, rtmp::MessageBuffer buf) override;
    void on_data(uint32_t timestamp_ms, const uint8_t* amf, size_t len) override;
    void on_end(const std::string& reason) override;

    // PTS → wall-clock lookup table used by the stage probes. Fixed size, lock-free-ish (single
    // writer per stage, readers tolerate misses).
    struct PtsRing {
        static constexpr size_t N = 1024;
        struct Slot { std::atomic<uint64_t> pts{~0ull}; std::atomic<int64_t> wall_ns{0}; };
        std::array<Slot, N> slots;
        void note(uint64_t pts, int64_t wall_ns);
        int64_t lookup(uint64_t pts) const;   // 0 if unknown
    };

private:
    struct LatencyWindow {                 // rolling sample window for p50
        static constexpr size_t N = 64;
        std::array<double, N> v{};
        size_t n = 0, head = 0;
        double last = -1;
        uint64_t total = 0;
        void add(double x);
        StageLatency snapshot() const;
    };

    void build_source();
    void on_rtsp_pad(GstPad* pad);
    void on_stream_pad(GstPad* pad, const std::string& media_type);   // "video/x-h264", "audio/mpeg", …
    void on_video_caps(GstPad* parse_src, bool first);
    void build_video_branches(int width, int height, int fps_n, int fps_d);
    Branch* add_mux_branch(const std::string& rendition_name, Rendition rendition, GstElement* upstream,
                           const char* mux_pad_template, bool passthrough);
    void install_ingress_probe(GstElement* tee);
    void push_flv_header();
    void push_tag(GstBuffer* tag);
    void bus_loop();
    void publish_master(bool measured);
    void fail(const std::string& why);
    void request_restart(const std::string& why);
    void event(const char* level, const std::string& msg,
               std::source_location location = std::source_location::current());
    void observe_stage(const std::string& stage, const std::string& rendition, double seconds);
    void describe(const std::string& line);

    LivePipelineConfig cfg_;
    GstElement* pipeline_ = nullptr;
    GstElement* src_ = nullptr;            // appsrc (RTMP) or rtspsrc (RTSP)
    GstElement* flvdemux_ = nullptr;
    GstElement* video_tee_ = nullptr;
    GstElement* raw_tee_ = nullptr;
    std::vector<std::unique_ptr<Branch>> branches_;
    std::thread bus_thread_;
    StateFn on_state_;
    EndFn on_end_;

    mutable std::mutex mu_;
    LiveInfo info_;
    std::string error_, restart_reason_;
    std::atomic<bool> started_{false}, stopping_{false}, ended_{false}, header_sent_{false}, metadata_sent_{false};
    std::atomic<bool> video_built_{false}, audio_built_{false}, video_is_h264_{false}, video_is_h265_{false};
    std::atomic<uint64_t> bytes_in_{0}, frames_{0}, dropped_{0}, format_changes_{0};
    std::atomic<double> fps_now_{0};
    std::atomic<int64_t> first_frame_ms_{0}, last_frame_ms_{0}, last_keyframe_ns_{0};
    std::atomic<double> gop_s_{0};
    int64_t started_ms_ = 0;

    PtsRing ingress_ring_;
    mutable std::mutex lat_mu_;
    std::map<std::string, LatencyWindow> latency_;
    std::unique_ptr<std::ofstream> dump_;
};

} // namespace vsp
