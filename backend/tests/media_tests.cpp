#include "core/config.hpp"
#include "live/live_output.hpp"
#include "live/live_pipeline.hpp"
#include "media/gst_init.hpp"
#include "media/ladder.hpp"
#include "media/thumbnail.hpp"
#include "media/transcoder.hpp"
#include "test_support.hpp"

#include <cstring>
#include <fstream>
#include <future>
#include <gst/gst.h>
#include <vector>

using namespace vsp;
using namespace std::chrono_literals;

namespace {
std::string read(const std::filesystem::path& path) {
    std::ifstream file(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(file), {}};
}

void software_only() {
    gst_platform_init();
    auto* factories = gst_element_factory_list_get_elements(GST_ELEMENT_FACTORY_TYPE_DECODER, GST_RANK_NONE);
    for (auto* entry = factories; entry; entry = entry->next) {
        auto* factory = GST_ELEMENT_FACTORY(entry->data);
        if (std::string_view(gst_element_factory_get_klass(factory)).find("Hardware") != std::string_view::npos)
            gst_plugin_feature_set_rank(GST_PLUGIN_FEATURE(factory), GST_RANK_NONE);
    }
    gst_plugin_feature_list_free(factories);
}

void generate_file(const std::filesystem::path& path, bool flv) {
    software_only();
    const std::string desc =
        "videotestsrc num-buffers=120 ! video/x-raw,width=320,height=240,framerate=30/1 ! "
        "x264enc tune=zerolatency speed-preset=ultrafast key-int-max=30 ! h264parse ! queue ! mux. "
        "audiotestsrc num-buffers=188 ! audio/x-raw,rate=48000 ! avenc_aac ! aacparse ! queue ! mux. " +
        std::string(flv ? "flvmux" : "mp4mux") + " name=mux ! filesink location=\"" + path.string() + "\"";
    GError* error = nullptr;
    auto* pipeline = gst_parse_launch(desc.c_str(), &error);
    BOOST_REQUIRE_MESSAGE(!error && pipeline, (error ? error->message : "cannot create fixture pipeline"));
    BOOST_REQUIRE(gst_element_set_state(pipeline, GST_STATE_PLAYING) != GST_STATE_CHANGE_FAILURE);
    auto* bus = gst_element_get_bus(pipeline);
    auto* message = gst_bus_timed_pop_filtered(bus, 15 * GST_SECOND,
        static_cast<GstMessageType>(GST_MESSAGE_EOS | GST_MESSAGE_ERROR));
    const bool success = message && GST_MESSAGE_TYPE(message) == GST_MESSAGE_EOS;
    if (message) gst_message_unref(message);
    gst_object_unref(bus);
    gst_element_set_state(pipeline, GST_STATE_NULL);
    gst_object_unref(pipeline);
    BOOST_REQUIRE_MESSAGE(success, "software fixture encoding failed");
}

double decoded_fps(const std::filesystem::path& path, double* first_pts = nullptr) {
    const auto desc = "filesrc location=\"" + path.string() +
        "\" ! qtdemux ! h264parse name=encoded ! avdec_h264 ! fakesink name=frames sync=false signal-handoffs=true";
    GError* error = nullptr;
    auto* pipeline = gst_parse_launch(desc.c_str(), &error);
    BOOST_REQUIRE_MESSAGE(!error && pipeline, (error ? error->message : "cannot create decode pipeline"));
    std::vector<GstClockTime> timestamps;
    std::vector<bool> keyframes;
    auto* parser = gst_bin_get_by_name(GST_BIN(pipeline), "encoded");
    auto* encoded = gst_element_get_static_pad(parser, "src");
    gst_pad_add_probe(encoded, GST_PAD_PROBE_TYPE_BUFFER,
        +[](GstPad*, GstPadProbeInfo* info, gpointer data) -> GstPadProbeReturn {
            auto* buffer = GST_PAD_PROBE_INFO_BUFFER(info);
            static_cast<std::vector<bool>*>(data)->push_back(!GST_BUFFER_FLAG_IS_SET(buffer, GST_BUFFER_FLAG_DELTA_UNIT));
            return GST_PAD_PROBE_OK;
        }, &keyframes, nullptr);
    gst_object_unref(encoded);
    gst_object_unref(parser);
    auto* sink = gst_bin_get_by_name(GST_BIN(pipeline), "frames");
    g_signal_connect(sink, "handoff",
        G_CALLBACK(+[](GstElement*, GstBuffer* buffer, GstPad*, gpointer data) {
            static_cast<std::vector<GstClockTime>*>(data)->push_back(GST_BUFFER_PTS(buffer));
        }), &timestamps);
    gst_object_unref(sink);
    BOOST_REQUIRE(gst_element_set_state(pipeline, GST_STATE_PLAYING) != GST_STATE_CHANGE_FAILURE);
    auto* bus = gst_element_get_bus(pipeline);
    auto* message = gst_bus_timed_pop_filtered(bus, 15 * GST_SECOND,
        static_cast<GstMessageType>(GST_MESSAGE_EOS | GST_MESSAGE_ERROR));
    const bool success = message && GST_MESSAGE_TYPE(message) == GST_MESSAGE_EOS;
    if (message) gst_message_unref(message);
    gst_object_unref(bus);
    gst_element_set_state(pipeline, GST_STATE_NULL);
    gst_object_unref(pipeline);
    BOOST_REQUIRE_MESSAGE(success, "generated fragment could not be decoded");
    BOOST_REQUIRE(!keyframes.empty());
    BOOST_CHECK_MESSAGE(keyframes.front(), "fragment must begin with an independent video frame");
    BOOST_REQUIRE_GT(timestamps.size(), 1);
    for (size_t i = 0; i < timestamps.size(); ++i) {
        BOOST_REQUIRE(timestamps[i] != GST_CLOCK_TIME_NONE);
        if (i) BOOST_REQUIRE_GT(timestamps[i], timestamps[i - 1]);
    }
    if (first_pts) *first_pts = static_cast<double>(timestamps.front()) / GST_SECOND;
    return static_cast<double>(timestamps.size() - 1) * GST_SECOND / (timestamps.back() - timestamps.front());
}

EncoderInfo x264() {
    EncoderInfo info;
    info.id = "x264";
    info.element = "x264enc";
    info.raw_format = "I420";
    info.usable = true;
    return info;
}
}

