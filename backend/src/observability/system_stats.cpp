#include "observability/system_stats.hpp"

#include "core/util.hpp"
#include "observability/vsp_metrics.hpp"

#include <algorithm>
#include <dlfcn.h>
#include <fstream>
#include <spdlog/spdlog.h>
#include <sstream>
#include <unistd.h>

namespace vsp {

// ---------------------------------------------------------------------------------------------
// NVML via dlopen (subset of the API we need)

struct SystemStats::Nvml {
    void* lib = nullptr;
    bool initialized = false;
    using Device = void*;
    struct Utilization { unsigned gpu, memory; };
    struct Memory { unsigned long long total, free, used; };

    int (*init)() = nullptr;
    int (*shutdown)() = nullptr;
    int (*device_count)(unsigned*) = nullptr;
    int (*device_by_index)(unsigned, Device*) = nullptr;
    int (*device_name)(Device, char*, unsigned) = nullptr;
    int (*utilization)(Device, Utilization*) = nullptr;
    int (*encoder_util)(Device, unsigned*, unsigned*) = nullptr;
    int (*decoder_util)(Device, unsigned*, unsigned*) = nullptr;
    int (*memory_info)(Device, Memory*) = nullptr;
    int (*temperature)(Device, int, unsigned*) = nullptr;
    int (*encoder_stats)(Device, unsigned*, unsigned*, unsigned*) = nullptr;
    std::vector<Device> devices;
    std::vector<std::string> names;
    std::vector<unsigned> indices;

