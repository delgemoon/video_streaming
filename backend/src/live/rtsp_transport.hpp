#pragma once

#include <optional>
#include <string_view>

namespace vsp {

// The GStreamer flags are an allowed set, not a preference order.
inline std::optional<std::string_view> rtsp_protocol_flags(std::string_view transport) {
    if (transport == "auto") return "udp+udp-mcast+tcp";
    if (transport == "tcp" || transport == "udp" || transport == "udp-mcast" ||
        transport == "tcp+udp" || transport == "udp+tcp" ||
        transport == "udp+udp-mcast" || transport == "tcp+udp-mcast")
        return transport;
    return std::nullopt;
}

} // namespace vsp