BOOST_AUTO_TEST_CASE(software_probe_transcode_and_thumbnail) {
    test::TempDirectory temp;
    const auto source = temp.path / "source.mp4";
    generate_file(source, false);
    auto probe = probe_file(source);
    BOOST_REQUIRE_MESSAGE(probe, (probe ? "" : probe.error()));
    BOOST_CHECK_EQUAL(probe->width, 320);
    BOOST_CHECK_EQUAL(probe->height, 240);
    BOOST_CHECK_CLOSE(probe->fps(), 30.0, 0.1);
    BOOST_CHECK(!probe_file(temp.path / "missing.mp4"));
    TranscodeRequest req;
    req.source = source;
    req.out_dir = temp.path / "output";
    req.probe = *probe;
    req.encoder = x264();
    req.audio_encoder = "avenc_aac";
    req.renditions = build_renditions(*probe, {}, 128);
    req.segment_ms = 1000;
    req.part_ms = 500;
    std::filesystem::create_directories(req.out_dir);
    std::atomic<bool> cancel{false};
    auto result = run_transcode(req, [](const TranscodeProgress& p) {
        BOOST_CHECK_GE(p.fraction, 0);
        BOOST_CHECK_LE(p.fraction, 1);
    }, cancel);
    BOOST_REQUIRE_MESSAGE(result, (result ? "" : result.error()));
    BOOST_REQUIRE_EQUAL(result->renditions.size(), 2);
    BOOST_CHECK(!result->renditions[0].codecs.empty());
    const auto playlist = read(req.out_dir / "v_240p/index.m3u8");
    BOOST_CHECK(playlist.find("#EXT-X-ENDLIST") != std::string::npos);
    BOOST_CHECK(read(req.out_dir / "a_128k/index.m3u8").find("#EXT-X-ENDLIST") != std::string::npos);
    BOOST_CHECK(read(req.out_dir / "master.m3u8").find("RESOLUTION=320x240") != std::string::npos);
    auto thumbnail = generate_thumbnail(source, temp.path / "poster.jpg", 500, 160);
    BOOST_REQUIRE_MESSAGE(thumbnail, (thumbnail ? "" : thumbnail.error()));
    BOOST_CHECK_GT(std::filesystem::file_size(temp.path / "poster.jpg"), 100);
}

