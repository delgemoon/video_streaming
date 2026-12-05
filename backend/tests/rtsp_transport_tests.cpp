#include "live/rtsp_transport.hpp"
#include <boost/test/unit_test.hpp>

#include <gst/gst.h>

#include <cstdio>

BOOST_AUTO_TEST_CASE(transport_names_map_to_gstreamer_flags) {
    gst_init(nullptr, nullptr);
    auto* src = gst_element_factory_make("rtspsrc", nullptr);
    BOOST_REQUIRE_MESSAGE(src, "rtspsrc is not installed");
    struct Test { const char* name; unsigned flags; };
    const Test tests[] = {
        {"tcp", 4}, {"udp", 1}, {"udp-mcast", 2}, {"tcp+udp", 5},
        {"udp+tcp", 5}, {"udp+udp-mcast", 3}, {"tcp+udp-mcast", 6}, {"auto", 7}
    };
    for (const auto& test : tests) {
        auto value = vsp::rtsp_protocol_flags(test.name);
        BOOST_REQUIRE_MESSAGE(value, "missing mapping for " << test.name);
        gst_util_set_object_arg(G_OBJECT(src), "protocols", value->data());
        guint flags = 0;
        g_object_get(src, "protocols", &flags, nullptr);
        BOOST_CHECK_EQUAL(flags, test.flags);
    }
    BOOST_CHECK(!vsp::rtsp_protocol_flags("invalid"));
    BOOST_CHECK(!vsp::rtsp_protocol_flags(""));
    gst_object_unref(src);
}
