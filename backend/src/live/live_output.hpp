#pragma once

// Per-session output that outlives individual GStreamer pipelines. When a source reconnects or
// changes format, a new LivePipeline attaches to the same LiveOutput; packagers that already exist
// for a rendition continue (with EXT-X-DISCONTINUITY), so viewers' playlists and the recording are
// uninterrupted and segment numbering never resets.

#include "media/cmaf_packager.hpp"
#include "storage/models.hpp"

#include <filesystem>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace vsp {

class LiveOutput {
public:
    LiveOutput(std::filesystem::path dir, unsigned segment_ms, unsigned part_ms, unsigned window_segments,
               std::string name, PlaylistListener on_playlist);

    // A new pipeline is attaching: bumps the generation. Call once per pipeline before attach().
    unsigned begin_generation();
    // Returns the packager for a rendition, creating it on first use. On reuse the packager is told
    // a new source is attaching (discontinuity + fresh init segment).
    std::shared_ptr<CmafPackager> attach(const Rendition& rendition);
    std::vector<std::pair<std::string, std::shared_ptr<CmafPackager>>> all() const;
    void finish_all();
    const std::filesystem::path& dir() const { return dir_; }
    unsigned part_ms() const { return part_ms_; }
    unsigned segment_ms() const { return segment_ms_; }
    unsigned attach_generation() const;   // how many times a source has attached (1 = first)
    double duration_s() const;            // longest packaged duration across renditions

private:
    std::filesystem::path dir_;
    unsigned segment_ms_, part_ms_, window_segments_;
    std::string name_;
    PlaylistListener on_playlist_;
    mutable std::mutex mu_;
    std::map<std::string, std::shared_ptr<CmafPackager>> packagers_;   // rendition name -> packager
    unsigned generation_ = 0;
    bool finished_ = false;
};

} // namespace vsp
