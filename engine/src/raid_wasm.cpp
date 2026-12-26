// raid_wasm: browser/WASM entry points for the raid_engine CLI commands
// surfaced by raidtool (info, verify, window, meta, patterns, stacksums).
// Output goes through std::printf -> emscripten's Module.print, which the
// page captures as the "log pane". Input files arrive via MEMFS: the page
// writes uploaded bytes to a path and passes it here.
//
//   raid_cmd("info", "/chart.raid", "", "") -> int (process exit-style)
#include <chrono>
// raid_wasm.cpp only exposes raid_cmd(); it is compiled together with the
// engine sources but never linked into native targets.
#ifdef __EMSCRIPTEN__

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <set>
#include <string>
#include <vector>

#include "raid.hpp"
#include "raid_chart.hpp"
#include "chart.hpp"

using namespace gh;

namespace {

int cmdInfo(const std::string& path) {
    raid::Reader rd;
    std::string err;
    if (!rd.open(path, err)) { std::printf("open failed: %s\n", err.c_str()); return 1; }
    const raid::Info& i = rd.info();
    std::printf("%s\n", path.c_str());
    std::printf("  version        : %u\n", i.version);
    std::printf("  logical events : %llu\n", (unsigned long long)i.logicalEvents);
    std::printf("  chunks         : %llu\n", (unsigned long long)i.chunkCount);
    std::printf("  patterns       : %llu\n", (unsigned long long)i.patternCount);
    {
        uint64_t uev = 0, un = 0;
        if (rd.uniqueStats(uev, un, err))
            std::printf("  unique notes   : %llu in %llu stored events (pattern table)\n",
                        (unsigned long long)un, (unsigned long long)uev);
    }
    {
        std::vector<raid::EmbeddedAsset> packs;
        if (rd.embeddedAssets(packs, err)) {
            for (const raid::EmbeddedAsset& p : packs)
                std::printf("  %s  : %s (%s)\n", p.reference ? "pack ref" : "embedded pack",
                            p.name.c_str(), p.reference ? p.refPath.c_str() : "");
        }
    }
    std::printf("  duration       : %.0f ms\n", double(rd.durationUs()) / 1000.0);
    rd.close();
    return 0;
}

int cmdVerify(const std::string& path) {
    Chart c;
    std::string err;
    if (!raid::loadChart(path, c, err)) {
        std::printf("decode failed: %s\n", err.c_str());
        return 1;
    }
    std::printf("%s: %zu notes, title \"%s\", %.0f ms\n", path.c_str(), c.notes.size(),
                c.title.c_str(), c.lengthMs);
    return 0;
}

int cmdWindow(const std::string& path, const char* a, const char* b) {
    raid::Reader rd;
    std::string err;
    if (!rd.open(path, err)) { std::printf("open failed: %s\n", err.c_str()); return 1; }
    const int64_t lo = (a && a[0]) ? int64_t(std::atof(a) * 1000.0) : 0;
    const int64_t hi = (b && b[0]) ? int64_t(std::atof(b) * 1000.0) : INT64_MAX;
    std::vector<raid::Event> evs;
    if (!rd.range(lo, hi, evs, err)) { std::printf("range failed: %s\n", err.c_str()); return 1; }
    std::printf("%lld events in [%.0f, %.0f) ms\n", (long long)evs.size(),
                double(lo) / 1000.0, double(hi) / 1000.0);
    for (const raid::Event& e : evs)
        std::printf("  t=%lld.%03d ms lane=%u side=%u kind=%u pitch=%d len=%lld us type=%u stack=%u\n",
                    (long long)(e.timeUs / 1000), int(e.timeUs % 1000), e.lane, e.side, e.kind,
                    e.pitch, (long long)e.lengthUs, e.type, e.stack);
    rd.close();
    return 0;
}

int cmdMeta(const std::string& path) {
    raid::Reader rd;
    std::string err;
    if (!rd.open(path, err)) { std::printf("open failed: %s\n", err.c_str()); return 1; }
    std::fputs(rd.metaJson().c_str(), stdout);
    std::fputc('\n', stdout);
    rd.close();
    return 0;
}

int cmdPatterns(const std::string& path, const char* a, const char* b) {
    raid::Reader rd;
    std::string err;
    if (!rd.open(path, err)) { std::printf("open failed: %s\n", err.c_str()); return 1; }
    const int64_t lo = (a && a[0]) ? int64_t(std::atof(a) * 1000.0) : 0;
    const int64_t hi = (b && b[0]) ? int64_t(std::atof(b) * 1000.0) : INT64_MAX;
    std::vector<raid::Reader::OpSegment> segs;
    if (!rd.opLog(lo, hi, segs, err)) { std::printf("op log failed: %s\n", err.c_str()); return 1; }
    uint64_t lits = 0, pats = 0, ppChanges = 0;
    std::set<uint32_t> used;
    int64_t prevPat = -1;
    for (const raid::Reader::OpSegment& s : segs) {
        if (s.kind == 2) {
            ++pats;
            used.insert(s.count);
            if (prevPat >= 0 && int64_t(s.count) != prevPat) ++ppChanges;
            prevPat = int64_t(s.count);
            std::printf("  pat#%-6u x%-4u chunk %-3u [%10.1f - %10.1f ms]  pitch%+d lane%+d\n",
                        s.count, s.aux, s.chunk, double(s.startUs) / 1000.0,
                        double(s.endUs) / 1000.0, s.pitchDelta, s.laneDelta);
        } else {
            ++lits;
            prevPat = -1;
            std::printf("  lit      chunk %-3u [%10.1f - %10.1f ms]  %u events\n",
                        s.chunk, double(s.startUs) / 1000.0,
                        double(s.endUs) / 1000.0, s.count);
        }
    }
    std::printf("  segments: %zu (%llu literal runs, %llu pattern instances)\n",
                segs.size(), (unsigned long long)lits, (unsigned long long)pats);
    std::printf("  pattern->pattern changes: %llu   distinct patterns: %zu\n",
                (unsigned long long)ppChanges, used.size());
    rd.close();
    return 0;
}

int cmdStacksums(const std::string& path) {
    raid::Reader rd;
    std::string err;
    if (!rd.open(path, err)) { std::printf("open failed: %s\n", err.c_str()); return 1; }
    const raid::Info& info = rd.info();
    uint64_t sideP = 0, sideO = 0, events = 0;
    auto t0 = std::chrono::steady_clock::now();
    for (size_t i = 0; i < info.chunkCount; ++i) {
        std::vector<raid::Event> evs;
        if (!rd.chunkEvents(i, evs, err)) {
            std::printf("chunk %zu failed: %s\n", i, err.c_str());
            return 1;
        }
        for (const raid::Event& e : evs) {
            ++events;
            const uint64_t s = e.stack ? e.stack : 1;
            if (e.side == 1) sideP += s; else sideO += s;
        }
    }
    const double secs = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    std::printf("%s: %llu events -> playerNotes=%llu opponentNotes=%llu (%.1f s)\n",
                path.c_str(), (unsigned long long)events,
                (unsigned long long)sideP, (unsigned long long)sideO, secs);
    rd.close();
    return 0;
}

}  // namespace

extern "C" int raid_cmd(const char* cmd, const char* path, const char* a, const char* b) {
    if (!cmd || !path) return 2;
    const std::string c = cmd;
    const std::string p = path;
    const char* aa = a ? a : "";
    const char* bb = b ? b : "";
    if (c == "info") return cmdInfo(p);
    if (c == "verify") return cmdVerify(p);
    if (c == "window") return cmdWindow(p, aa, bb);
    if (c == "meta") return cmdMeta(p);
    if (c == "patterns") return cmdPatterns(p, aa, bb);
    if (c == "stacksums") return cmdStacksums(p);
    std::printf("unknown command: %s\n", c.c_str());
    return 2;
}

#endif  // __EMSCRIPTEN__