BOOST_AUTO_TEST_CASE(live_cpu_passthrough_and_custom_output) {
    test::TempDirectory temp;
    const auto source = temp.path / "source.flv";
    generate_file(source, true);
    const auto bytes = read(source);
    BOOST_REQUIRE_GT(bytes.size(), 13);
    for (int mode : {0, 1, 2}) {
        const bool custom = mode == 1;
        LivePipelineConfig cfg;
        cfg.name = mode == 2 ? "cpu-variants" : custom ? "cpu-custom" : "cpu-passthrough";
        const auto dir = temp.path / cfg.name;
        cfg.output = std::make_shared<LiveOutput>(dir, 1000, 500, 0, cfg.name, nullptr);
        cfg.encoder = x264();
        cfg.audio_encoder = "avenc_aac";
        cfg.segment_ms = 1000;
        cfg.output_height = custom ? 144 : 0;
        cfg.output_fps = custom ? 15 : 0;
        if (mode == 2) {
            cfg.output_height = 144;
            cfg.output_fps = 24;
            cfg.output_variants = {{360, 10}, {360, 15}, {720, 15}, {720, 30}};
        }
        cfg.connect_timeout_s = 5;
        cfg.stall_timeout_s = 5;
        std::atomic<unsigned> located_events{0};
        cfg.on_event = [&](const std::string&, const std::string&, std::source_location location) {
            BOOST_CHECK(std::string_view(location.file_name()).ends_with("live_pipeline.cpp"));
            BOOST_CHECK_GT(location.line(), 0);
            ++located_events;
        };
        std::promise<LiveEndInfo> ended;
        auto future = ended.get_future();
        auto pipeline = std::make_shared<LivePipeline>(cfg);
        pipeline->start([](const LiveInfo&) {}, [&](const LiveEndInfo& end) { ended.set_value(end); });
        for (size_t pos = 13; pos + 15 <= bytes.size();) {
            const auto* tag = reinterpret_cast<const uint8_t*>(bytes.data() + pos);
            const uint32_t length = (uint32_t{tag[1]} << 16) | (uint32_t{tag[2]} << 8) | tag[3];
            const uint32_t timestamp = (uint32_t{tag[7]} << 24) | (uint32_t{tag[4]} << 16) |
                                       (uint32_t{tag[5]} << 8) | tag[6];
            BOOST_REQUIRE_LE(pos + 15 + length, bytes.size());
            if (tag[0] == 8 || tag[0] == 9) {
                auto buffer = pipeline->allocate(tag[0], length);
                std::memcpy(buffer.data, tag + 11, length);
                pipeline->on_media(tag[0], timestamp, buffer);
            } else if (tag[0] == 18) {
                pipeline->on_data(timestamp, tag + 11, length);
            }
            pos += 15 + length;
        }
        pipeline->on_end("test completed");
        BOOST_REQUIRE(future.wait_for(15s) == std::future_status::ready);
        const auto end = future.get();
        BOOST_CHECK_MESSAGE(end.error.empty(), end.error);
        BOOST_CHECK(end.had_media);
        BOOST_CHECK_GT(located_events.load(), 0);
        cfg.output->finish_all();
        BOOST_CHECK_GT(pipeline->stats().video_frames, 0);
        BOOST_CHECK_EQUAL(cfg.output->attach_generation(), 1);
        const auto master = read(dir / "master.m3u8");
        BOOST_CHECK(master.find("#EXT-X-MEDIA:TYPE=AUDIO") != std::string::npos);
        if (mode == 2) {
            BOOST_CHECK_EQUAL(cfg.output->all().size(), 5);
            std::vector<double> starts;
            for (const auto& variant : cfg.output_variants) {
                const auto name = std::to_string(variant.height) + "p_" + std::to_string(variant.fps) + "fps";
                BOOST_CHECK(master.find("v_" + name + "/index.m3u8") != std::string::npos);
                BOOST_CHECK(master.find("FRAME-RATE=" + std::to_string(variant.fps) + ".000") != std::string::npos);
                const auto rendition_dir = dir / ("v_" + name);
                const auto playlist = read(rendition_dir / "index.m3u8");
                BOOST_CHECK(playlist.find("#EXT-X-INDEPENDENT-SEGMENTS") != std::string::npos);
                for (unsigned segment : {1, 2}) {
                    const auto fragment = temp.path / (name + "_" + std::to_string(segment) + ".mp4");
                    {
                        std::ofstream file(fragment, std::ios::binary);
                        file << read(rendition_dir / "init.mp4")
                             << read(rendition_dir / (segment == 1 ? "seg_000001.m4s" : "seg_000002.m4s"));
                    }
                    const auto actual = probe_file(fragment);
                    BOOST_REQUIRE_MESSAGE(actual, (actual ? "" : actual.error()));
                    BOOST_CHECK_EQUAL(actual->height, variant.height);
                    BOOST_CHECK_EQUAL(actual->width, variant.height * 4 / 3);
                    double start = 0;
                    BOOST_CHECK_CLOSE(decoded_fps(fragment, &start), static_cast<double>(variant.fps), 0.2);
                    starts.push_back(start);
                }
            }
            for (size_t i = 2; i < starts.size(); ++i)
                BOOST_CHECK_SMALL(starts[i] - starts[i % 2], 0.034);
            BOOST_CHECK_CLOSE(starts[1] - starts[0], 1.0, 3.4);
            continue;
        }
        BOOST_CHECK(master.find(custom ? "RESOLUTION=192x144" : "RESOLUTION=320x240") != std::string::npos);
        if (custom) BOOST_CHECK(master.find("FRAME-RATE=15.000") != std::string::npos);
        const auto rendition_dir = dir / (custom ? "v_144p" : "v_source");
        const auto fragment = temp.path / (cfg.name + ".mp4");
        {
            std::ofstream file(fragment, std::ios::binary);
            file << read(rendition_dir / "init.mp4") << read(rendition_dir / "seg_000001.m4s");
        }
        auto actual = probe_file(fragment);
        BOOST_REQUIRE_MESSAGE(actual, (actual ? "" : actual.error()));
        BOOST_CHECK_EQUAL(actual->height, custom ? 144 : 240);
        // Discoverer can report unknown FPS for fragments; decoded PTS verifies the actual cadence.
        BOOST_CHECK_CLOSE(decoded_fps(fragment), custom ? 15.0 : 30.0, 0.2);
    }
}

