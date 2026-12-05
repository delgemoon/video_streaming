#pragma once

// Lightweight host/process resource sampling for the live dashboards and SSE stats:
//  - process and host CPU percent from /proc (delta between samples)
//  - GPU utilisation / NVENC / NVDEC / memory / temperature through NVML, loaded with dlopen so
//    there is no build or runtime dependency on the NVIDIA driver being present.
// sample() is cheap (microseconds) and intended to be called every 1-2 s from one thread.

#include <cstdint>
#include <mutex>
#include <nlohmann/json.hpp>
#include <optional>
#include <string>
#include <vector>

namespace vsp {

struct GpuSample {
    unsigned index = 0;
    std::string name;
    std::optional<double> utilization;       // 0-1; absent when NVML cannot read the metric
    std::optional<double> encoder;
    std::optional<double> decoder;
    std::optional<uint64_t> memory_used;
    std::optional<uint64_t> memory_total;
    std::optional<unsigned> temperature_c;
    std::optional<unsigned> encoder_sessions;
};

struct SystemSample {
    double process_cpu_percent = 0;   // 100 = one full core
    double host_cpu_percent = 0;      // 0-100 across all cores
    unsigned cores = 0;
    uint64_t process_rss_bytes = 0;
    std::vector<GpuSample> gpus;
    bool gpu_available = false;
    int64_t sampled_at_ms = 0;

    nlohmann::json to_json() const;
};

class SystemStats {
public:
    static SystemStats& global();
    SystemStats();
    ~SystemStats();

    // Takes a new sample (and publishes it to the Prometheus gauges). Thread-safe.
    SystemSample sample();
    SystemSample last() const;

private:
    struct Nvml;
    void sample_cpu(SystemSample& out);
    void sample_gpu(SystemSample& out);

    mutable std::mutex mu_;
    SystemSample last_;
    uint64_t prev_proc_ticks_ = 0, prev_host_busy_ = 0, prev_host_total_ = 0;
    int64_t prev_wall_ms_ = 0;
    Nvml* nvml_ = nullptr;
};

} // namespace vsp
