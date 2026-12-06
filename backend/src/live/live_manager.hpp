#pragma once

// Owns live sessions: one per stream that is currently connecting/live/reconnecting. A session
// binds a LiveStream (DB record), a LiveOutput (packagers, survives reconnects) and the current
// LivePipeline (may be null while waiting to reconnect).
//
//   RTSP:  start() → Connecting → Live ──(error/stall)──► Reconnecting ──backoff──► Connecting …
//          stop() or max attempts → finalize (record → Video) → Idle / Error
//   RTMP:  publish → Connecting → Live ──(publisher gone)──► Reconnecting (grace) ──publish──► Live
//          grace expires or stop() → finalize → Idle
//   Format change (resolution/codec) → immediate pipeline rebuild on the same output (discontinuity).

#include "core/config.hpp"
#include "http/events.hpp"
#include "http/playlist_registry.hpp"
#include "live/live_output.hpp"
#include "live/live_pipeline.hpp"
#include "live/rtmp/sink.hpp"
#include "media/encoder_detect.hpp"
#include "observability/tracing.hpp"
#include "storage/database.hpp"

#include <boost/asio/awaitable.hpp>
#include <boost/asio/io_context.hpp>
#include <boost/asio/steady_timer.hpp>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>

namespace vsp {

struct LiveEvent {
    int64_t at_ms = 0;
    std::string level;      // info | warn | error
    std::string message;
    nlohmann::json to_json() const;
};

class LiveManager : public rtmp::PublishHandler {
public:
    LiveManager(const Config& cfg, Database& db, EventBroker& broker, const EncoderDetection& enc,
                PlaylistRegistry& playlists, boost::asio::io_context& ioc);
    ~LiveManager() override;

    void start();        // autostarts enabled RTSP streams, starts the stats loop
    void shutdown();     // stop every active session and wait

    // rtmp::PublishHandler
    std::shared_ptr<rtmp::MediaSink> on_publish(const rtmp::PublishRequest& req, std::string& reject_reason) override;

    // ---- API surface
    struct CreateParams {
        std::string name;
        std::string source_type = "rtmp";
        std::string source_url;
        std::string rtsp_transport = "tcp";
        unsigned rtsp_latency_ms = 200;
        unsigned output_height = 0;
        unsigned output_fps = 0;
        std::vector<OutputVariant> output_variants;
        bool record = true;
        bool enabled = true;          // RTSP: start pulling immediately
        std::vector<std::string> renditions;
    };
    LiveStream create(const CreateParams& p);
    bool start_stream(const std::string& stream_id, std::string& error);   // RTSP: begin pulling (sets enabled)
    bool stop(const std::string& stream_id);                               // disconnect / stop pulling (clears enabled)
    bool is_active(const std::string& stream_id) const;
    nlohmann::json live_stats(const std::string& stream_id) const;
    std::vector<LiveEvent> events(const std::string& stream_id, size_t limit = 100) const;
    nlohmann::json pipeline_description(const std::string& stream_id) const;
    std::string ingest_url(const std::string& host, const LiveStream& s) const;

private:
    struct Session {
        std::string stream_id;
        std::string name;
        LiveSourceKind kind = LiveSourceKind::Rtmp;
        std::shared_ptr<LiveOutput> output;
        std::shared_ptr<LivePipeline> pipeline;
        rtmp::PublishRequest request;                     // RTMP: current publisher
        std::string video_id;
        int64_t started_at = 0;                           // session start
        int64_t connected_at = 0;                         // current pipeline went live
        LiveStatus state = LiveStatus::Connecting;
        unsigned attempt = 0;                             // consecutive failed reconnects
        unsigned reconnects = 0;                          // reconnects this session
        unsigned disconnects = 0;
        bool pending_reconnect = false;                   // RTMP grace / format-change rebuild in flight
        uint64_t rate_bytes = 0;                          // bytes_in at the previous stats tick
        int64_t rate_at_ms = 0;
        double rate_bps = 0;
        unsigned format_changes = 0;                      // across pipeline generations
        bool stop_requested = false;
        std::unique_ptr<boost::asio::steady_timer> timer; // backoff / grace
        std::deque<LiveEvent> events;
        std::shared_ptr<trace::Span> span;
        bool announced = false;
        LiveInfo last_info;
    };

    // Functions marked "locked" expect mu_ to be held by the caller.
    std::shared_ptr<LivePipeline> spawn_pipeline(Session& s, const LiveStream& stream);   // locked
    void on_pipeline_state(const std::string& stream_id, const LiveInfo& info);
    void on_pipeline_end(const std::string& stream_id, std::shared_ptr<LivePipeline> which, const LiveEndInfo& end);
    void schedule_reconnect(Session& s, const std::string& reason, bool was_connected = true);                       // locked
    void schedule_grace(Session& s);                                                       // locked
    void attempt_reconnect(const std::string& stream_id);
    void finalize(const std::string& stream_id, const std::string& error);
    void set_state(Session& s, LiveStatus st, const std::string& detail = "");             // locked
    void log_event(Session& s, const std::string& level, const std::string& msg,
                   std::source_location location = std::source_location::current());   // locked
    void publish_stream(const LiveStream& s);
    void persist(Session& s, const std::function<void(LiveStream&)>& mutate);              // locked
    std::unique_ptr<Session> make_session(const LiveStream& stream, LiveSourceKind kind);  // locked
    boost::asio::awaitable<void> stats_loop();
    nlohmann::json stats_json(const Session& s) const;                                     // locked

    const Config& cfg_;
    Database& db_;
    EventBroker& broker_;
    const EncoderDetection& enc_;
    PlaylistRegistry& playlists_;
    boost::asio::io_context& ioc_;

    mutable std::mutex mu_;
    std::unordered_map<std::string, std::unique_ptr<Session>> sessions_;   // stream id -> session
    std::unordered_map<std::string, std::deque<LiveEvent>> past_events_;    // last events of ended sessions
    bool shutting_down_ = false;
};

} // namespace vsp
