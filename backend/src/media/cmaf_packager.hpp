#pragma once

// Consumes the byte stream emitted by a fragmented mp4mux (ftyp moov [moof mdat]*) and
// writes CMAF segments + an HLS media playlist. Each moof+mdat fragment becomes an LL-HLS
// Partial Segment (exposed as a BYTERANGE of its parent segment file), and `segment_ms`
// worth of fragments become one segment. The playlist is rewritten atomically after every
// fragment while transcoding (EVENT playlist with EXT-X-PART) and finalized as VOD at EOS,
// which lets players start watching before the transcode is complete.

#include "media/mp4_box.hpp"

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <functional>
#include <mutex>
#include <string>
#include <vector>

namespace vsp {

// Live playlists announce (media sequence, part index) after each update so the HTTP layer can
// answer LL-HLS blocking reloads (_HLS_msn/_HLS_part) the moment the data exists.
struct PlaylistUpdate {
    uint64_t media_sequence = 0;    // sequence number of the first segment in the playlist
    uint64_t last_segment = 0;      // sequence number of the newest (possibly open) segment
    unsigned last_part = 0;         // index of the newest part within last_segment (0-based); -1 if none
    bool final = false;
};
using PlaylistListener = std::function<void(const std::filesystem::path& playlist, const PlaylistUpdate&)>;

struct PackagerConfig {
    std::filesystem::path out_dir;
    unsigned segment_ms = 2000;
    unsigned part_ms = 1000;        // 0 = parts disabled
    std::string name;               // for logging
    // Live mode: keep only the newest `window_segments` closed segments on disk and in the playlist
    // (0 = keep everything, i.e. EVENT/VOD behaviour). The playlist never gets ENDLIST until finish().
    bool live = false;
    unsigned window_segments = 0;
    PlaylistListener on_update;
};

struct PackagerStats {
    uint64_t total_bytes = 0;
    double total_duration_s = 0;
    unsigned peak_bandwidth = 0;    // bits/s over the worst segment
    unsigned avg_bandwidth = 0;
    unsigned segment_count = 0;
    std::string codec;              // RFC 6381
    bool has_init = false;
};

class CmafPackager {
public:
    explicit CmafPackager(PackagerConfig cfg);
    ~CmafPackager();

    // Thread-safe; called from the GStreamer appsink streaming thread.
    void feed(const uint8_t* data, size_t len);
    // Live: wall-clock (ms since epoch) at which the newest input media so far arrived at the
    // server. Used to compute ingest-to-published latency for each part.
    void note_input_arrival(int64_t wall_us) { last_input_arrival_us_.store(wall_us, std::memory_order_relaxed); }
    // Live: wall-clock at which the newest encoded frame entered the muxer feeding this packager.
    // Part-write time minus this = mux + packaging latency.
    void note_mux_input(int64_t wall_us) { last_mux_input_us_.store(wall_us, std::memory_order_relaxed); }
    // Optional per-part latency callback (seconds): end-to-end ingest→published, mux→published.
    using PartLatencyFn = std::function<void(double e2e_s, double package_s)>;
    void set_part_latency_listener(PartLatencyFn fn) { std::lock_guard lk(mu_); on_part_latency_ = std::move(fn); }

    // Live: the source is about to be (re)attached with a new pipeline — after a reconnect or a
    // format change. The current segment is closed, the next ftyp+moov is written to a fresh
    // init_N.mp4, and the next segment is tagged with EXT-X-DISCONTINUITY and a new EXT-X-MAP.
    // Sequence numbering, PROGRAM-DATE-TIME and the sliding window continue uninterrupted.
    void begin_new_source();
    unsigned discontinuity_count() const;
    // Flushes the current segment, writes the final VOD playlist. Idempotent.
    void finish();

    PackagerStats stats() const;
    bool has_init() const;
    std::string codec() const;

private:
    PackagerStats stats_unlocked() const;
    struct Part {
        uint64_t offset = 0;
        uint64_t size = 0;
        double duration_s = 0;
        bool independent = true;
    };
    struct Segment {
        uint64_t index = 0;
        std::string filename;
        std::string init_uri;          // init file this segment decodes against
        double duration_s = 0;
        uint64_t bytes = 0;
        std::vector<Part> parts;
        bool closed = false;
        bool discontinuity = false;    // EXT-X-DISCONTINUITY precedes this segment
    };

    void process_pending();
    void on_box(std::string_view type, const uint8_t* box, size_t len);
    void on_init_complete();
    void on_fragment(const uint8_t* moof, size_t moof_len, const uint8_t* mdat, size_t mdat_len);
    void open_segment();
    void close_segment();
    void write_playlist(bool final);
    void atomic_write(const std::filesystem::path& p, const std::string& content);

    PackagerConfig cfg_;
    mutable std::mutex mu_;

    std::vector<uint8_t> pending_;           // bytes not yet forming a complete box
    std::vector<uint8_t> init_;              // ftyp + moov
    std::vector<uint8_t> moof_;              // last moof, waiting for its mdat
    std::vector<uint8_t> prefix_;            // styp/sidx/etc. preceding a moof
    bool init_done_ = false;
    bool finished_ = false;
    mp4::TrackInfo track_;

    void trim_window();

    std::vector<Segment> segments_;   // only the retained window in live mode
    std::ofstream seg_file_;
    uint64_t next_index_ = 1;
    uint64_t media_sequence_ = 1;     // index of segments_.front()
    uint64_t dropped_bytes_ = 0;      // stats for segments evicted from the window
    double dropped_duration_s_ = 0;
    unsigned dropped_segments_ = 0;
    int64_t pdt_anchor_ms_ = 0;       // wall clock of the first fragment (EXT-X-PROGRAM-DATE-TIME)
    std::atomic<int64_t> last_input_arrival_us_{0};
    std::atomic<int64_t> last_mux_input_us_{0};
    PartLatencyFn on_part_latency_;
    std::string current_init_uri_ = "init.mp4";
    unsigned init_generation_ = 0;     // 0 = init.mp4, N = init_N.mp4
    bool pending_discontinuity_ = false;
    unsigned discontinuities_ = 0;
    int64_t gap_started_ms_ = 0;       // wall clock when the previous source detached (PDT gap)
    double max_part_s_ = 0;
    double max_segment_s_ = 0;
};

} // namespace vsp
