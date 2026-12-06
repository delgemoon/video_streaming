#include "storage/database.hpp"
#include "test_support.hpp"

#include <sqlite3.h>
#include <unistd.h>

#include <cstdio>
#include <filesystem>

using namespace vsp;

#define CHECK(c) BOOST_CHECK(c)

BOOST_AUTO_TEST_CASE(output_settings_survive_reopen_and_migration) {
    test::TempDirectory temp;
    const auto path = temp.path / "live.sqlite3";
    {
        Database db(path);
        LiveStream s;
        s.id = "one";
        s.name = "camera";
        s.stream_key = "key-one";
        s.output_height = 240;
        s.output_fps = 15;
        s.output_variants = {{360, 10}, {360, 15}, {720, 15}, {720, 30}};
        db.insert_live(s);
        auto saved = db.get_live(s.id);
        CHECK(saved && saved->output_height == 240 && saved->output_fps == 15);
        BOOST_REQUIRE(saved);
        BOOST_CHECK_EQUAL(saved->output_variants.size(), 4);
        BOOST_CHECK_EQUAL(saved->output_variants[1].fps, 15);
        s.output_height = 720;
        s.output_fps = 25;
        db.update_live(s);
        auto list = db.list_live();
        CHECK(list.size() == 1 && list[0].output_height == 720 && list[0].output_fps == 25);
        CHECK(s.to_json()["output_height"] == 720 && s.to_json()["output_fps"] == 25);
        CHECK(s.to_json()["output_variants"][2]["height"] == 720);
    }
    {
        Database db(path);
        auto saved = db.get_live("one");
        CHECK(saved && saved->output_height == 720 && saved->output_fps == 25);
        BOOST_REQUIRE(saved);
        BOOST_REQUIRE_EQUAL(saved->output_variants.size(), 4);
        BOOST_CHECK_EQUAL(saved->output_variants[3].fps, 30);
    }
    sqlite3* raw = nullptr;
    CHECK(sqlite3_open(path.c_str(), &raw) == SQLITE_OK);
    CHECK(sqlite3_exec(raw, "ALTER TABLE live_streams DROP COLUMN output_height; ALTER TABLE live_streams DROP COLUMN output_fps; ALTER TABLE live_streams DROP COLUMN output_variants_json;", nullptr, nullptr, nullptr) == SQLITE_OK);
    sqlite3_close(raw);
    {
        Database db(path);
        auto migrated = db.get_live("one");
        CHECK(migrated && migrated->output_height == 0 && migrated->output_fps == 0);
        CHECK(migrated && migrated->output_variants.empty());
        if (migrated) {
            migrated->output_height = 480;
            migrated->output_fps = 30;
            db.update_live(*migrated);
        }
    }
    {
        Database db(path);
        auto saved = db.get_live("one");
        CHECK(saved && saved->output_height == 480 && saved->output_fps == 30);
    }
}
