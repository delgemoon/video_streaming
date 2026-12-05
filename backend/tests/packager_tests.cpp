// Tests the CMAF packager's live behaviour with synthetic fragmented MP4: segment/part layout,
// sliding window, and source re-attachment (EXT-X-DISCONTINUITY + new EXT-X-MAP) used by
// RTSP reconnects and RTMP publisher grace periods.
#include "media/cmaf_packager.hpp"
#include "test_support.hpp"

#include <cstdio>
#include <filesystem>
#include <fstream>
#include <gst/gst.h>
#include <string>
#include <vector>

using namespace vsp;
namespace fs = std::filesystem;

namespace {
#define CHECK(c) BOOST_CHECK(c)

void put32(std::vector<uint8_t>& v, uint32_t x) { v.push_back(x >> 24); v.push_back(x >> 16); v.push_back(x >> 8); v.push_back(x); }
void put16(std::vector<uint8_t>& v, uint16_t x) { v.push_back(x >> 8); v.push_back(x); }
void fourcc(std::vector<uint8_t>& v, const char* f) { v.insert(v.end(), f, f + 4); }
std::vector<uint8_t> box(const char* type, const std::vector<uint8_t>& payload) {
    std::vector<uint8_t> out;
    put32(out, static_cast<uint32_t>(8 + payload.size()));
    fourcc(out, type);
    out.insert(out.end(), payload.begin(), payload.end());
    return out;
}
std::vector<uint8_t> cat(std::initializer_list<std::vector<uint8_t>> parts) {
    std::vector<uint8_t> out;
    for (const auto& p : parts) out.insert(out.end(), p.begin(), p.end());
    return out;
}
std::vector<uint8_t> fullbox(uint8_t version, uint32_t flags) {
    std::vector<uint8_t> v;
    put32(v, (uint32_t{version} << 24) | (flags & 0xffffff));
    return v;
}

// 90 kHz video track, avc1 with a given profile byte so two "sources" have different codec strings
std::vector<uint8_t> make_init(uint8_t profile) {
    std::vector<uint8_t> mdhd = fullbox(0, 0);
    put32(mdhd, 0); put32(mdhd, 0); put32(mdhd, 90000); put32(mdhd, 0); put16(mdhd, 0x55c4); put16(mdhd, 0);
    std::vector<uint8_t> hdlr = fullbox(0, 0);
    put32(hdlr, 0); fourcc(hdlr, "vide"); put32(hdlr, 0); put32(hdlr, 0); put32(hdlr, 0); hdlr.push_back(0);
    std::vector<uint8_t> avcC = {1, profile, 0x00, 0x28, 0xff, 0xe1, 0, 0, 1, 0, 0};
    std::vector<uint8_t> avc1(78, 0);
    auto stsd = fullbox(0, 0);
    put32(stsd, 1);
    stsd = cat({stsd, box("avc1", cat({avc1, box("avcC", avcC)}))});
    auto mdia = box("mdia", cat({box("mdhd", mdhd), box("hdlr", hdlr), box("minf", box("stbl", box("stsd", stsd)))}));
    std::vector<uint8_t> trex = fullbox(0, 0);
    put32(trex, 1); put32(trex, 1); put32(trex, 3000); put32(trex, 0); put32(trex, 0x10000);
    auto moov = box("moov", cat({box("trak", mdia), box("mvex", box("trex", trex))}));
    std::vector<uint8_t> ftyp;
    fourcc(ftyp, "iso5"); put32(ftyp, 0); fourcc(ftyp, "iso5"); fourcc(ftyp, "cmfc");
    return cat({box("ftyp", ftyp), moov});
}

// one fragment of `frames` frames at 30 fps (3000 ticks each); first sample sync or not
std::vector<uint8_t> make_fragment(uint32_t frames, bool keyframe, uint32_t payload_bytes) {
    std::vector<uint8_t> tfhd = fullbox(0, 0x8 | 0x20);
    put32(tfhd, 1); put32(tfhd, 3000); put32(tfhd, 0x1010000);
    std::vector<uint8_t> trun = fullbox(0, 0x1 | 0x4 | 0x200);
    put32(trun, frames); put32(trun, 0); put32(trun, keyframe ? 0x2000000 : 0x1010000);
    for (uint32_t i = 0; i < frames; ++i) put32(trun, payload_bytes / frames);
    std::vector<uint8_t> mfhd = fullbox(0, 0);
    put32(mfhd, 1);
    auto moof = box("moof", cat({box("mfhd", mfhd), box("traf", cat({box("tfhd", tfhd), box("trun", trun)}))}));
    return cat({moof, box("mdat", std::vector<uint8_t>(payload_bytes, 0xAB))});
}

std::string slurp(const fs::path& p) {
    std::ifstream f(p);
    return {std::istreambuf_iterator<char>(f), {}};
}
int count(const std::string& h, const std::string& n) {
    int c = 0;
    for (size_t p = h.find(n); p != std::string::npos; p = h.find(n, p + n.size())) ++c;
    return c;
}
} // namespace

