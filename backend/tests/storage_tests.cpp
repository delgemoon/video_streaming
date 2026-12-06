#include "storage/database.hpp"
#include "media/ladder.hpp"
#include "test_support.hpp"

using namespace vsp;

BOOST_AUTO_TEST_CASE(video_crud_filtering_and_persistence) {
    test::TempDirectory temp;
    const auto path = temp.path / "db.sqlite3";
    {
        Database db(path);
        BOOST_CHECK(!db.get_video("missing"));
        Video v;
        v.id = "one";
        v.title = "Original";
        v.created_at = 100;
        v.options.trim_start_ms = 250;
        db.insert_video(v);
        BOOST_CHECK_THROW(db.insert_video(v), std::runtime_error);
        v.title = "Updated";
        v.status = VideoStatus::Ready;
        v.width = 1920;
        v.height = 1080;
        v.fps = 29.97;
        v.duration_ms = 5000;
        v.has_thumbnail = true;
        ProbeResult probe;
        probe.width = 1920;
        probe.height = 1080;
        v.renditions = build_renditions(probe, {}, 128);
        v.renditions[0].fps = 15;
        db.update_video(v);
        auto saved = db.get_video("one");
        BOOST_REQUIRE(saved);
        BOOST_CHECK_EQUAL(saved->title, v.title);
        BOOST_CHECK_EQUAL(saved->width, 1920);
        BOOST_CHECK_EQUAL(saved->height, 1080);
        BOOST_CHECK_EQUAL(saved->fps, 29.97);
        BOOST_CHECK(saved->has_thumbnail);
        BOOST_CHECK(saved->options.to_json() == v.options.to_json());
        BOOST_CHECK_EQUAL(saved->renditions.size(), v.renditions.size());
        BOOST_CHECK_EQUAL(saved->renditions[0].fps, 15);
        v.id = "two";
        v.created_at = 200;
        v.status = VideoStatus::Failed;
        db.insert_video(v);
        BOOST_CHECK_EQUAL(db.list_videos().front().id, "two");
        BOOST_CHECK_EQUAL(db.list_videos(std::nullopt, 1).size(), 1);
        BOOST_CHECK_EQUAL(db.list_videos(VideoStatus::Ready).size(), 1);
        BOOST_CHECK(db.list_videos(VideoStatus::Uploading).empty());
    }
    {
        Database db(path);
        BOOST_CHECK_EQUAL(db.list_videos().size(), 2);
        BOOST_CHECK(db.delete_video("one"));
        BOOST_CHECK(!db.delete_video("one"));
        BOOST_CHECK(!db.get_video("one"));
    }
}

BOOST_AUTO_TEST_CASE(job_crud_and_unfinished_selection) {
    test::TempDirectory temp;
    Database db(temp.path / "db.sqlite3");
    BOOST_CHECK(!db.get_job("missing"));
    Job j;
    j.id = "one";
    j.video_id = "video";
    j.created_at = 100;
    db.insert_job(j);
    BOOST_CHECK_EQUAL(db.unfinished_jobs().size(), 1);
    j.status = JobStatus::Running;
    j.progress = 0.5;
    j.stage = "encoding";
    j.encoder = "x264enc";
    j.fps = 60;
    db.update_job(j);
    auto saved = db.get_job(j.id);
    BOOST_REQUIRE(saved);
    BOOST_CHECK_EQUAL(saved->progress, 0.5);
    BOOST_CHECK_EQUAL(saved->stage, "encoding");
    BOOST_CHECK_EQUAL(saved->fps, 60);
    BOOST_CHECK_EQUAL(db.unfinished_jobs().size(), 1);
    for (auto status : {JobStatus::Done, JobStatus::Failed, JobStatus::Cancelled}) {
        j.status = status;
        db.update_job(j);
        BOOST_CHECK(db.unfinished_jobs().empty());
    }
    j.id = "two";
    j.created_at = 200;
    db.insert_job(j);
    BOOST_CHECK_EQUAL(db.list_jobs(1).front().id, "two");
}

