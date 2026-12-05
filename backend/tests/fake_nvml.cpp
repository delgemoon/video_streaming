#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace {
bool initialized = false;
unsigned samples = 0;
bool mode(const char* expected) {
    const char* value = std::getenv("VSP_TEST_NVML_MODE");
    return value && std::strcmp(value, expected) == 0;
}
bool unavailable() { return mode("unsupported") || (mode("lost") && samples > 1); }
}

extern "C" {
int nvmlInit_v2() {
    if (mode("unavailable")) return 9;
    initialized = true;
    return 0;
}
int nvmlShutdown() {
    if (!initialized) std::abort();
    initialized = false;
    return 0;
}
int nvmlDeviceGetCount_v2(unsigned* n) { *n = mode("empty") ? 0 : 1; return 0; }
int nvmlDeviceGetHandleByIndex_v2(unsigned, void** device) {
    static int handle;
    *device = &handle;
    return 0;
}
int nvmlDeviceGetName(void*, char* name, unsigned length) { std::snprintf(name, length, "Test GPU"); return 0; }
struct Utilization { unsigned gpu, memory; };
struct Memory { unsigned long long total, free, used; };
int nvmlDeviceGetUtilizationRates(void*, Utilization* out) {
    ++samples;
    if (unavailable()) return 3;
    *out = {25, 10};
    return 0;
}
int nvmlDeviceGetEncoderUtilization(void*, unsigned* out, unsigned* period) {
    if (unavailable() || mode("partial")) return 3;
    *out = 10; *period = 1000; return 0;
}
int nvmlDeviceGetDecoderUtilization(void*, unsigned* out, unsigned* period) {
    if (unavailable() || mode("partial")) return 3;
    *out = 15; *period = 1000; return 0;
}
int nvmlDeviceGetMemoryInfo(void*, Memory* out) {
    if (unavailable()) return 3;
    *out = {8192, 6144, 2048}; return 0;
}
int nvmlDeviceGetTemperature(void*, int, unsigned* out) {
    if (unavailable() || mode("partial")) return 3;
    *out = 45; return 0;
}
int nvmlDeviceGetEncoderStats(void*, unsigned* sessions, unsigned* fps, unsigned* latency) {
    if (unavailable() || mode("partial")) return 3;
    *sessions = 2; *fps = 30; *latency = 100; return 0;
}
}
