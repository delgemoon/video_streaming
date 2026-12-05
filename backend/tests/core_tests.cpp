#include "core/util.hpp"
#include "core/log.hpp"
#include "http/router.hpp"
#include "media/ladder.hpp"

#include <boost/test/unit_test.hpp>
#include <set>
#include <sstream>
#include <spdlog/sinks/ostream_sink.h>

using namespace vsp;

BOOST_AUTO_TEST_CASE(logs_include_original_file_and_line_and_respect_runtime_level) {
    std::ostringstream output;
    auto sink = std::make_shared<spdlog::sinks::ostream_sink_mt>(output);
    auto logger = std::make_shared<spdlog::logger>("source-test", sink);
    struct RestoreLogger {
        std::shared_ptr<spdlog::logger> previous = spdlog::default_logger();
        ~RestoreLogger() { spdlog::set_default_logger(previous); }
    } restore;
    spdlog::set_default_logger(logger);
    log::init("debug");
    const auto info_line = __LINE__ + 1;
    SPDLOG_INFO("source-aware {}", "message");
    BOOST_CHECK(output.str().find("[core_tests.cpp:" + std::to_string(info_line) + "] source-aware message") != std::string::npos);
    SPDLOG_DEBUG("debug remains available");
    BOOST_CHECK(output.str().find("debug remains available") != std::string::npos);
    const auto origin = std::source_location::current();
    const auto forward = [](std::source_location location) {
        spdlog::log(log::source(location), spdlog::level::warn, "forwarded event");
    };
    forward(origin);
    BOOST_CHECK(output.str().find("[core_tests.cpp:" + std::to_string(origin.line()) + "] forwarded event") != std::string::npos);
    logger->set_level(spdlog::level::info);
    SPDLOG_DEBUG("filtered debug");
    BOOST_CHECK(output.str().find("filtered debug") == std::string::npos);
}

BOOST_AUTO_TEST_CASE(ids_are_unique_hex_strings) {
    std::set<std::string> ids;
    for (int i = 0; i < 100; ++i) {
        const auto id = util::generate_id();
        BOOST_CHECK_EQUAL(id.size(), 32);
        BOOST_CHECK(id.find_first_not_of("0123456789abcdef") == std::string::npos);
        BOOST_CHECK(ids.insert(id).second);
    }
}

BOOST_AUTO_TEST_CASE(filenames_and_path_validation) {
    BOOST_CHECK_EQUAL(util::sanitize_filename("../../Test video (1).MOV"), "Test_video_1.MOV");
    BOOST_CHECK_EQUAL(util::sanitize_filename("..."), "source");
    BOOST_CHECK_EQUAL(util::sanitize_filename("C:\\dir\\clip.mp4"), "clip.mp4");
    BOOST_CHECK_EQUAL(util::sanitize_filename(std::string(200, 'a')).size(), 120);
    for (const auto* path : {"v_720p/seg_000001.m4s", "init.mp4", "file-name_2.ts"})
        BOOST_CHECK(util::is_safe_relative_path(path));
    for (const auto* path : {"", "/", "../secret", "a/../b", "/etc/passwd", "a//b", "a/./b", "a/", "a\\b"})
        BOOST_CHECK(!util::is_safe_relative_path(path));
    BOOST_CHECK(!util::is_safe_relative_path(std::string("a\0b", 3)));
}

BOOST_AUTO_TEST_CASE(string_and_time_helpers) {
    BOOST_CHECK_EQUAL(util::trim(" \t camera \r\n"), "camera");
    BOOST_CHECK(util::trim(" \n").empty());
    BOOST_CHECK_EQUAL(util::to_lower("H264"), "h264");
    BOOST_CHECK(util::iequals("Content-Type", "content-type"));
    BOOST_CHECK(!util::iequals("a", "ab"));
    BOOST_CHECK(!util::iequals("a", "b"));
    BOOST_CHECK_EQUAL(util::file_extension_lower("file.MOV"), "mov");
    BOOST_CHECK(util::file_extension_lower("file").empty());
    BOOST_CHECK_EQUAL(util::iso8601(0), "1970-01-01T00:00:00.000Z");
    BOOST_CHECK_EQUAL(util::iso8601(1234), "1970-01-01T00:00:01.234Z");
    BOOST_CHECK_EQUAL(util::format_duration(3723123), "01:02:03.123");
    BOOST_CHECK_EQUAL(util::url_decode("Lobby+cam%2F1%20%ZZ%"), "Lobby cam/1 %ZZ%");
}

BOOST_AUTO_TEST_CASE(media_mime_types) {
    const std::pair<const char*, const char*> cases[] = {
        {"index.m3u8", "application/vnd.apple.mpegurl"}, {"seg.m4s", "video/iso.segment"},
        {"clip.MP4", "video/mp4"}, {"clip.m4v", "video/mp4"}, {"audio.m4a", "audio/mp4"},
        {"clip.ts", "video/mp2t"}, {"poster.jpg", "image/jpeg"}, {"poster.jpeg", "image/jpeg"},
        {"poster.png", "image/png"}, {"poster.webp", "image/webp"}, {"x.json", "application/json"},
        {"x.vtt", "text/vtt"}, {"x.unknown", "application/octet-stream"}
    };
    for (const auto& [path, mime] : cases) BOOST_CHECK_EQUAL(util::mime_for_path(path), mime);
}