BOOST_AUTO_TEST_CASE(live_source_crud_and_json) {
    test::TempDirectory temp;
    Database db(temp.path / "db.sqlite3");
    LiveStream s;
    s.id = "camera";
    s.name = "Lobby";
    s.stream_key = "key";
    s.source_type = "rtsp";
    s.source_url = "rtsp://user:password@camera/cam";
    s.rtsp_transport = "auto";
    s.rtsp_latency_ms = 300;
    s.enabled = true;
    s.reconnects = 5;
    s.sessions = 2;
    db.insert_live(s);
    auto saved = db.get_live_by_key(s.stream_key);
    BOOST_REQUIRE(saved);
    BOOST_CHECK_EQUAL(saved->source_url, s.source_url);
    BOOST_CHECK_EQUAL(saved->rtsp_transport, "auto");
    BOOST_CHECK_EQUAL(saved->rtsp_latency_ms, 300);
    BOOST_CHECK(saved->enabled);
    BOOST_CHECK_EQUAL(saved->reconnects, 5);
    BOOST_CHECK_EQUAL(saved->sessions, 2);
    BOOST_CHECK_EQUAL(saved->masked_source_url(), "rtsp://***@camera/cam");
    s.source_url = "rtsp://camera/cam";
    BOOST_CHECK_EQUAL(s.masked_source_url(), s.source_url);
    s.status = LiveStatus::Reconnecting;
    s.current_video_id = "recording";
    db.update_live(s);
    saved = db.get_live(s.id);
    BOOST_REQUIRE(saved);
    BOOST_CHECK(saved->status == LiveStatus::Reconnecting);
    BOOST_CHECK_EQUAL(saved->to_json()["playback_url"], "/media/recording/master.m3u8");
    BOOST_CHECK(db.delete_live(s.id));
    BOOST_CHECK(!db.delete_live(s.id));
    BOOST_CHECK(!db.get_live(s.id));
    BOOST_CHECK(!db.get_live_by_key(s.stream_key));
}

BOOST_AUTO_TEST_CASE(model_serialisation_and_status_roundtrips) {
    TranscodeOptions opts;
    opts.trim_start_ms = 100;
    opts.trim_end_ms = 1500;
    opts.renditions = {"720p", "360p"};
    opts.audio_bitrate_kbps = 192;
    opts.keep_source = false;
    BOOST_CHECK(TranscodeOptions::from_json(opts.to_json()).to_json() == opts.to_json());
    Rendition r;
    r.name = "720p";
    r.kind = "video";
    r.width = 1280;
    r.height = 720;
    r.fps = 15;
    r.codecs = "avc1.640028";
    r.path = "v_720p";
    r.measured_bandwidth = 2500000;
    BOOST_CHECK(Rendition::from_json(r.to_json()).to_json() == r.to_json());
    auto legacy = r.to_json();
    legacy.erase("fps");
    BOOST_CHECK_EQUAL(Rendition::from_json(legacy).fps, 0);
    for (auto s : {VideoStatus::Created, VideoStatus::Uploading, VideoStatus::Uploaded, VideoStatus::Queued,
                   VideoStatus::Processing, VideoStatus::Ready, VideoStatus::Failed})
        BOOST_CHECK(video_status_from_string(to_string(s)) == s);
    for (auto s : {JobStatus::Queued, JobStatus::Running, JobStatus::Done, JobStatus::Failed, JobStatus::Cancelled})
        BOOST_CHECK(job_status_from_string(to_string(s)) == s);
    for (auto s : {LiveStatus::Idle, LiveStatus::Connecting, LiveStatus::Live, LiveStatus::Reconnecting, LiveStatus::Error})
        BOOST_CHECK(live_status_from_string(to_string(s)) == s);
}
