#include "http/api.hpp"
#include "http/playlist_registry.hpp"
#include "test_support.hpp"

#include <boost/asio/io_context.hpp>

using namespace vsp;
using json = nlohmann::json;

namespace {
struct ApiFixture {
    test::TempDirectory temp;
    Config cfg;
    boost::asio::io_context ioc;
    Database db{temp.path / "db.sqlite3"};
    EventBroker broker{ioc.get_executor()};
    EncoderDetection enc;
    PlaylistRegistry playlists;
    JobQueue jobs{cfg, db, broker, enc};
    LiveManager live{cfg, db, broker, enc, playlists, ioc};
    App app{cfg, db, broker, jobs, enc, &live};
    Router router;

    ApiFixture() {
        cfg.data_dir = temp.path;
        register_routes(router, app);
    }

    JsonResponse request(http::verb method, const std::string& path, const json& body = json::object()) {
        auto match = router.match(method, path);
        BOOST_REQUIRE(match.route);
        http::request_header<> header;
        header.set(http::field::host, "localhost:8080");
        RequestContext ctx{header, path, match.params, {}, body.dump(), "127.0.0.1"};
        return match.route->json(ctx);
    }

    std::string camera() {
        auto response = request(http::verb::post, "/api/live",
            {{"name", "Camera"}, {"source_type", "rtsp"}, {"source_url", "rtsp://camera/cam"}, {"enabled", false}});
        BOOST_REQUIRE(response.status == http::status::created);
        return response.body.at("id");
    }
};
}

BOOST_FIXTURE_TEST_CASE(live_create_validates_source_and_output, ApiFixture) {
    const json invalid[] = {
        {{"source_type", "srt"}}, {{"source_type", "rtsp"}, {"source_url", "http://camera"}},
        {{"rtsp_transport", "bad"}}, {{"rtsp_transport", 4}}, {{"source_url", nullptr}},
        {{"output_height", -2}}, {{"output_height", 143}}, {{"output_height", 241}}, {{"output_height", 2162}},
        {{"output_height", "720"}}, {{"output_height", 720.5}}, {{"output_height", nullptr}},
        {{"output_fps", -1}}, {{"output_fps", 61}}, {{"output_fps", 29.97}}, {{"output_fps", "30"}},
        {{"output_fps", UINT64_MAX}}, {{"rtsp_latency_ms", -1}}, {{"rtsp_latency_ms", 10001}},
        {{"rtsp_latency_ms", 0.5}}, {{"rtsp_latency_ms", nullptr}}
    };
    for (const auto& body : invalid) {
        BOOST_TEST_CONTEXT(body.dump()) {
            auto response = request(http::verb::post, "/api/live", body);
            BOOST_CHECK(response.status == http::status::bad_request);
            BOOST_CHECK(response.body.contains("error"));
        }
    }
    BOOST_CHECK(db.list_live().empty());
}

BOOST_FIXTURE_TEST_CASE(live_fixed_variants_validate_persist_and_clear, ApiFixture) {
    const auto id = camera();
    const json variants = {{{"height", 360}, {"fps", 10}}, {{"height", 360}, {"fps", 15}},
                           {{"height", 720}, {"fps", 15}}, {{"height", 720}, {"fps", 30}}};
    auto created = request(http::verb::post, "/api/live", {{"output_variants", variants}, {"enabled", false}});
    BOOST_REQUIRE(created.status == http::status::created);
    BOOST_CHECK(created.body["output_variants"] == variants);
    auto patched = request(http::verb::patch, "/api/live/" + id, {{"output_variants", variants}});
    BOOST_REQUIRE(patched.status == http::status::ok);
    BOOST_CHECK(patched.body["output_variants"] == variants);
    const json invalid[] = {
        nullptr, "360p", json::object(), {json::object()},
        {{{"height", 143}, {"fps", 10}}}, {{{"height", 361}, {"fps", 10}}},
        {{{"height", 2162}, {"fps", 10}}}, {{{"height", 360}, {"fps", 0}}},
        {{{"height", 360}, {"fps", 61}}}, {{{"height", 360}, {"fps", 15.5}}},
        {{{"height", -360}, {"fps", 10}}}, {{{"height", 360}, {"fps", UINT64_MAX}}},
        {{{"height", "360"}, {"fps", 10}}}, {variants[0], variants[0]}
    };
    for (const auto& value : invalid) {
        BOOST_TEST_CONTEXT(value.dump()) {
            for (auto method : {http::verb::post, http::verb::patch}) {
                auto result = request(method, method == http::verb::post ? "/api/live" : "/api/live/" + id,
                                      {{"output_variants", value}});
                BOOST_CHECK(result.status == http::status::bad_request);
            }
            BOOST_CHECK(db.get_live(id)->to_json()["output_variants"] == variants);
        }
    }
    auto cleared = request(http::verb::patch, "/api/live/" + id, {{"output_variants", json::array()}});
    BOOST_REQUIRE(cleared.status == http::status::ok);
    BOOST_CHECK(db.get_live(id)->output_variants.empty());
}

