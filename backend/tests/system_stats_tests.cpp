#include "observability/system_stats.hpp"
#include "observability/metrics.hpp"

#include <boost/test/unit_test.hpp>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <string>
#include <thread>

BOOST_AUTO_TEST_CASE(cpu_sampling_and_optional_gpu_metrics) {
    const char* env = std::getenv("VSP_TEST_NVML_MODE");
    BOOST_REQUIRE(env);
    const std::string mode(env);
    vsp::SystemStats sampler;
    const auto first = sampler.last();
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    const auto s = sampler.sample();
    BOOST_CHECK_GT(s.cores, 0);
    BOOST_CHECK_GT(s.process_rss_bytes, 0);
    BOOST_CHECK_GE(s.sampled_at_ms, first.sampled_at_ms);
    BOOST_CHECK(std::isfinite(s.process_cpu_percent));
    BOOST_CHECK_GE(s.process_cpu_percent, 0);
    BOOST_CHECK_GE(s.host_cpu_percent, 0);
    BOOST_CHECK_LE(s.host_cpu_percent, 100);
    const auto j = s.to_json();
    const auto exposition = vsp::metrics::Registry::global().expose();
    BOOST_CHECK(j.contains("sampled_at"));
    if (mode == "available" || mode == "partial") {
        BOOST_REQUIRE_EQUAL(s.gpus.size(), 1);
        BOOST_CHECK(s.gpu_available);
        BOOST_REQUIRE(s.gpus[0].utilization);
        BOOST_CHECK_EQUAL(*s.gpus[0].utilization, 0.25);
        BOOST_CHECK_EQUAL(j["gpus"][0]["memory_used"], 2048);
        BOOST_CHECK(exposition.find("vsp_gpu_utilization_ratio{gpu=\"0\"} 0.25") != std::string::npos);
        if (mode == "partial") {
            BOOST_CHECK(!s.gpus[0].encoder);
            BOOST_CHECK(j["gpus"][0]["encoder"].is_null());
            BOOST_CHECK(exposition.find("vsp_gpu_encoder_utilization_ratio{") == std::string::npos);
        } else {
            BOOST_REQUIRE(s.gpus[0].encoder);
            BOOST_CHECK_EQUAL(*s.gpus[0].encoder, 0.1);
        }
    } else {
        BOOST_CHECK(!s.gpu_available);
        BOOST_CHECK(s.gpus.empty());
        BOOST_CHECK(j["gpus"].empty());
        for (const auto* metric : {"vsp_gpu_utilization_ratio{", "vsp_gpu_encoder_utilization_ratio{",
                                  "vsp_gpu_decoder_utilization_ratio{", "vsp_gpu_memory_used_bytes{",
                                  "vsp_gpu_temperature_celsius{"})
            BOOST_CHECK(exposition.find(metric) == std::string::npos);
        if (mode == "lost") BOOST_CHECK(first.gpu_available);
    }
}