BOOST_AUTO_TEST_CASE(live_pts_lookup_and_output_generations) {
    LivePipeline::PtsRing ring;
    BOOST_CHECK_EQUAL(ring.lookup(1000), 0);
    ring.note(1000, 123);
    BOOST_CHECK_EQUAL(ring.lookup(1000), 123);
    ring.note(1000 + LivePipeline::PtsRing::N * 1000, 456);
    BOOST_CHECK_EQUAL(ring.lookup(1000), 0);
    test::TempDirectory temp;
    LiveOutput output(temp.path, 2000, 500, 3, "test", nullptr);
    BOOST_CHECK_EQUAL(output.begin_generation(), 1);
    Rendition r;
    r.name = "source";
    r.path = "v_source";
    auto first = output.attach(r);
    BOOST_CHECK_EQUAL(output.begin_generation(), 2);
    BOOST_CHECK(output.attach(r) == first);
    BOOST_CHECK_EQUAL(output.all().size(), 1);
    BOOST_CHECK_EQUAL(output.duration_s(), 0);
    output.finish_all();
    output.finish_all();
}

BOOST_AUTO_TEST_CASE(config_thread_and_job_defaults) {
    Config cfg;
    BOOST_CHECK_GE(cfg.effective_http_threads(), 2);
    BOOST_CHECK_EQUAL(cfg.effective_jobs(true), 1);
    BOOST_CHECK_EQUAL(cfg.effective_jobs(false), 2);
    cfg.http_threads = 3;
    cfg.concurrent_jobs = 4;
    BOOST_CHECK_EQUAL(cfg.effective_http_threads(), 3);
    BOOST_CHECK_EQUAL(cfg.effective_jobs(true), 4);
    BOOST_CHECK_EQUAL(cfg.db_path(), cfg.data_dir / "vsp.sqlite3");
}