    bool load() {
        lib = dlopen("libnvidia-ml.so.1", RTLD_NOW | RTLD_LOCAL);
        if (!lib) return false;
        auto sym = [&](const char* n) { return dlsym(lib, n); };
        init = reinterpret_cast<decltype(init)>(sym("nvmlInit_v2"));
        shutdown = reinterpret_cast<decltype(shutdown)>(sym("nvmlShutdown"));
        device_count = reinterpret_cast<decltype(device_count)>(sym("nvmlDeviceGetCount_v2"));
        device_by_index = reinterpret_cast<decltype(device_by_index)>(sym("nvmlDeviceGetHandleByIndex_v2"));
        device_name = reinterpret_cast<decltype(device_name)>(sym("nvmlDeviceGetName"));
        utilization = reinterpret_cast<decltype(utilization)>(sym("nvmlDeviceGetUtilizationRates"));
        encoder_util = reinterpret_cast<decltype(encoder_util)>(sym("nvmlDeviceGetEncoderUtilization"));
        decoder_util = reinterpret_cast<decltype(decoder_util)>(sym("nvmlDeviceGetDecoderUtilization"));
        memory_info = reinterpret_cast<decltype(memory_info)>(sym("nvmlDeviceGetMemoryInfo"));
        temperature = reinterpret_cast<decltype(temperature)>(sym("nvmlDeviceGetTemperature"));
        encoder_stats = reinterpret_cast<decltype(encoder_stats)>(sym("nvmlDeviceGetEncoderStats"));
        if (!init || !shutdown || !device_count || !device_by_index || !utilization) return false;
        if (init() != 0) return false;
        initialized = true;
        unsigned n = 0;
        if (device_count(&n) != 0) return false;
        for (unsigned i = 0; i < n; ++i) {
            Device d = nullptr;
            if (device_by_index(i, &d) != 0) continue;
            devices.push_back(d);
            indices.push_back(i);
            char name[96] = "GPU";
            if (device_name) device_name(d, name, sizeof name);
            names.emplace_back(name);
        }
        return !devices.empty();
    }
    ~Nvml() {
        if (lib) {
            if (initialized) shutdown();
            dlclose(lib);
        }
    }
};

// ---------------------------------------------------------------------------------------------

nlohmann::json SystemSample::to_json() const {
    const auto value_or_null = [](const auto& value) {
        return value ? nlohmann::json(*value) : nlohmann::json(nullptr);
    };
    nlohmann::json gpus_j = nlohmann::json::array();
    for (const auto& g : gpus)
        gpus_j.push_back({{"index", g.index}, {"name", g.name}, {"utilization", value_or_null(g.utilization)},
                          {"encoder", value_or_null(g.encoder)}, {"decoder", value_or_null(g.decoder)},
                          {"memory_used", value_or_null(g.memory_used)}, {"memory_total", value_or_null(g.memory_total)},
                          {"temperature_c", value_or_null(g.temperature_c)},
                          {"encoder_sessions", value_or_null(g.encoder_sessions)}});
    return {{"process_cpu_percent", process_cpu_percent}, {"host_cpu_percent", host_cpu_percent}, {"cores", cores},
            {"process_rss_bytes", process_rss_bytes}, {"gpu_available", gpu_available}, {"gpus", gpus_j},
            {"sampled_at", util::iso8601(sampled_at_ms)}};
}

SystemStats& SystemStats::global() {
    static SystemStats s;
    return s;
}

SystemStats::SystemStats() {
    auto* n = new Nvml;
    if (n->load()) {
        nvml_ = n;
        SPDLOG_INFO("NVML loaded: {} GPU(s) [{}]", n->devices.size(), n->names.empty() ? "" : n->names[0]);
    } else {
        delete n;
        SPDLOG_DEBUG("NVML unavailable; GPU stats disabled");
    }
    sample();   // prime the CPU deltas
}

SystemStats::~SystemStats() { delete nvml_; }

SystemSample SystemStats::last() const {
    std::lock_guard lk(mu_);
    return last_;
}

void SystemStats::sample_cpu(SystemSample& out) {
    static const long clk = sysconf(_SC_CLK_TCK);
    static const long page = sysconf(_SC_PAGESIZE);
    out.cores = static_cast<unsigned>(sysconf(_SC_NPROCESSORS_ONLN));
    const int64_t now = util::now_ms();

    // process: utime + stime from /proc/self/stat
    {
        std::ifstream st("/proc/self/stat");
        std::string line;
        std::getline(st, line);
        auto rp = line.rfind(')');
        if (rp != std::string::npos) {
            std::istringstream ss(line.substr(rp + 2));
            std::string tok;
            unsigned long long utime = 0, stime = 0;
            long long rss = 0;
            for (int i = 0; ss >> tok; ++i) {
                if (i == 11) utime = std::stoull(tok);
                else if (i == 12) stime = std::stoull(tok);
                else if (i == 21) { rss = std::stoll(tok); break; }
            }
            uint64_t ticks = utime + stime;
            if (prev_wall_ms_ && now > prev_wall_ms_) {
                double dt = (now - prev_wall_ms_) / 1000.0;
                out.process_cpu_percent = 100.0 * static_cast<double>(ticks - prev_proc_ticks_) / clk / dt;
            }
            prev_proc_ticks_ = ticks;
            out.process_rss_bytes = static_cast<uint64_t>(rss) * page;
        }
    }
    // host: first line of /proc/stat
    {
        std::ifstream st("/proc/stat");
        std::string cpu;
        unsigned long long user, nice, sys, idle, iowait, irq, softirq, steal;
        if (st >> cpu >> user >> nice >> sys >> idle >> iowait >> irq >> softirq >> steal) {
            uint64_t busy = user + nice + sys + irq + softirq + steal;
            uint64_t total = busy + idle + iowait;
            if (prev_host_total_ && total > prev_host_total_)
                out.host_cpu_percent = 100.0 * static_cast<double>(busy - prev_host_busy_) / (total - prev_host_total_);
            prev_host_busy_ = busy;
            prev_host_total_ = total;
        }
    }
    prev_wall_ms_ = now;
}

void SystemStats::sample_gpu(SystemSample& out) {
    if (!nvml_) return;
    for (size_t i = 0; i < nvml_->devices.size(); ++i) {
        GpuSample g;
        g.index = nvml_->indices[i];
        g.name = nvml_->names[i];
        Nvml::Device d = nvml_->devices[i];
        Nvml::Utilization u{};
        if (nvml_->utilization(d, &u) == 0) g.utilization = u.gpu / 100.0;
        unsigned v = 0, period = 0;
        if (nvml_->encoder_util && nvml_->encoder_util(d, &v, &period) == 0) g.encoder = v / 100.0;
        if (nvml_->decoder_util && nvml_->decoder_util(d, &v, &period) == 0) g.decoder = v / 100.0;
        Nvml::Memory m{};
        if (nvml_->memory_info && nvml_->memory_info(d, &m) == 0) {
            g.memory_used = m.used;
            g.memory_total = m.total;
        }
        unsigned t = 0;
        if (nvml_->temperature && nvml_->temperature(d, 0 /* NVML_TEMPERATURE_GPU */, &t) == 0) g.temperature_c = t;
        unsigned sessions = 0, fps = 0, lat = 0;
        if (nvml_->encoder_stats && nvml_->encoder_stats(d, &sessions, &fps, &lat) == 0) g.encoder_sessions = sessions;
        if (g.utilization || g.encoder || g.decoder || g.memory_used || g.temperature_c || g.encoder_sessions)
            out.gpus.push_back(std::move(g));
    }
    out.gpu_available = !out.gpus.empty();
}

SystemSample SystemStats::sample() {
    std::lock_guard lk(mu_);
    SystemSample s;
    s.sampled_at_ms = util::now_ms();
    sample_cpu(s);
    sample_gpu(s);
    auto& m = metrics::M();
    m.system_cpu_percent->with({"process"})->set(s.process_cpu_percent);
    m.system_cpu_percent->with({"host"})->set(s.host_cpu_percent);
    for (const auto& previous : last_.gpus) {
        const auto idx = std::to_string(previous.index);
        const auto current = std::find_if(s.gpus.begin(), s.gpus.end(), [&](const GpuSample& gpu) {
            return gpu.index == previous.index;
        });
        const bool absent = current == s.gpus.end();
        if (absent || !current->utilization) m.gpu_utilization_ratio->remove({idx});
        if (absent || !current->encoder) m.gpu_encoder_utilization_ratio->remove({idx});
        if (absent || !current->decoder) m.gpu_decoder_utilization_ratio->remove({idx});
        if (absent || !current->memory_used) m.gpu_memory_used_bytes->remove({idx});
        if (absent || !current->temperature_c) m.gpu_temperature_celsius->remove({idx});
    }
    for (const auto& g : s.gpus) {
        std::string idx = std::to_string(g.index);
        if (g.utilization) m.gpu_utilization_ratio->with({idx})->set(*g.utilization);
        if (g.encoder) m.gpu_encoder_utilization_ratio->with({idx})->set(*g.encoder);
        if (g.decoder) m.gpu_decoder_utilization_ratio->with({idx})->set(*g.decoder);
        if (g.memory_used) m.gpu_memory_used_bytes->with({idx})->set(static_cast<double>(*g.memory_used));
        if (g.temperature_c) m.gpu_temperature_celsius->with({idx})->set(*g.temperature_c);
    }
    last_ = s;
    return s;
}

} // namespace vsp