BOOST_AUTO_TEST_CASE(router_methods_parameters_and_missing_paths) {
    Router r;
    r.add_json(http::verb::get, "/api/videos/{id}", [](const RequestContext&) { return JsonResponse::ok({}); });
    r.add_sse("/api/events");
    r.add_static("/media/{path...}", [](const RequestContext&) -> std::expected<std::filesystem::path, JsonResponse> {
        return "index.m3u8";
    });
    r.add_upload(http::verb::put, "/upload/{id}", [](const RequestContext&) -> std::expected<UploadSink, JsonResponse> {
        return UploadSink{};
    });
    auto match = r.match(http::verb::get, "/api/videos/hello%20world/");
    BOOST_REQUIRE(match.route);
    BOOST_CHECK_EQUAL(match.params.at("id"), "hello world");
    BOOST_CHECK(r.match(http::verb::head, "/api/videos/id").route);
    auto wrong_method = r.match(http::verb::post, "/api/videos/id");
    BOOST_CHECK(wrong_method.path_matched);
    BOOST_CHECK(!wrong_method.route);
    BOOST_CHECK(!r.match(http::verb::get, "/unknown").path_matched);
    BOOST_CHECK(!r.match(http::verb::get, "/api/videos/a/b").route);
    auto media = r.match(http::verb::get, "/media/id/v_720p/index.m3u8");
    BOOST_REQUIRE(media.route);
    BOOST_CHECK_EQUAL(media.params.at("path"), "id/v_720p/index.m3u8");
    BOOST_CHECK(r.match(http::verb::get, "/api/events").route->kind == HandlerKind::Sse);
    BOOST_CHECK(r.match(http::verb::put, "/upload/id").route->kind == HandlerKind::Upload);
    auto [pattern, names] = Router::compile("/file.json");
    BOOST_CHECK(std::regex_match("/file.json", pattern));
    BOOST_CHECK(!std::regex_match("/fileXjson", pattern));
}

BOOST_AUTO_TEST_CASE(query_parsing_and_json_responses) {
    auto q = Router::parse_query("name=Lobby+cam&flag&name=Last%20value&empty=&escaped=a%26b%3Dc");
    BOOST_CHECK_EQUAL(q.at("name"), "Last value");
    BOOST_CHECK_EQUAL(q.at("escaped"), "a&b=c");
    BOOST_CHECK(q.at("empty").empty());
    BOOST_CHECK(q.at("flag").empty());
    BOOST_CHECK(Router::parse_query("").empty());
    BOOST_CHECK(JsonResponse::created({{"id", "a"}}).status == http::status::created);
    BOOST_CHECK_EQUAL(JsonResponse::error(http::status::bad_request, "bad").body["error"], "bad");
}

BOOST_AUTO_TEST_CASE(ladder_caps_height_and_preserves_even_aspect_ratio) {
    ProbeResult p;
    p.has_video = p.has_audio = true;
    p.width = 1920;
    p.height = 1080;
    p.fps_n = 30;
    auto tiers = build_renditions(p, {}, 128);
    BOOST_REQUIRE_EQUAL(tiers.size(), 6);
    BOOST_CHECK_EQUAL(tiers.front().height, 1080);
    BOOST_CHECK_EQUAL(tiers.back().kind, "audio");
    BOOST_CHECK_EQUAL(tiers.back().bitrate_kbps, 128);
    for (const auto& r : tiers) {
        BOOST_CHECK_LE(r.height, p.height);
        BOOST_CHECK_EQUAL(r.width % 2, 0);
        BOOST_CHECK_EQUAL(r.height % 2, 0);
    }
    TranscodeOptions opts;
    opts.renditions = {"720p"};
    opts.audio_bitrate_kbps = 192;
    tiers = build_renditions(p, opts, 128);
    BOOST_REQUIRE_EQUAL(tiers.size(), 2);
    BOOST_CHECK_EQUAL(tiers[0].height, 720);
    BOOST_CHECK_EQUAL(tiers[1].bitrate_kbps, 192);
    p.fps_n = 60;
    BOOST_CHECK_CLOSE(static_cast<double>(build_renditions(p, opts, 128)[0].bitrate_kbps), 3920.0, 0.03);
}

BOOST_AUTO_TEST_CASE(ladder_small_portrait_and_unmatched_sources) {
    ProbeResult p;
    p.width = 90;
    p.height = 160;
    auto tiers = build_renditions(p, {}, 128);
    BOOST_REQUIRE_EQUAL(tiers.size(), 1);
    BOOST_CHECK_EQUAL(tiers[0].width, 90);
    BOOST_CHECK_EQUAL(tiers[0].height, 160);
    p.width = 720;
    p.height = 1280;
    TranscodeOptions opts;
    opts.renditions = {"not-a-tier"};
    tiers = build_renditions(p, opts, 128);
    BOOST_REQUIRE_EQUAL(tiers.size(), 1);
    BOOST_CHECK_EQUAL(tiers[0].height, 1280);
    p.fps_n = 30;
    p.fps_d = 0;
    BOOST_CHECK_EQUAL(p.fps(), 0);
}
