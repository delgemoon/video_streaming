#pragma once

#include <spdlog/spdlog.h>
#include <source_location>

namespace vsp::log {

inline void init(const std::string& level) {
    spdlog::set_pattern("[%Y-%m-%d %H:%M:%S.%e] [%^%l%$] [%t] [%s:%#] %v");
    spdlog::set_level(spdlog::level::from_str(level));
    spdlog::flush_on(spdlog::level::warn);
}

inline spdlog::source_loc source(std::source_location location) {
    return {location.file_name(), static_cast<int>(location.line()), location.function_name()};
}

} // namespace vsp::log
