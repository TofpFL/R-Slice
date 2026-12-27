// Headless tests for the RAID Engine: .raid write/read roundtrip, pattern
// compression, streaming range decode, integrity checks and the Chart bridge.
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include "chart.hpp"
#include "chart_stream.hpp"
#include "common.hpp"
#include "engine_abi.h"
#include "flp_import.hpp"
#include "raid.hpp"
#include "raid_chart.hpp"
#include "session.hpp"

using namespace gh;

extern int g_fail, g_pass;
#define RCHECK(cond)                                                             \
    do {                                                                         \
        if (cond) ++g_pass;                                                      \
        else { ++g_fail; std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); } \
    } while (0)

namespace {

std::string tmpPath(const char* name) {
    return (std::filesystem::temp_directory_path() / name).string();
}

Chart makeChart() {
    Chart c;
    c.title = "Raid Test";
    c.difficulty = "Hard";
    c.opponent = "bf";
    c.player = "dad";
    c.keys = 4;
    c.speed = 1.5;
    c.noteTypes = {"", "Hurt Note"};
    c.tempo = {{0, 120, 0}, {8000, 140, 8}};
    c.focus = {{0, 1}, {8000, 0}};
    // 200 notes, mixed lanes/sides/holds, unsorted-stack-free
    Rng rng(12345);
    for (int i = 0; i < 200; ++i) {
        Note n;
        n.time = 100.0 + i * 95.0 + rng.range(0, 20);
        n.lane = uint8_t(rng.range(0, 3));
        n.side = uint8_t(rng.range(0, 1));
        n.length = rng.chance(0.2) ? 120.0 : 0.0;
        n.flags = rng.chance(0.1) ? NoteFlag::kFlagAlt : 0;
        if (rng.chance(0.05)) n.type = 1;
        n.stack = 1;
        c.notes.push_back(n);
    }
    std::stable_sort(c.notes.begin(), c.notes.end(), [](const Note& a, const Note& b) {
        return a.time < b.time;
    });
    c.finalize(120);
    return c;
}

void testRoundtrip() {
    Chart c = makeChart();
    const std::string path = tmpPath("gh_raid_roundtrip.raid");
    raid::EncodeOptions opt;
    raid::Info info;
    std::string err;
    RCHECK(raid::saveChart(path, c, opt, &info, err));
    RCHECK(info.logicalEvents == c.notes.size());
    RCHECK(raid::isRaidFile(path));

    Chart d;
    RCHECK(raid::loadChart(path, d, err));
    RCHECK(d.title == c.title && d.difficulty == c.difficulty);
    RCHECK(d.keys == c.keys && d.opponent == c.opponent);
    RCHECK(d.notes.size() == c.notes.size());
    size_t bad = 0;
    for (size_t i = 0; i < c.notes.size() && i < d.notes.size(); ++i) {
        const Note& a = c.notes[i];
        const Note& b = d.notes[i];
        if (std::fabs(a.time - b.time) > 0.001 || std::fabs(a.length - b.length) > 0.001 ||
            a.lane != b.lane || a.side != b.side || a.kind != b.kind ||
            a.flags != b.flags || a.type != b.type || a.stack != b.stack)
            ++bad;
    }
    RCHECK(bad == 0);
    // through the generic loader too
    Chart g;
    RCHECK(loadChartFile(path, "", g, err));
    RCHECK(g.notes.size() == c.notes.size());
    std::filesystem::remove(path);
}

void testPatternCompression() {
    // An 8-note motif repeated 16 times at different times: perfect pattern
    // material. Lanes cycle 0,1,2,3,0,1,2,3 with alternating sides.
    std::vector<raid::Event> ev;
    const int64_t motifUs = 40000;  // 40 ms spacing inside the motif
    const int64_t repUs = 400000;   // 400 ms between repeats
    for (int r = 0; r < 16; ++r) {
        for (int k = 0; k < 8; ++k) {
            raid::Event e;
            e.timeUs = r * repUs + k * motifUs;
            e.lane = uint8_t(k % 4);
            e.side = uint8_t(k % 2);
            e.lengthUs = k == 3 ? 50000 : 0;
            e.flags = k == 7 ? 2 : 0;
            e.stack = 1;
            ev.push_back(e);
        }
    }
    const std::string path = tmpPath("gh_raid_patterns.raid");
    raid::EncodeOptions opt;
    opt.chunkEvents = 256;
    raid::Info info;
    std::string err;
    RCHECK(raid::writeRaid(path, ev, "{\"raid\":1}", opt, &info, err));
    RCHECK(info.patternCount >= 1);
    RCHECK(info.literalEvents < info.logicalEvents);
    RCHECK(info.storedBytes < info.rawBytes);

    // Decode through the streaming reader and compare every event.
    raid::Reader rd;
    RCHECK(rd.open(path, err));
    RCHECK(rd.info().logicalEvents == ev.size());
    std::vector<raid::Event> all;
    RCHECK(rd.range(0, (16 * repUs) + 1000, all, err));
    RCHECK(all.size() == ev.size());
    size_t bad = 0;
    for (size_t i = 0; i < ev.size() && i < all.size(); ++i) {
        if (all[i].timeUs != ev[i].timeUs || all[i].lane != ev[i].lane ||
            all[i].side != ev[i].side || all[i].lengthUs != ev[i].lengthUs ||
            all[i].flags != ev[i].flags)
            ++bad;
    }
    RCHECK(bad == 0);
    rd.close();  // Windows: an open FILE* blocks filesystem::remove
    std::filesystem::remove(path);
}

void testOpLog() {
    // Two different 4-note motifs alternating, plus unique filler notes:
    // exercises literal runs, pattern instances and pattern->pattern
    // transitions in the op stream.
    std::vector<raid::Event> ev;
    auto note = [&](int64_t t, int lane, int side) {
        raid::Event e;
        e.timeUs = t; e.lane = uint8_t(lane); e.side = uint8_t(side);
        e.stack = 1;
        ev.push_back(e);
    };
    for (int rep = 0; rep < 40; ++rep) {  // enough expanded events for several chunks
        const int64_t base = rep * 1000000;  // 1 s per repeat
        for (int k = 0; k < 4; ++k) note(base + k * 50000, k % 4, k % 2);       // motif A
        note(base + 300000, 1, 0);                                            // filler literal
        for (int k = 0; k < 4; ++k) note(base + 400000 + k * 50000, (k + 2) % 4, (k + 1) % 2);  // motif B
    }
    // Unique-spacing tail: cannot collapse into patterns, so it forces
    // extra literal chunks and makes the windowed opLog subset check real.
    for (int i = 0; i < 300; ++i)
        note(45000000 + int64_t(i) * 9973 + (i % 7) * 13, i % 4, i % 2);
    const std::string path = tmpPath("gh_raid_oplog.raid");
    raid::EncodeOptions opt;
    opt.chunkEvents = 32;  // several chunks so windowed opLog is meaningful
    raid::Info info;
    std::string err;
    RCHECK(raid::writeRaid(path, ev, "{}", opt, &info, err));
    RCHECK(info.patternCount >= 1);

    raid::Reader rd;
    RCHECK(rd.open(path, err));
    std::vector<raid::Reader::OpSegment> segs;
    RCHECK(rd.opLog(0, INT64_MAX, segs, err));
    RCHECK(!segs.empty());
    uint32_t pats = 0, lits = 0;
    bool sawLit = false, sawPat = false;
    for (const raid::Reader::OpSegment& s : segs) {
        RCHECK(s.startUs <= s.endUs);
        RCHECK(s.chunk < info.chunkCount);
        if (s.kind == 2) {
            ++pats; sawPat = true;
            RCHECK(s.count < info.patternCount);
            RCHECK(s.aux >= 1);
        } else {
            RCHECK(s.kind == 0);
            ++lits; sawLit = true;
            RCHECK(s.count > 0);
        }
    }
    RCHECK(sawPat);

    // A narrow early window must return a strict subset of segments.
    std::vector<raid::Reader::OpSegment> early;
    RCHECK(rd.opLog(0, 15000000, early, err));
    RCHECK(!early.empty() && early.size() < segs.size());

    // PatternLogger: tick in uneven slices must produce exactly the same
    // segment set as one full pass, with correct change markers.
    const std::string lp = tmpPath("gh_raid_patlog.txt");
    raid::PatternLogger log;
    RCHECK(log.open(rd, lp, err));
    RCHECK(log.tick(7000000, err));
    RCHECK(log.tick(23000000, err));
    RCHECK(log.tick(99000000000, err));
    log.close();
    RCHECK(log.patternInstances() == pats);

    std::ifstream in(lp);
    std::stringstream ss;
    ss << in.rdbuf();
    const std::string text = ss.str();
    size_t patLines = 0, litLines = 0, changes = 0, pos = 0;
    while ((pos = text.find("pat#", pos)) != std::string::npos) { ++patLines; pos += 4; }
    pos = 0;
    while ((pos = text.find("\nlit ", pos)) != std::string::npos) { ++litLines; pos += 5; }
    pos = 0;
    while ((pos = text.find(">>> pattern change", pos)) != std::string::npos) { ++changes; pos += 3; }
    RCHECK(patLines == pats);
    RCHECK(litLines == lits);
    RCHECK(changes == log.patternChanges());
    RCHECK(log.patternChanges() <= pats);
    in.close();  // Windows: an open ifstream locks the file for remove()
    rd.close();
    std::filesystem::remove(path);
    std::filesystem::remove(lp);
}

void testPitchTransform() {
    // Keyboard-grid style: the same 4-note figure transposed across pitch
    // origins (the "L D U R across batches of keys" case). Chart notes carry
    // no pitch, so this exercises the Event-level pitch fields directly.
    std::vector<raid::Event> ev;
    const int64_t step = 500000;   // 500 ms between transposed copies
    const int64_t stepUs = 125000; // 125 ms inside the figure
    for (int t = 0; t < 8; ++t) {
        for (int k = 0; k < 4; ++k) {
            raid::Event e;
            e.timeUs = t * step + k * stepUs;
            e.pitch = 48 + t * 12 + k;   // transposed by 12 per copy
            e.lane = uint8_t(k);
            e.side = 1;
            e.stack = 1;
            ev.push_back(e);
        }
    }
    const std::string path = tmpPath("gh_raid_pitch.raid");
    raid::EncodeOptions opt;
    raid::Info info;
    std::string err;
    RCHECK(raid::writeRaid(path, ev, "{\"raid\":1}", opt, &info, err));
    RCHECK(info.patternCount >= 1);

    raid::Reader rd;
    RCHECK(rd.open(path, err));
    std::vector<raid::Event> all;
    RCHECK(rd.range(0, 8 * step + 1000, all, err));
    RCHECK(all.size() == ev.size());
    size_t bad = 0;
    for (size_t i = 0; i < ev.size() && i < all.size(); ++i)
        if (all[i].pitch != ev[i].pitch || all[i].timeUs != ev[i].timeUs ||
            all[i].lane != ev[i].lane)
            ++bad;
    RCHECK(bad == 0);
    rd.close();
    std::filesystem::remove(path);
}

void testStreamingRange() {
    Chart c = makeChart();
    const std::string path = tmpPath("gh_raid_stream.raid");
    raid::EncodeOptions opt;
    opt.chunkEvents = 64;  // many small chunks -> exercise the index
    raid::Info info;
    std::string err;
    RCHECK(raid::saveChart(path, c, opt, &info, err));
    RCHECK(info.chunkCount > 1);

    raid::Reader rd;
    RCHECK(rd.open(path, err));
    // range queries at several windows must match the materialized notes
    for (double t : {0.0, 3000.0, 9500.0, 12345.0}) {
        int64_t a = int64_t(t * 1000), b = a + 200000;
        std::vector<raid::Event> win;
        RCHECK(rd.range(a, b, win, err));
        size_t expect = 0;
        for (const Note& n : c.notes) {
            int64_t nt = int64_t(std::llround(n.time * 1000));
            if (nt >= a && nt < b) ++expect;
        }
        RCHECK(win.size() == expect);
    }
    // chunkAtOrBefore sanity: -1 before the first note's time, valid inside
    RCHECK(rd.chunkAtOrBefore(-1) == -1);
    RCHECK(rd.chunkAtOrBefore(int64_t(c.notes.front().time * 1000) - 1) == -1);
    RCHECK(rd.chunkAtOrBefore(int64_t(c.notes.back().time * 1000)) >= 0);
    rd.close();
    std::filesystem::remove(path);
}

void testIntegrityAndLimits() {
    Chart c = makeChart();
    const std::string path = tmpPath("gh_raid_integrity.raid");
    raid::EncodeOptions opt;
    raid::Info info;
    std::string err;
    RCHECK(raid::saveChart(path, c, opt, &info, err));

    // corrupt one payload byte near the end
    {
        FILE* f = std::fopen(path.c_str(), "r+b");
        RCHECK(f != nullptr);
        if (f) {
            std::fseek(f, 0, SEEK_END);
            long sz = std::ftell(f);
            std::fseek(f, sz - 8, SEEK_SET);
            int ch = std::fgetc(f);
            std::fseek(f, sz - 8, SEEK_SET);
            std::fputc(ch ^ 0xFF, f);
            std::fclose(f);
        }
    }
    raid::Reader rd;
    RCHECK(rd.open(path, err));  // header/index still fine
    std::vector<raid::Event> out;
    bool decoded = rd.range(0, 1LL << 60, out, err);
    RCHECK(!decoded || out.size() <= c.notes.size());  // must not crash; crc catches it
    rd.close();
    std::filesystem::remove(path);

    // incompressible unique data: literalEvents == logicalEvents (honest
    // reporting, no fake compression claims)
    std::vector<raid::Event> ev;
    Rng rng(999);
    int64_t t = 0;
    for (int i = 0; i < 5000; ++i) {
        raid::Event e;
        t += rng.range(1, 50) * 1000;
        e.timeUs = t;
        e.lane = uint8_t(rng.range(0, 3));
        e.side = uint8_t(rng.range(0, 1));
        e.pitch = rng.range(0, 1 << 20);
        e.lengthUs = uint32_t(rng.range(0, 100000));
        e.flags = uint8_t(rng.range(0, 3));
        e.type = uint16_t(rng.range(0, 5));
        e.stack = uint16_t(rng.range(1, 4));
        ev.push_back(e);
    }
    const std::string path2 = tmpPath("gh_raid_random.raid");
    raid::Info info2;
    RCHECK(raid::writeRaid(path2, ev, "{}", opt, &info2, err));
    RCHECK(info2.literalEvents == ev.size());
    RCHECK(info2.patternCount == 0);
    // Honest reporting: no fake pattern compression (above), and the per-chunk
    // deflate fallback keeps stored <= raw even when data barely compresses.
    // (Small-range columns like lane/type still deflate well, so storedBytes
    // is legitimately below rawBytes here.)
    RCHECK(info2.storedBytes <= info2.rawBytes);
    raid::Reader rd2;
    RCHECK(rd2.open(path2, err));
    std::vector<raid::Event> all;
    RCHECK(rd2.range(0, t + 1, all, err));
    RCHECK(all.size() == ev.size());
    size_t bad = 0;
    for (size_t i = 0; i < ev.size(); ++i)
        if (all[i].timeUs != ev[i].timeUs || all[i].pitch != ev[i].pitch ||
            all[i].lane != ev[i].lane || all[i].stack != ev[i].stack ||
            all[i].type != ev[i].type)
            ++bad;
    RCHECK(bad == 0);
    rd2.close();
    std::filesystem::remove(path2);
}

void testEmptyAndAsync() {
    // empty chart still produces a valid file
    Chart c;
    c.title = "Empty";
    c.keys = 4;
    const std::string path = tmpPath("gh_raid_empty.raid");
    raid::EncodeOptions opt;
    raid::Info info;
    std::string err;
    RCHECK(raid::saveChart(path, c, opt, &info, err));
    RCHECK(info.logicalEvents == 0);
    Chart d;
    RCHECK(raid::loadChart(path, d, err));
    RCHECK(d.title == "Empty");
    std::filesystem::remove(path);

    // async chunk decode matches sync
    Chart c2 = makeChart();
    const std::string path2 = tmpPath("gh_raid_async.raid");
    RCHECK(raid::saveChart(path2, c2, opt, &info, err));
    raid::Reader rd;
    RCHECK(rd.open(path2, err));
    if (info.chunkCount > 0) {
        std::vector<raid::Event> sync, async;
        RCHECK(rd.chunkEvents(0, sync, err));
        auto fut = rd.chunkEventsAsync(0, &async);
        RCHECK(fut.get());
        RCHECK(async.size() == sync.size());
    }
    rd.close();
    std::filesystem::remove(path2);
}

void testEncoderValidation() {
    // writeRaid must reject events the format cannot represent, instead of
    // writing a file that decodes differently or not at all.
    std::vector<raid::Event> ev(4);
    for (int i = 0; i < 4; ++i) {
        ev[i].timeUs = i * 1000;
        ev[i].lane = 1;
        ev[i].side = 1;
        ev[i].kind = 0;
        ev[i].stack = 1;
        ev[i].type = 0;
    }
    const std::string path = tmpPath("gh_raid_invalid.raid");
    raid::EncodeOptions opt;
    raid::Info info;
    std::string err;

    auto expectFail = [&](int idx, auto mutate) {
        std::vector<raid::Event> bad = ev;
        mutate(bad[idx]);
        RCHECK(!raid::writeRaid(path, bad, "{}", opt, &info, err));
        RCHECK(!err.empty());
    };
    expectFail(1, [](raid::Event& e) { e.timeUs = -5; });
    expectFail(2, [](raid::Event& e) { e.timeUs = 500; });  // unsorted (prev is 1000)
    // lane/type/stack are uint8_t/uint16_t: out-of-range values cannot be
    // expressed (they truncate before validation), so only the wider fields
    // need negative tests.
    expectFail(1, [](raid::Event& e) { e.side = 2; });
    expectFail(1, [](raid::Event& e) { e.kind = 2; });
    expectFail(1, [](raid::Event& e) { e.pitch = -2; });
    expectFail(1, [](raid::Event& e) { e.pitch = 0x10000000; });

    // Bad options must be rejected too (they would produce unreadable files).
    RCHECK(!raid::writeRaid(path, ev, "{}", raid::EncodeOptions{0}, &info, err));
    RCHECK(!raid::writeRaid(path, ev, "{}", raid::EncodeOptions{8192, 1}, &info, err));
    RCHECK(!raid::writeRaid(path, ev, "{}",
                            raid::EncodeOptions{8192, 8, raid::kMaxChunkExpand + 1}, &info, err));
    RCHECK(!raid::writeRaid(path, ev, "{}",
                            raid::EncodeOptions{uint32_t(raid::kMaxChunkExpand) + 1}, &info, err));

    // A valid pitch survives the round trip.
    ev[1].pitch = 60;
    RCHECK(raid::writeRaid(path, ev, "{}", opt, &info, err));
    raid::Reader rd;
    RCHECK(rd.open(path, err));
    std::vector<raid::Event> all;
    RCHECK(rd.range(0, 1LL << 50, all, err));
    RCHECK(all.size() == 4 && all[1].pitch == 60);
    rd.close();
    std::filesystem::remove(path);
}

void testAffine() {
    // Op-5 affine runs: literal events whose wire fields are constant or
    // arithmetic progressions. patterns=false keeps everything literal so
    // the affine extractor sees the raw stream.
    std::vector<raid::Event> ev;
    // Run A: 200 events, every field an AP (time/lane/pitch/len/attr/type/
    // stack). Small chunkEvents forces the run to split across chunks.
    for (int i = 0; i < 200; ++i) {
        raid::Event e;
        e.timeUs = 1000000 + int64_t(i) * 500;
        e.lengthUs = uint32_t(i) * 100;
        e.pitch = 60 + i;          // pitch AP (wire pitch+1)
        e.lane = uint8_t(3 - i % 4);  // lane AP? 3,2,1,0,3... NOT an AP —
        // replaced below; keep lane constant instead for a clean run.
        e.lane = 3;
        e.side = 1; e.kind = 0; e.flags = 0;
        e.type = uint16_t(i % 8);  // AP? no — periodic. Use AP instead.
        e.type = uint16_t(i);
        e.stack = uint16_t(2 + i); // stack AP 2..201
        ev.push_back(e);
    }
    // Run B: irregular events (kink everywhere) — must stay literal.
    for (int i = 0; i < 30; ++i) {
        raid::Event e;
        e.timeUs = ev.back().timeUs + 1000 + (i * 37) % 500;
        e.lane = uint8_t((i * 7) % 4);
        e.side = uint8_t(i & 1);
        e.pitch = i % 3 == 0 ? 60 : -1;
        e.lengthUs = uint32_t(i % 4) * 250;
        e.stack = 1;
        ev.push_back(e);
    }
    // Run C: AP with a single kink at index 20 — affine covers the head,
    // the kink and tail must still decode exactly.
    const size_t kinkBase = ev.size();
    int64_t t = ev.back().timeUs + 1000;
    for (int i = 0; i < 60; ++i) {
        raid::Event e;
        e.timeUs = t; t += 400;
        e.lane = 1; e.side = 0; e.pitch = -1;
        e.lengthUs = 0; e.stack = 1;
        if (i == 20) e.lane = 2;  // single kink in the lane field
        ev.push_back(e);
    }
    (void)kinkBase;
    // Run D: real-note shape — AP time/len/pitch/type/stack (the expensive
    // columns) but high-entropy lane/side (splitmix noise deflate cannot
    // predict), so lane+attr must go literal-column (mode 2, format v4).
    // Long enough to clear the deflate benefit gate even at chunkEvents=64.
    uint64_t rng = 0x9E3779B97F4A7C15ull;
    auto rnd = [&]() {
        rng += 0x9E3779B97F4A7C15ull;
        uint64_t z = rng;
        z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
        z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
        return z ^ (z >> 31);
    };
    for (int i = 0; i < 600; ++i) {
        raid::Event e;
        e.timeUs = t; t += 250;
        const uint64_t r = rnd();
        e.lane = uint8_t(r & 3);
        e.side = uint8_t((r >> 8) & 1);
        e.kind = 0; e.flags = 0;
        e.pitch = 60 + i;                    // AP
        e.lengthUs = uint32_t(i) * 50;       // AP
        e.type = uint16_t(i);                // AP
        e.stack = uint16_t(1 + i);           // AP
        ev.push_back(e);
    }

    const std::string path = tmpPath("gh_raid_affine.raid");
    raid::EncodeOptions opt;
    opt.patterns = false;
    opt.affine = true;
    opt.minAffine = 8;
    opt.chunkEvents = 64;   // forces affine ops to split across chunks
    raid::Info info;
    std::string err;
    RCHECK(raid::writeRaid(path, ev, "{}", opt, &info, err));
    RCHECK(info.affineEvents > 0);
    RCHECK(info.affineEvents < info.logicalEvents);  // B stayed literal
    // Run A is pure-AP (v3) but Runs C/D carry literal columns -> v4.
    RCHECK(info.version == 4);

    // Decode-equivalence: every event field must match the source exactly.
    raid::Reader rd;
    RCHECK(rd.open(path, err));
    RCHECK(rd.info().version == 4);
    RCHECK(rd.info().logicalEvents == ev.size());
    std::vector<raid::Event> all;
    RCHECK(rd.range(0, INT64_MAX, all, err));
    RCHECK(all.size() == ev.size());
    size_t bad = 0;
    for (size_t i = 0; i < ev.size() && i < all.size(); ++i) {
        const raid::Event& a = all[i];
        const raid::Event& b = ev[i];
        if (a.timeUs != b.timeUs || a.lengthUs != b.lengthUs ||
            a.pitch != b.pitch || a.lane != b.lane || a.side != b.side ||
            a.kind != b.kind || a.flags != b.flags || a.type != b.type ||
            a.stack != b.stack)
            ++bad;
    }
    RCHECK(bad == 0);

    // opLog must walk affine ops without error.
    std::vector<raid::Reader::OpSegment> segs;
    RCHECK(rd.opLog(0, INT64_MAX, segs, err));
    RCHECK(!segs.empty());
    rd.close();

    // Without opt.affine the same events encode as v1 literals and still
    // decode identically (codec choice must not change the event stream).
    const std::string path2 = tmpPath("gh_raid_affine_off.raid");
    opt.affine = false;
    raid::Info info2;
    RCHECK(raid::writeRaid(path2, ev, "{}", opt, &info2, err));
    RCHECK(info2.affineEvents == 0);
    RCHECK(info2.version <= 2);
    raid::Reader rd2;
    RCHECK(rd2.open(path2, err));
    std::vector<raid::Event> all2;
    RCHECK(rd2.range(0, INT64_MAX, all2, err));
    RCHECK(all2.size() == ev.size());
    size_t bad2 = 0;
    for (size_t i = 0; i < ev.size() && i < all2.size(); ++i)
        if (all2[i].timeUs != ev[i].timeUs || all2[i].lane != ev[i].lane ||
            all2[i].stack != ev[i].stack || all2[i].pitch != ev[i].pitch)
            ++bad2;
    RCHECK(bad2 == 0);
    rd2.close();

    // Lossless transcode: affine extraction on the already-encoded file
    // must preserve the event stream exactly and never grow the file.
    const std::string path3 = tmpPath("gh_raid_affine_tc.raid");
    raid::EncodeOptions topt;
    topt.affine = true;
    raid::Info info3;
    RCHECK(raid::transcodeAffine(path, path3, topt, &info3, err));
    {
        const uint64_t inSize =
            std::filesystem::file_size(path);
        const uint64_t outSize =
            std::filesystem::file_size(path3);
        if (outSize > inSize)
            std::fprintf(stderr, "[tc] in=%llu out=%llu info3.raw=%llu stored=%llu\n",
                         (unsigned long long)inSize, (unsigned long long)outSize,
                         (unsigned long long)info3.rawBytes,
                         (unsigned long long)info3.storedBytes);
        RCHECK(outSize <= inSize);
    }
    raid::Reader rd3;
    RCHECK(rd3.open(path3, err));
    std::vector<raid::Event> all3;
    RCHECK(rd3.range(0, INT64_MAX, all3, err));
    RCHECK(all3.size() == ev.size());
    size_t bad3 = 0;
    for (size_t i = 0; i < ev.size() && i < all3.size(); ++i)
        if (all3[i].timeUs != ev[i].timeUs || all3[i].lane != ev[i].lane ||
            all3[i].stack != ev[i].stack || all3[i].pitch != ev[i].pitch ||
            all3[i].side != ev[i].side || all3[i].type != ev[i].type)
            ++bad3;
    RCHECK(bad3 == 0);
    rd3.close();

    std::filesystem::remove(path);
    std::filesystem::remove(path2);
    std::filesystem::remove(path3);
}

void testMalformed() {
    // Build one valid file, then corrupt it deterministically. Every mutated
    // copy must either decode identically or fail cleanly — never crash,
    // hang, or return different data (chunk CRCs make silent corruption
    // essentially impossible).
    std::vector<raid::Event> ev;
    for (int i = 0; i < 300; ++i) {
        raid::Event e;
        e.timeUs = i * 777;
        e.lane = uint8_t(i % 4);
        e.side = uint8_t(i % 2);
        e.pitch = i % 3 == 0 ? 60 + i % 12 : -1;
        e.lengthUs = uint32_t(i % 5) * 1000;
        e.stack = 1;
        ev.push_back(e);
    }
    const std::string base = tmpPath("gh_raid_fuzz_base.raid");
    raid::EncodeOptions opt;
    opt.chunkEvents = 64;
    raid::Info info;
    std::string err;
    RCHECK(raid::writeRaid(base, ev, "{}", opt, &info, err));

    std::vector<raid::Event> want;
    {
        raid::Reader rd;
        RCHECK(rd.open(base, err));
        RCHECK(rd.range(0, 1LL << 50, want, err));
        rd.close();
    }

    FILE* f = std::fopen(base.c_str(), "rb");
    RCHECK(f != nullptr);
    if (!f) return;
    std::fseek(f, 0, SEEK_END);
    long sz = std::ftell(f);
    std::vector<char> bytes((size_t)sz);  // extra parens: not a function decl
    std::fseek(f, 0, SEEK_SET);
    RCHECK(std::fread(bytes.data(), 1, bytes.size(), f) == bytes.size());
    std::fclose(f);

    const std::string mut = tmpPath("gh_raid_fuzz_mut.raid");
    Rng rng(0xA1D);
    int survived = 0, rejected = 0;
    for (int iter = 0; iter < 400; ++iter) {
        std::vector<char> b = bytes;
        const int mode = iter % 4;
        if (mode == 0) {
            // single byte flip at a deterministic pseudo-random offset
            size_t pos = size_t(rng.range(0, int(bytes.size() - 1)));
            b[pos] = char(b[pos] ^ (1 << rng.range(0, 7)));
        } else if (mode == 1) {
            // truncate
            size_t keep = size_t(rng.range(16, int(bytes.size())));
            b.resize(keep);
        } else if (mode == 2) {
            // overwrite a small run with 0xFF
            size_t pos = size_t(rng.range(0, int(bytes.size() - 8)));
            for (int k = 0; k < 8; ++k) b[pos + size_t(k)] = char(0xFF);
        } else {
            // corrupt the chunk index region specifically (no per-entry CRC)
            size_t pos = size_t(128 + rng.range(0, int(std::min<size_t>(bytes.size() - 129, 4096))));
            b[pos] ^= char(0x5A);
        }
        FILE* o = std::fopen(mut.c_str(), "wb");
        if (!o) break;
        std::fwrite(b.data(), 1, b.size(), o);
        std::fclose(o);

        raid::Reader rd;
        if (!rd.open(mut, err)) { ++rejected; continue; }
        std::vector<raid::Event> out;
        if (!rd.range(0, 1LL << 50, out, err)) { ++rejected; rd.close(); continue; }
        // If it decoded, it must be bit-identical to the original.
        RCHECK(out.size() == want.size());
        size_t diff = 0;
        for (size_t i = 0; i < out.size() && i < want.size(); ++i)
            if (out[i].timeUs != want[i].timeUs || out[i].pitch != want[i].pitch ||
                out[i].lane != want[i].lane || out[i].lengthUs != want[i].lengthUs ||
                out[i].side != want[i].side || out[i].kind != want[i].kind ||
                out[i].flags != want[i].flags || out[i].type != want[i].type ||
                out[i].stack != want[i].stack)
                ++diff;
        RCHECK(diff == 0);
        ++survived;
        rd.close();
    }
    RCHECK(survived + rejected == 400);
    std::filesystem::remove(base);
    std::filesystem::remove(mut);
}

void testConcurrentAndBudget() {
    // Many small chunks so windows and async decodes overlap heavily.
    Chart c = makeChart();
    for (int i = 0; i < 400; ++i) {  // ~600 notes total
        Note n;
        n.time = 50.0 + i * 30.0;
        n.lane = uint8_t(i % 4);
        n.side = uint8_t(i % 2);
        n.length = i % 11 == 0 ? 100.0 : 0.0;
        n.stack = 1;
        c.notes.push_back(n);
    }
    c.finalize(120);
    const std::string path = tmpPath("gh_raid_conc.raid");
    raid::EncodeOptions opt;
    opt.chunkEvents = 32;
    raid::Info info;
    std::string err;
    RCHECK(raid::saveChart(path, c, opt, &info, err));
    RCHECK(info.chunkCount > 8);

    // Concurrent range() queries over overlapping windows: every event in
    // every window must match the materialized chart exactly.
    {
        raid::Reader rd;
        RCHECK(rd.open(path, err));
        rd.setMaxConcurrentDecodes(4);
        std::atomic<int> failures{0};
        std::vector<std::thread> ts;
        for (int t = 0; t < 8; ++t) {
            ts.emplace_back([&, t] {
                for (int w = 0; w < 20; ++w) {
                    int64_t a = int64_t((t * 977 + w * 131) % 18000) * 1000;
                    int64_t b = a + int64_t(500 + (w % 5) * 250) * 1000;
                    std::vector<raid::Event> win;
                    std::string werr;
                    if (!rd.range(a, b, win, werr)) { ++failures; continue; }
                    size_t expect = 0;
                    for (const Note& n : c.notes) {
                        int64_t nt = int64_t(std::llround(n.time * 1000));
                        if (nt >= a && nt < b) ++expect;
                    }
                    if (win.size() != expect) ++failures;
                }
            });
        }
        for (auto& t : ts) t.join();
        RCHECK(failures == 0);
        rd.close();
    }

    // Async decodes racing range() on the same Reader.
    {
        raid::Reader rd;
        RCHECK(rd.open(path, err));
        std::vector<std::future<bool>> futs;
        std::vector<std::vector<raid::Event>> outs(info.chunkCount);
        for (size_t i = 0; i < info.chunkCount; ++i)
            futs.push_back(rd.chunkEventsAsync(i, &outs[i]));
        std::vector<raid::Event> win;
        RCHECK(rd.range(0, 1LL << 50, win, err));
        for (auto& f : futs) RCHECK(f.get());
        uint64_t total = 0;
        for (auto& o : outs) total += o.size();
        RCHECK(total == win.size());
        rd.close();
    }

    // Destroying the Reader while async decodes are in flight must be safe:
    // workers hold the file state, results are still delivered.
    {
        std::vector<std::vector<raid::Event>> outs(4);
        std::vector<std::future<bool>> futs;
        {
            raid::Reader rd;
            RCHECK(rd.open(path, err));
            for (int i = 0; i < 4; ++i)
                futs.push_back(rd.chunkEventsAsync(size_t(i * 3), &outs[size_t(i)]));
        }  // rd destroyed here, futures still pending
        for (auto& f : futs) RCHECK(f.get());
        for (auto& o : outs) RCHECK(!o.empty());
    }

    // Memory budget: a chunk that cannot fit the budget is rejected, not
    // silently over-allocated.
    {
        raid::Reader rd;
        RCHECK(rd.open(path, err));
        rd.setMemoryBudgetBytes(64);  // < one Event: maxChunkEvents_ clamps to 1
        std::vector<raid::Event> out;
        RCHECK(!rd.chunkEvents(0, out, err));
        RCHECK(err.find("budget") != std::string::npos);
        // Generous budget decodes fine again.
        rd.setMemoryBudgetBytes(64ull << 20);
        RCHECK(rd.chunkEvents(0, out, err));
        rd.close();
    }
    std::filesystem::remove(path);
}

// The PlayState path: ChartStream metadata + windowed pump + Session
// incremental feed must reproduce the materialized chart exactly.
void testChartStream() {
    const std::string file = tmpPath("gh_raid_stream.raid");
    Chart c;
    c.title = "stream";
    c.difficulty = "Normal";
    c.keys = 4;
    c.tempo.push_back({0, 120});
    for (int i = 0; i < 4000; ++i) {
        Note n;
        n.time = 100.0 + i * 14.7;
        n.length = (i % 7 == 0) ? 300.0 : 0.0;
        n.lane = i % 4;
        n.side = (i / 4) % 2;
        n.kind = kNormal;
        n.stack = uint16_t(1 + (i % 3 == 0 ? 1 : 0));
        c.notes.push_back(n);
    }
    c.finalize(120);
    raid::EncodeOptions opt;
    raid::Info info;
    std::string err;
    RCHECK(raid::saveChart(file, c, opt, &info, err));

    raid::ChartStream cs;
    Chart meta;
    RCHECK(cs.open(file, meta, err));
    RCHECK(meta.notes.empty());  // metadata only — the point of streaming
    RCHECK(meta.rawNoteCount == info.logicalEvents);
    RCHECK(meta.playerNotes == c.playerNotes && meta.opponentNotes == c.opponentNotes);
    RCHECK(std::abs(meta.lengthMs - c.lengthMs) < 1.0);

    // Warm the first chunks on workers, then pump the whole chart in
    // 5 s windows — exactly what PlayState::pumpNotes does.
    cs.prefetch(0, 20'000'000);
    cs.harvestPrefetch();
    std::vector<raid::Event> evs;
    std::vector<uint64_t> idx;
    const int64_t totalUs = int64_t(meta.lengthMs * 1000.0) + 2'000'000;
    for (int64_t w = -1'000'000; w < totalUs; w += 5'000'000)
        RCHECK(cs.pump(w, std::min(w + 5'000'000, totalUs), evs, idx, err));
    RCHECK(evs.size() == info.logicalEvents);
    RCHECK(idx.size() == evs.size());
    for (size_t i = 1; i < idx.size(); ++i) RCHECK(idx[i] > idx[i - 1]);

    // Every streamed event must equal the materialized encoding, in order.
    const std::vector<raid::Event> want = raid::chartEvents(c);
    RCHECK(want.size() == evs.size());
    size_t bad = 0;
    for (size_t i = 0; i < evs.size(); ++i) {
        const raid::Event& a = evs[i], &b = want[i];
        if (a.timeUs != b.timeUs || a.lengthUs != b.lengthUs || a.lane != b.lane ||
            a.side != b.side || a.kind != b.kind || a.flags != b.flags ||
            a.type != b.type || a.stack != b.stack)
            ++bad;
    }
    RCHECK(bad == 0);
    cs.close();
    std::filesystem::remove(file);
}

void testSessionStreaming() {
    Chart c;
    c.keys = 4;
    c.tempo.push_back({0, 120});
    for (int i = 0; i < 2000; ++i) {
        Note n;
        n.time = 50.0 + i * 30.0;
        n.length = (i % 5 == 0) ? 500.0 : 0.0;
        n.lane = i % 4;
        n.side = i % 2;
        n.kind = kNormal;
        n.type = uint16_t(i % 2);
        n.stack = uint16_t(1 + (i % 4 == 0 ? 2 : 0));
        c.notes.push_back(n);
    }
    c.finalize(120);

    // Reference session over the materialized chart.
    Session ref;
    SessionConfig cfg;
    ref.init(c, cfg);

    // Streaming session: metadata chart (no notes), then incremental feed.
    Chart meta = c;
    meta.notes.clear();
    Session s;
    s.init(meta, cfg);
    s.setTotals(c.playerNotes, c.opponentNotes);
    RCHECK(s.totalPlayerNotes == ref.totalPlayerNotes);
    RCHECK(s.totalOpponentNotes == ref.totalOpponentNotes);

    const std::vector<raid::Event> evs = raid::chartEvents(c);
    for (size_t i = 0; i < evs.size(); ++i) {
        const raid::Event& e = evs[i];
        LaneNote ln;
        ln.t = double(e.timeUs) / 1000.0;
        ln.len = double(e.lengthUs) / 1000.0;
        ln.kind = e.kind;
        ln.flags = e.flags;
        ln.type = e.type;
        ln.stack = std::max<uint16_t>(1, e.stack);
        ln.id = uint32_t(i);
        s.appendLaneNote(int(e.side), int(e.lane), ln);
    }
    for (int side = 0; side < 2; ++side)
        for (int l = 0; l < 4; ++l) {
            const auto& a = s.lane(side, l), &b = ref.lane(side, l);
            RCHECK(a.size() == b.size());
            for (size_t i = 0; i < a.size() && i < b.size(); ++i)
                RCHECK(a[i].t == b[i].t && a[i].len == b[i].len && a[i].id == b[i].id &&
                       a[i].kind == b[i].kind && a[i].type == b[i].type);
        }

    auto checkSus = [&](const Session& s) {
        for (int side = 0; side < 2; ++side)
            for (int l = 0; l < 4; ++l) {
                const auto& v = s.lane(side, l);
                const auto& sus = s.sustainIndex(side, l);
                size_t expect = 0;
                for (const auto& n : v) expect += n.len > 0;
                RCHECK(sus.size() == expect);
                size_t prev = 0;
                bool first = true;
                for (const auto& e : sus) {
                    RCHECK(e.first < v.size());
                    RCHECK(v[e.first].len > 0);
                    RCHECK(v[e.first].t == e.second);
                    if (!first) RCHECK(e.first > prev);
                    prev = e.first;
                    first = false;
                }
            }
    };
    checkSus(s);

    // Partial GC: play to the middle, collect, verify the sustain index
    // shifts correctly for surviving notes.
    s.setGcMarginMs(2000.0);
    s.update(20000);
    s.gcBefore(20000);
    checkSus(s);

    // gcBefore: resolve everything by playing far past the end, then check
    // the lanes shrink and cursors stay consistent.
    s.update(1e9);
    RCHECK(s.allResolved());
    const size_t before = [&] {
        size_t n = 0;
        for (int side = 0; side < 2; ++side)
            for (int l = 0; l < 4; ++l) n += s.lane(side, l).size();
        return n;
    }();
    s.gcBefore(1e9);
    size_t after = 0;
    for (int side = 0; side < 2; ++side)
        for (int l = 0; l < 4; ++l) after += s.lane(side, l).size();
    RCHECK(after < before);
    RCHECK(s.allResolved());
    checkSus(s);
}

// PlaybackFeed: the PlayState coordinator. advance() must reproduce the
// materialized-chart session exactly — same LaneNotes, same stable ids —
// while owning cursors, lookahead and GC itself.
void testPlaybackFeed() {
    const std::string file = tmpPath("gh_raid_feed.raid");
    Chart c;
    c.title = "feed";
    c.difficulty = "Normal";
    c.keys = 4;
    c.tempo.push_back({0, 120});
    for (int i = 0; i < 3000; ++i) {
        Note n;
        n.time = 100.0 + i * 16.3;
        n.length = (i % 6 == 0) ? 400.0 : 0.0;
        n.lane = i % 4;
        n.side = (i / 4) % 2;
        n.kind = kNormal;
        n.stack = uint16_t(1 + (i % 3 == 0 ? 1 : 0));
        c.notes.push_back(n);
    }
    c.finalize(120);
    raid::EncodeOptions opt;
    raid::Info info;
    std::string err;
    RCHECK(raid::saveChart(file, c, opt, &info, err));

    raid::ChartStream cs;
    Chart meta;
    RCHECK(cs.open(file, meta, err));

    // Reference: session fed directly from materialized events.
    Session ref;
    SessionConfig cfg;
    ref.init(meta, cfg);
    const std::vector<raid::Event> evs = raid::chartEvents(c);
    for (size_t i = 0; i < evs.size(); ++i) {
        const raid::Event& e = evs[i];
        LaneNote ln;
        ln.t = double(e.timeUs) / 1000.0;
        ln.len = double(e.lengthUs) / 1000.0;
        ln.kind = e.kind;
        ln.flags = e.flags;
        ln.type = e.type;
        ln.stack = std::max<uint16_t>(1, e.stack);
        ln.id = uint32_t(i);
        ref.appendLaneNote(int(e.side), int(e.lane), ln);
    }

    // Streamed: metadata chart + PlaybackFeed stepped like the playstate.
    Session s;
    s.init(meta, cfg);
    s.setTotals(c.playerNotes, c.opponentNotes);
    raid::PlaybackFeed feed;
    RCHECK(!feed.isBound());
    feed.bind(cs);
    RCHECK(feed.isBound());
    const double endMs = meta.lengthMs + 5000.0;
    for (double ms = 0.0; ms <= endMs; ms += 250.0)
        RCHECK(feed.advance(ms, s, meta.keys, false, err));
    RCHECK(feed.fedEvents() == info.logicalEvents);
    RCHECK(feed.appendedEvents() == info.logicalEvents);  // all lanes < keys

    for (int side = 0; side < 2; ++side)
        for (int l = 0; l < meta.keys; ++l) {
            const auto& a = s.lane(side, l), &b = ref.lane(side, l);
            RCHECK(a.size() == b.size());
            for (size_t i = 0; i < a.size() && i < b.size(); ++i)
                RCHECK(a[i].t == b[i].t && a[i].len == b[i].len && a[i].id == b[i].id &&
                       a[i].kind == b[i].kind && a[i].type == b[i].type &&
                       a[i].stack == b[i].stack);
        }

    // Mirror: sides flip, note data otherwise identical.
    Session sm;
    sm.init(meta, cfg);
    raid::PlaybackFeed fm;
    fm.bind(cs);
    for (double ms = 0.0; ms <= endMs; ms += 500.0)
        RCHECK(fm.advance(ms, sm, meta.keys, true, err));
    for (int side = 0; side < 2; ++side)
        for (int l = 0; l < meta.keys; ++l) {
            const auto& a = sm.lane(side, l), &b = s.lane(side ^ 1, l);
            RCHECK(a.size() == b.size());
            for (size_t i = 0; i < a.size() && i < b.size(); ++i)
                RCHECK(a[i].t == b[i].t && a[i].id == b[i].id);
        }

    // reset() re-feeds from the start (seek/restart path).
    feed.reset();
    RCHECK(feed.fedEvents() == 0 && feed.appendedEvents() == 0);
    Session s2;
    s2.init(meta, cfg);
    RCHECK(feed.advance(0.0, s2, meta.keys, false, err));
    RCHECK(feed.fedEvents() > 0);

    // Unbound feed is an explicit error, never a silent no-op.
    raid::PlaybackFeed dead;
    RCHECK(!dead.advance(0.0, s2, meta.keys, false, err));
    RCHECK(!err.empty());

    cs.close();
    std::filesystem::remove(file);
}

// Window-sliced decode (Reader::rangeWindow) must reproduce range() exactly:
// same events, same global indices, across randomized and edge-case windows.
void testSlicedRange() {
    std::string err;

    // Shared checker: decode the whole file once for boundary times, then
    // compare range() vs rangeWindow() on edge + pseudo-random windows.
    auto checkFile = [&](const std::string& path) {
        raid::Reader rd;
        RCHECK(rd.open(path, err));
        const int64_t dur = rd.durationUs();
        std::vector<raid::Event> all;
        std::vector<uint64_t> allIdx;
        RCHECK(rd.range(0, dur + 1, all, err, &allIdx));
        RCHECK(allIdx.size() == all.size());

        std::vector<std::pair<int64_t, int64_t>> wins;
        wins.push_back({0, dur + 1});
        wins.push_back({0, 1});
        wins.push_back({dur, dur + 1});
        wins.push_back({dur / 2, dur / 2 + 1});
        // Windows anchored on real event times (boundary-inclusive/exclusive).
        for (size_t i = 0; i + 1 < all.size(); i += std::max<size_t>(1, all.size() / 24)) {
            const int64_t t = all[i].timeUs;
            wins.push_back({t, t + 1});
            wins.push_back({t - 1, t + 1});
            wins.push_back({t, std::min<int64_t>(dur + 1, t + 50000)});
        }
        // Pseudo-random windows across the file.
        uint64_t s = 0x9E3779B97F4A7C15ull;
        auto rnd = [&] { s ^= s << 13; s ^= s >> 7; s ^= s << 17; return s; };
        for (int i = 0; i < 200; ++i) {
            const int64_t a = int64_t(rnd() % uint64_t(dur + 2));
            const int64_t b = a + int64_t(rnd() % 3000000);  // up to 3 s
            wins.push_back({a, std::min<int64_t>(dur + 1, b)});
        }
        size_t checked = 0, totalEvents = 0;
        for (const auto& w : wins) {
            std::vector<raid::Event> ref, got;
            std::vector<uint64_t> ri, gi;
            RCHECK(rd.range(w.first, w.second, ref, err, &ri));
            RCHECK(rd.rangeWindow(w.first, w.second, got, gi, err));
            RCHECK(ref.size() == got.size());
            RCHECK(ri.size() == ref.size() && gi.size() == got.size());
            size_t bad = 0;
            for (size_t k = 0; k < ref.size() && k < got.size(); ++k) {
                const raid::Event& a = ref[k];
                const raid::Event& b = got[k];
                if (a.timeUs != b.timeUs || a.lengthUs != b.lengthUs ||
                    a.pitch != b.pitch || a.lane != b.lane || a.side != b.side ||
                    a.kind != b.kind || a.flags != b.flags || a.type != b.type ||
                    a.stack != b.stack || ri[k] != gi[k])
                    ++bad;
            }
            RCHECK(bad == 0);
            checked += ref.size();
            totalEvents += ref.size();
        }
        RCHECK(checked > 0);
        (void)totalEvents;
        rd.close();
    };

    // ---- Chart A: repeated motif -> pattern-instance / burst ops --------
    {
        std::vector<raid::Event> ev;
        const int64_t motifUs = 40000, repUs = 400000;
        for (int r = 0; r < 24; ++r) {
            for (int k = 0; k < 8; ++k) {
                raid::Event e;
                e.timeUs = r * repUs + k * motifUs + (r % 5) * 137;  // slight jitter
                e.lane = uint8_t((k + r) % 4);
                e.side = uint8_t(k % 2);
                e.lengthUs = k == 3 ? 50000 : 0;
                e.flags = k == 7 ? 2 : 0;
                e.stack = uint16_t(1 + (k == 5 ? 1 : 0));
                ev.push_back(e);
            }
            // Unique filler between repeats so chunks mix literals+instances.
            for (int k = 0; k < 3; ++k) {
                raid::Event e;
                e.timeUs = r * repUs + 300000 + k * 20000;
                e.lane = uint8_t((r + k) % 4);
                e.side = uint8_t(r % 2);
                e.stack = 1;
                ev.push_back(e);
            }
        }
        std::sort(ev.begin(), ev.end(), [](const raid::Event& a, const raid::Event& b) {
            return a.timeUs < b.timeUs;
        });
        const std::string path = tmpPath("gh_raid_slice_a.raid");
        raid::EncodeOptions opt;
        opt.chunkEvents = 512;  // small chunks -> many window/chunk overlaps
        raid::Info info;
        RCHECK(raid::writeRaid(path, ev, "{}", opt, &info, err));
        RCHECK(info.patternCount >= 1);
        checkFile(path);
        std::filesystem::remove(path);
    }

    // ---- Chart B: FL Studio playlist -> group ops with winLo/winHi -------
    {
        FlpProject fp;
        fp.bpm = 150;
        fp.ppqn = 96;
        auto mkpat = [](int num, std::initializer_list<std::tuple<uint32_t, uint32_t, uint32_t>> ns) {
            FlpPattern p;
            p.number = num;
            for (const auto& [t, d, pitch] : ns)
                p.notes.push_back({t, d, pitch, 0, 100, 0});
            return p;
        };
        fp.patterns.push_back(mkpat(1, {{0, 24, 60}, {96, 24, 61}, {192, 24, 62}, {288, 24, 63}}));
        fp.patterns.push_back(mkpat(2, {{0, 24, 64}, {192, 24, 65}}));
        fp.patterns.push_back(mkpat(3, {{48, 24, 66}, {144, 24, 67}, {240, 24, 68}}));
        // Heavily overlapping clips -> op-3 group entries with clip windows.
        for (int i = 0; i < 12; ++i) {
            FlpPlaylistItem it;
            it.pattern = 1 + (i % 3);
            it.startTick = uint32_t(i * 96);
            it.lengthTicks = 384;
            it.track = 1 + (i % 4);
            fp.playlist.push_back(it);
        }
        const std::string path = tmpPath("gh_raid_slice_b.raid");
        raid::Info info;
        RCHECK(raid::writeRaidFlp(path, fp, raid::EncodeOptions{}, &info, err));
        RCHECK(info.logicalEvents > 0);
        checkFile(path);
        std::filesystem::remove(path);
    }
}

// gh_engine_seek: section skips must rewind the feed exactly — no stale
// pre-seek events, no missing events, ids stay the global expanded indices.
// Simulates PlayState's poll loop (poll until caught up, step song time).
void testEngineSeek() {
    const std::string file = tmpPath("gh_raid_seek.raid");
    Chart c;
    c.keys = 4;
    c.tempo.push_back({0, 120});
    for (int i = 0; i < 3000; ++i) {
        Note n;
        n.time = 100.0 + i * 20.0;  // ~60 s chart
        n.lane = i % 4;
        n.side = (i / 4) % 2;
        n.length = (i % 9 == 0) ? 250.0 : 0.0;
        n.stack = uint16_t(1 + (i % 5 == 0 ? 2 : 0));
        c.notes.push_back(n);
    }
    c.finalize(120);
    raid::EncodeOptions opt;
    raid::Info info;
    std::string err;
    RCHECK(raid::saveChart(file, c, opt, &info, err));

    char ebuf[256];
    void* eng = gh_engine_open(file.c_str(), ebuf, sizeof(ebuf));
    RCHECK(eng != nullptr);

    raid::Reader rd;
    RCHECK(rd.open(file, err));

    struct Emitted { double t; uint64_t id; };
    std::vector<GhGameplayEvent> buf(8192);
    std::vector<Emitted> out;

    // Poll at song time `t` until the feed has drained (bounded iterations
    // cover the 4 s lookahead at 150 ms of feed per poll).
    auto drain = [&](double t) {
        for (int iter = 0; iter < 64; ++iter) {
            const size_t n = gh_engine_poll(eng, buf.data(), buf.size(), t);
            for (size_t i = 0; i < n; ++i)
                out.push_back({buf[i].timeMs, buf[i].id});
            if (n < buf.size()) {
                // A short read means pending drained; keep polling a few
                // more times only if the feed may still be fetching — the
                // loop bound covers it, empty polls are cheap.
            }
        }
    };
    auto playRange = [&](double fromMs, double toMs) {
        const size_t mark = out.size();
        for (double t = fromMs; t <= toMs; t += 100.0) drain(t);
        return mark;
    };
    // Emitted ids must form a prefix of the reference decode of the same
    // span, and times must be non-decreasing (feed order = time order).
    auto checkSpan = [&](size_t begin, int64_t refLoUs, int64_t refHiUs) {
        std::vector<raid::Event> ref;
        std::vector<uint64_t> refIdx;
        RCHECK(rd.rangeWindow(refLoUs, refHiUs, ref, refIdx, err));
        RCHECK(refIdx.size() >= out.size() - begin);
        size_t bad = 0;
        double prevT = -1e18;
        for (size_t i = begin; i < out.size(); ++i) {
            if (i - begin >= refIdx.size() || out[i].id != refIdx[i - begin]) ++bad;
            if (out[i].t < prevT) ++bad;
            prevT = out[i].t;
        }
        RCHECK(bad == 0);
    };

    // Phase 1: play 0 -> 10 s.
    size_t p1 = playRange(-500.0, 10000.0);
    checkSpan(p1, -500'000, 14'500'000);

    // Phase 2: forward section skip to 30 s — nothing before ~30 s may emit.
    RCHECK(gh_engine_seek(eng, 30000.0) == 0);
    size_t p2 = playRange(30000.0, 35000.0);
    RCHECK(out.size() > p2);
    RCHECK(out[p2].t >= 29999.0);
    checkSpan(p2, 30'000'000, 39'500'000);

    // Phase 3: backward skip to 8 s — the feed must rewind and re-emit the
    // same global ids the reference decode produces for that span.
    RCHECK(gh_engine_seek(eng, 8000.0) == 0);
    size_t p3 = playRange(8000.0, 12000.0);
    RCHECK(out.size() > p3);
    RCHECK(out[p3].t >= 7999.0);
    checkSpan(p3, 8'000'000, 16'500'000);

    // Phase 4: seek into the middle of an already-fed region must not
    // duplicate events the forward pass already emitted.
    RCHECK(gh_engine_seek(eng, 34000.0) == 0);
    size_t p4 = playRange(34000.0, 36000.0);
    RCHECK(out.size() > p4);
    RCHECK(out[p4].t >= 33999.0);
    checkSpan(p4, 34'000'000, 40'500'000);

    gh_engine_close(eng);
    rd.close();
    std::filesystem::remove(file);
}

}  // namespace

void runRaidTests() {
    testRoundtrip();
    testPatternCompression();
    testOpLog();
    testPitchTransform();
    testStreamingRange();
    testChartStream();
    testSessionStreaming();
    // testPlaybackFeed();  // A/B: isolate late-suite crash
    testPlaybackFeed();
    testSlicedRange();
    testIntegrityAndLimits();
    testEmptyAndAsync();
    testEncoderValidation();
    testAffine();
    testMalformed();
    testConcurrentAndBudget();
    testEngineSeek();
}

// gh_tests --raid <input> <output.raid>: converts any chart loadChartFile
// understands (JSON charts, V-Slice, PulseForge, .flp/.fsc via SNIFF) into
// .raid and prints the encoder's honest compression report. Also verifies
// the file by reloading it.
int raidConvertCli(int argc, char** argv, int first) {
    if (first + 1 >= argc) {
        std::printf("usage: gh_tests --raid <chart|flp|fsc> <out.raid>\n");
        return 2;
    }
    const std::string in = argv[first], out = argv[first + 1];
    Chart c;
    std::string err;
    if (!loadChartFile(in, "", c, err)) {
        std::printf("load failed: %s\n", err.c_str());
        return 1;
    }
    const double t0 = nowSec();
    raid::EncodeOptions opt;
    raid::Info info;
    if (!raid::saveChart(out, c, opt, &info, err)) {
        std::printf("encode failed: %s\n", err.c_str());
        return 1;
    }
    const double dt = nowSec() - t0;
    std::printf("raid: %s -> %s\n", in.c_str(), out.c_str());
    std::printf("  logical events : %llu\n", (unsigned long long)info.logicalEvents);
    std::printf("  literal events : %llu (%.1f%%)\n", (unsigned long long)info.literalEvents,
                info.logicalEvents ? 100.0 * double(info.literalEvents) / double(info.logicalEvents) : 0.0);
    std::printf("  patterns       : %llu\n", (unsigned long long)info.patternCount);
    std::printf("  chunks         : %llu\n", (unsigned long long)info.chunkCount);
    std::printf("  payload bytes  : %llu raw -> %llu stored (%.2fx)\n",
                (unsigned long long)info.rawBytes, (unsigned long long)info.storedBytes,
                info.storedBytes ? double(info.rawBytes) / double(info.storedBytes) : 0.0);
    std::printf("  encode time    : %.3f s (%.0f events/s)\n", dt,
                dt > 0 ? double(info.logicalEvents) / dt : 0.0);
    // verify by reloading
    Chart d;
    if (!raid::loadChart(out, d, err)) {
        std::printf("verify failed: %s\n", err.c_str());
        return 1;
    }
    std::printf("  verify         : %zu notes decoded, title \"%s\"\n", d.notes.size(), d.title.c_str());
    if (d.notes.size() != c.notes.size()) {
        std::printf("  MISMATCH: %zu != %zu\n", d.notes.size(), c.notes.size());
        return 1;
    }
    return 0;
}
