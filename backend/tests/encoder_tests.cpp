#include "media/encoder_detect.hpp"

#include <boost/test/unit_test.hpp>
#include <gst/gst.h>

namespace {
void remove_factory(const char* name) {
    if (auto* factory = gst_element_factory_find(name)) {
        gst_registry_remove_feature(gst_registry_get(), GST_PLUGIN_FEATURE(factory));
        gst_object_unref(factory);
    }
}
}

BOOST_AUTO_TEST_CASE(cpu_only_encoder_selection_and_failure_without_any_encoder) {
    gst_init(nullptr, nullptr);
    for (const auto* name : {"nvh264enc", "vah264enc", "vaapih264enc", "qsvh264enc"}) remove_factory(name);
    auto automatic = vsp::detect_encoders("auto");
    BOOST_CHECK(!automatic.video.hardware);
    BOOST_CHECK(automatic.video.usable);
    BOOST_CHECK(!automatic.audio_element.empty());
    auto fallback = vsp::detect_encoders("nvenc");
    BOOST_CHECK(!fallback.video.hardware);
    BOOST_CHECK_EQUAL(fallback.video.element, automatic.video.element);
    auto* encoder = gst_element_factory_make(fallback.video.element.c_str(), nullptr);
    BOOST_REQUIRE(encoder);
    vsp::configure_video_encoder(encoder, fallback.video, 700, 30, true);
    guint bitrate = 0;
    g_object_get(encoder, "bitrate", &bitrate, nullptr);
    BOOST_CHECK_EQUAL(bitrate, fallback.video.element == "openh264enc" ? 700000 : 700);
    gst_object_unref(encoder);
    auto* audio = gst_element_factory_make(fallback.audio_element.c_str(), nullptr);
    BOOST_REQUIRE(audio);
    vsp::configure_audio_encoder(audio, fallback.audio_element, 128);
    gst_object_unref(audio);
    remove_factory("x264enc");
    remove_factory("openh264enc");
    BOOST_CHECK_THROW(vsp::detect_encoders("auto"), std::runtime_error);
}