BOOST_FIXTURE_TEST_CASE(live_create_accepts_transport_sets_and_boundaries, ApiFixture) {
    for (const auto* transport : {"auto", "tcp", "udp", "udp-mcast", "tcp+udp", "udp+tcp", "udp+udp-mcast", "tcp+udp-mcast"}) {
        auto response = request(http::verb::post, "/api/live",
            {{"rtsp_transport", transport}, {"output_height", 2160}, {"output_fps", 60}, {"rtsp_latency_ms", 10000}});
        BOOST_REQUIRE(response.status == http::status::created);
        BOOST_CHECK_EQUAL(response.body["rtsp_transport"], transport);
        BOOST_CHECK_EQUAL(response.body["output_height"], 2160);
        BOOST_CHECK_EQUAL(response.body["output_fps"], 60);
    }
    auto defaults = request(http::verb::post, "/api/live");
    BOOST_CHECK_EQUAL(defaults.body["output_height"], 0);
    BOOST_CHECK_EQUAL(defaults.body["output_fps"], 0);
}

BOOST_FIXTURE_TEST_CASE(live_patch_validates_before_persisting, ApiFixture) {
    const auto id = camera();
    const auto path = "/api/live/" + id;
    for (const json& body : {json{{"source_url", "http://camera"}}, json{{"rtsp_transport", "bad"}},
                             json{{"output_fps", 100}}, json{{"output_height", 721}}, json{{"rtsp_latency_ms", -50}}}) {
        BOOST_CHECK(request(http::verb::patch, path, body).status == http::status::bad_request);
    }
    auto original = db.get_live(id);
    BOOST_REQUIRE(original);
    BOOST_CHECK_EQUAL(original->source_url, "rtsp://camera/cam");
    BOOST_CHECK_EQUAL(original->output_fps, 0);
    auto saved = request(http::verb::patch, path,
        {{"name", "Updated"}, {"output_height", 144}, {"output_fps", 1}, {"rtsp_transport", "auto"}, {"rtsp_latency_ms", 0}});
    BOOST_CHECK(saved.status == http::status::ok);
    BOOST_CHECK_EQUAL(saved.body["output_height"], 144);
    BOOST_CHECK_EQUAL(saved.body["rtsp_latency_ms"], 0);
    BOOST_CHECK_EQUAL(db.get_live(id)->name, "Updated");
    for (const auto& name : {json("   "), json(nullptr), json(42)})
        BOOST_CHECK(request(http::verb::patch, path, {{"name", name}}).status == http::status::bad_request);
    BOOST_CHECK_EQUAL(db.get_live(id)->name, "Updated");
    auto renamed = request(http::verb::patch, path, {{"name", "  Entrance  "}});
    BOOST_REQUIRE(renamed.status == http::status::ok);
    BOOST_CHECK_EQUAL(db.get_live(id)->name, "Entrance");
    auto url = request(http::verb::patch, path, {{"source_url", "rtsp://new-camera/stream"}});
    BOOST_REQUIRE(url.status == http::status::ok);
    BOOST_CHECK_EQUAL(db.get_live(id)->source_url, "rtsp://new-camera/stream");
}

BOOST_FIXTURE_TEST_CASE(live_listing_key_rotation_and_delete, ApiFixture) {
    auto created = request(http::verb::post, "/api/live", {{"name", "Studio"}});
    const std::string id = created.body.at("id");
    const auto path = "/api/live/" + id;
    BOOST_CHECK_EQUAL(request(http::verb::get, "/api/live").body["streams"].size(), 1);
    BOOST_CHECK_EQUAL(request(http::verb::get, path).body["name"], "Studio");
    auto rotated = request(http::verb::post, path + "/key");
    BOOST_CHECK(rotated.status == http::status::ok);
    BOOST_CHECK(rotated.body["stream_key"] != created.body["stream_key"]);
    BOOST_CHECK(request(http::verb::delete_, path).status == http::status::ok);
    BOOST_CHECK(request(http::verb::get, path).status == http::status::not_found);
    BOOST_CHECK(request(http::verb::patch, path).status == http::status::not_found);
}

BOOST_FIXTURE_TEST_CASE(disabled_live_ingest_returns_explicit_error, ApiFixture) {
    app.live = nullptr;
    BOOST_CHECK(request(http::verb::post, "/api/live").status == http::status::service_unavailable);
    BOOST_CHECK(request(http::verb::post, "/api/live/missing/start").status == http::status::service_unavailable);
    BOOST_CHECK_EQUAL(request(http::verb::get, "/api/live").body["enabled"], false);
}
