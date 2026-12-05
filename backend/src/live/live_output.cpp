#include "live/live_output.hpp"

#include <spdlog/spdlog.h>

namespace vsp {

LiveOutput::LiveOutput(std::filesystem::path dir, unsigned segment_ms, unsigned part_ms, unsigned window_segments,
                       std::string name, PlaylistListener on_playlist)
    : dir_(std::move(dir)), segment_ms_(segment_ms), part_ms_(part_ms), window_segments_(window_segments),
      name_(std::move(name)), on_playlist_(std::move(on_playlist)) {
    std::filesystem::create_directories(dir_);
}

unsigned LiveOutput::begin_generation() {
    std::lock_guard lk(mu_);
    return ++generation_;
}

std::shared_ptr<CmafPackager> LiveOutput::attach(const Rendition& r) {
    std::lock_guard lk(mu_);
    auto it = packagers_.find(r.name);
    if (it != packagers_.end()) {
        it->second->begin_new_source();
        return it->second;
    }
    PackagerConfig pc;
    pc.out_dir = dir_ / r.path;
    pc.segment_ms = segment_ms_;
    pc.part_ms = part_ms_;
    pc.name = name_ + "/" + r.name;
    pc.live = true;
    pc.window_segments = window_segments_;
    pc.on_update = on_playlist_;
    auto p = std::make_shared<CmafPackager>(std::move(pc));
    packagers_.emplace(r.name, p);
    return p;
}

std::vector<std::pair<std::string, std::shared_ptr<CmafPackager>>> LiveOutput::all() const {
    std::lock_guard lk(mu_);
    return {packagers_.begin(), packagers_.end()};
}

void LiveOutput::finish_all() {
    std::vector<std::shared_ptr<CmafPackager>> ps;
    {
        std::lock_guard lk(mu_);
        if (finished_) return;
        finished_ = true;
        for (auto& [k, p] : packagers_) ps.push_back(p);
    }
    for (auto& p : ps) p->finish();
}

unsigned LiveOutput::attach_generation() const {
    std::lock_guard lk(mu_);
    return generation_;
}

double LiveOutput::duration_s() const {
    double d = 0;
    for (const auto& [k, p] : all()) d = std::max(d, p->stats().total_duration_s);
    return d;
}

} // namespace vsp