BOOST_AUTO_TEST_CASE(live_window_discontinuity_and_vod_packaging) {
    gst_init(nullptr, nullptr);
    test::TempDirectory temp;
    const auto& dir = temp.path;

    // ---- live, sliding window of 3 segments, 2 s segments, 500 ms parts
    PackagerConfig cfg;
    cfg.out_dir = dir;
    cfg.segment_ms = 2000;
    cfg.part_ms = 500;
    cfg.name = "t";
    cfg.live = true;
    cfg.window_segments = 3;
    int updates = 0;
    cfg.on_update = [&](const fs::path&, const PlaylistUpdate&) { ++updates; };
    CmafPackager pk(cfg);

    auto feed = [&](const std::vector<uint8_t>& b) { pk.feed(b.data(), b.size()); };
    // first source: 4 full segments + the keyframe that closes the 4th (segments close on the next
    // keyframe-led fragment, so eviction of segment 1 happens when segment 4 closes)
    feed(make_init(0x64));
    for (int i = 0; i < 17; ++i) feed(make_fragment(15, i % 4 == 0, 6000));
    std::string pl = slurp(dir / "index.m3u8");
    CHECK(count(pl, "#EXTINF") == 3);                       // window keeps 3 closed segments
    CHECK(pl.find("#EXT-X-MEDIA-SEQUENCE:2") != std::string::npos);   // segment 1 evicted
    CHECK(count(pl, "#EXT-X-MAP:URI=\"init.mp4\"") == 1);
    CHECK(pl.find("EXT-X-DISCONTINUITY") == std::string::npos);
    CHECK(fs::exists(dir / "init.mp4"));
    CHECK(!fs::exists(dir / "seg_000001.m4s"));             // evicted from disk
    CHECK(pk.stats().segment_count == 5);                   // 4 closed (1 evicted) + 1 open

    // ---- source detaches, new source attaches with a different init
    pk.begin_new_source();
    feed(make_init(0x4D));   // Main profile now
    for (int i = 0; i < 8; ++i) feed(make_fragment(15, i % 4 == 0, 5000));
    pl = slurp(dir / "index.m3u8");
    CHECK(pk.discontinuity_count() == 1);
    CHECK(count(pl, "#EXT-X-DISCONTINUITY\n") == 1);
    CHECK(count(pl, "#EXT-X-MAP:URI=\"init.mp4\"") == 1);
    CHECK(count(pl, "#EXT-X-MAP:URI=\"init_1.mp4\"") == 1);
    CHECK(fs::exists(dir / "init_1.mp4"));
    CHECK(pl.find("#EXT-X-DISCONTINUITY-SEQUENCE") == std::string::npos);   // discontinuity still in window
    // segment numbering continued (no reset to 1)
    CHECK(pl.find("seg_000005.m4s") != std::string::npos || pl.find("seg_000006.m4s") != std::string::npos);
    CHECK(pl.find("seg_000001.m4s") == std::string::npos);
    // the DISCONTINUITY tag sits right before the first new-source segment, after the old MAP's segments
    auto disc = pl.find("#EXT-X-DISCONTINUITY\n");
    auto map1 = pl.find("#EXT-X-MAP:URI=\"init_1.mp4\"");
    CHECK(disc != std::string::npos && map1 != std::string::npos && disc < map1);
    CHECK(pk.stats().codec == "avc1.4D0028");

    // ---- keep going until the old-source segments slide out: DISCONTINUITY-SEQUENCE appears
    for (int i = 0; i < 12; ++i) feed(make_fragment(15, i % 4 == 0, 5000));
    pl = slurp(dir / "index.m3u8");
    CHECK(pl.find("#EXT-X-DISCONTINUITY-SEQUENCE:1") != std::string::npos);
    CHECK(pl.find("#EXT-X-DISCONTINUITY\n") == std::string::npos);
    CHECK(count(pl, "#EXT-X-MAP:URI=\"init_1.mp4\"") == 1);
    CHECK(count(pl, "\"init.mp4\"") == 0);   // only init_1.mp4 referenced now

    // ---- finish -> ENDLIST, VOD-ish, playlist still consistent
    pk.finish();
    pl = slurp(dir / "index.m3u8");
    CHECK(pl.find("#EXT-X-ENDLIST") != std::string::npos);
    CHECK(updates > 20);

    // ---- VOD mode is unaffected: no window, single MAP, EVENT->VOD
    {
        PackagerConfig v;
        v.out_dir = dir / "vod";
        v.segment_ms = 2000;
        v.part_ms = 1000;
        v.name = "vod";
        CmafPackager pv(v);
        auto f2 = [&](const std::vector<uint8_t>& b) { pv.feed(b.data(), b.size()); };
        f2(make_init(0x64));
        for (int i = 0; i < 6; ++i) f2(make_fragment(30, i % 2 == 0, 8000));
        pv.finish();
        std::string vp = slurp(dir / "vod" / "index.m3u8");
        CHECK(count(vp, "#EXTINF") == 3);
        CHECK(vp.find("#EXT-X-PLAYLIST-TYPE:VOD") != std::string::npos);
        CHECK(count(vp, "#EXT-X-MAP") == 1);
        CHECK(vp.find("DISCONTINUITY") == std::string::npos);
    }

}
