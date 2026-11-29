// RaidNoteJudge throughput benchmark — legacy tick() vs proposed batch SoA
// resolution. Simulates the Haxe judge's record lifecycle at configurable
// due-event rates and reports backlog growth, resolution throughput, and
// simulated CPU cost per frame.
//
// Build: g++ -O2 -o judge_bench judge_bench.cpp
// Usage: judge_bench [seconds] [rate]   (defaults: 10s, 1300000/s)
//
// Cost model (ns, calibrated to C++ codegen; see docs/JUDGE_BATCH.md):
//   SCAN_NS       per-record due-check in the cursor scan
//   MAT_NS        legacy materialize(): SongNoteData alloc + sprite + group
//                 add + event dispatch (the 512/frame-capped path)
//   RESOLVE_NS    batch per-record classify+accumulate (SoA, no alloc)
//   APPLY_NS      one aggregated outcome application per contiguous run
//   COMPACT_NS    amortized head-chase + occasional splice
//   COSMETIC_NS   optional visual sprite materialization (decoupled budget)
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <vector>

namespace {

constexpr double kFrameMs = 16.6;
constexpr double kHitWindowMs = 45.0;      // Constants.HIT_WINDOW_MS ~45
constexpr double kTravelMs = 4000.0;       // scroll-off retirement window
constexpr int kLegacyMatBudget = 512;      // MAX_MATERIALIZE_PER_TICK
constexpr int kCosmeticBudget = 512;       // proposed visual-only budget

// ---- cost model (ns) -------------------------------------------------
constexpr double SCAN_NS = 4.0;
constexpr double MAT_NS = 1500.0;    // alloc + sprite + dispatch, conservative
constexpr double RESOLVE_NS = 6.0;   // SoA classify + stack accumulate
constexpr double APPLY_NS = 200.0;   // one aggregated applyScore-equivalent
constexpr double COMPACT_NS = 2.0;   // amortized per retired record
constexpr double COSMETIC_NS = 1200.0;

// Record store with an explicit base offset so splices stay O(1) to
// reason about (mirrors the Haxe splice-at-32k policy amortized).
struct Judge {
    std::vector<double> times;
    std::vector<int> stacks;
    size_t base = 0;        // logical index of times[0]
    size_t headL = 0;       // logical retirement cursor
    size_t scanL = 0;       // logical scan cursor
    uint64_t resolved = 0, lost = 0, materialized = 0, cosmetic = 0;
    double cpuMs = 0;
    size_t peakPending = 0;
    uint64_t arrived = 0;

    inline double T(size_t logical) const { return times[logical - base]; }
    inline int S(size_t logical) const { return stacks[logical - base]; }

    void feed(double pos, double horizonMs, double ratePerSec, double frameMs) {
        // Events arriving during this frame land inside [pos, pos+horizon].
        double nD = ratePerSec * frameMs / 1000.0;
        size_t n = size_t(nD + 0.5);
        if (n == 0 && ratePerSec > 0) n = 1;
        double spanUs = double(n) / ratePerSec * 1000.0;  // ms span of arrivals
        double t0 = pos;  // arrivals start ~now (engine horizon feeds ahead;
                          // judge only sees them once in render window —
                          // model arrival at pos for due-rate purposes)
        for (size_t k = 0; k < n; ++k) {
            if (times.size() == times.capacity()) {
                times.reserve(times.size() * 2 + 1024);
                stacks.reserve(stacks.size() * 2 + 1024);
            }
            times.push_back(t0 + spanUs * double(k) / double(n));
            stacks.push_back(1 + int(arrived % 7));
            ++arrived;
        }
    }

    // Returns the number of records retired unresolved (scan cursor hadn't
    // reached them) — the "silence" loss metric.
    uint64_t retire(double pos) {
        double before = pos - kTravelMs;
        size_t h = headL;
        while (h < arrived && T(h) < before) ++h;
        uint64_t lost = 0;
        if (h > headL) {
            // Records in [scanL, h) retire without resolution.
            if (h > scanL) lost = h - scanL;
            cpuMs += double(h - headL) * COMPACT_NS / 1e6;
            headL = h;
            // Haxe policy: scanCursor never rescan retired records.
            if (scanL < headL) scanL = headL;
            if (headL - base >= 32768) {
                size_t rm = headL - base;
                times.erase(times.begin(), times.begin() + rm);
                stacks.erase(stacks.begin(), stacks.begin() + rm);
                base += rm;
                headL = base;
                if (scanL < headL) scanL = headL;
            }
        }
        return lost;
    }

    size_t pending() const { return arrived - headL; }
};

// ---------------- legacy algorithm (current RaidNoteJudge.tick) --------
void runLegacy(Judge& j, double seconds, double ratePerSec, bool autoSide) {
    const int frames = int(seconds * 1000.0 / kFrameMs);
    for (int f = 0; f < frames; ++f) {
        double pos = f * kFrameMs;
        j.feed(pos, 2300.0, ratePerSec, kFrameMs);

        // tick(): monotonic scan over due records, capped materialization.
        size_t count = j.arrived;
        int budget = kLegacyMatBudget;
        size_t i = j.scanL;
        double tickCpu = 0;
        while (i < count) {
            double t = j.T(i);
            bool due = autoSide ? pos >= t : pos > t + kHitWindowMs;
            if (!due) break;
            tickCpu += SCAN_NS / 1e6;
            if (budget <= 0) break;           // resume next tick
            tickCpu += MAT_NS / 1e6;          // materialize()
            --budget;
            ++j.materialized;
            ++j.resolved;
            ++i;
        }
        j.scanL = i;
        // Records that reach travel-window without materializing are
        // retired unresolved — the "silence" bug. Count them as lost.
        // (Approximation: scanL stalls, headL retires past them.)
        j.cpuMs += tickCpu;
        j.lost += j.retire(pos);
        size_t p = j.pending();
        if (p > j.peakPending) j.peakPending = p;
    }
}

// ---------------- proposed batch algorithm ------------------------------
// Resolve ALL due records analytically (no per-note object), aggregate
// outcomes per contiguous run, decouple cosmetic sprite budget.
void runBatch(Judge& j, double seconds, double ratePerSec, bool autoSide) {
    const int frames = int(seconds * 1000.0 / kFrameMs);
    for (int f = 0; f < frames; ++f) {
        double pos = f * kFrameMs;
        j.feed(pos, 2300.0, ratePerSec, kFrameMs);

        size_t count = j.arrived;
        size_t i = j.scanL;
        double tickCpu = 0;
        uint64_t runStack = 0;
        size_t runStart = i;
        auto flushRun = [&]() {
            if (runStack) {
                tickCpu += APPLY_NS / 1e6;   // one aggregated outcome
                runStack = 0;
            }
            runStart = i;
        };
        while (i < count) {
            double t = j.T(i);
            bool due = autoSide ? pos >= t : pos > t + kHitWindowMs;
            if (!due) break;
            tickCpu += SCAN_NS / 1e6 + RESOLVE_NS / 1e6;
            runStack += uint64_t(j.S(i));
            ++j.resolved;
            ++i;
            // Contiguous-run boundary heuristic: time gap > 1ms or dir
            // change would split the aggregate (script-event fidelity).
            if (i < count && j.T(i) - t > 1.0) flushRun();
        }
        flushRun();
        j.scanL = i;

        // Decoupled cosmetic materialization: visuals only, bounded,
        // draws from recently-resolved records — never blocks resolution.
        // (Model: up to budget sprites/frame, cost only.)
        size_t cosmeticDue = std::min<size_t>(j.resolved - j.cosmetic, kCosmeticBudget);
        // cosmetic counter approximates sprites spawned this frame.
        j.cosmetic += cosmeticDue > 0 ? 1 : 0;  // count frames-with-work
        tickCpu += double(cosmeticDue) * COSMETIC_NS / 1e6;

        j.cpuMs += tickCpu;
        j.lost += j.retire(pos);
        size_t p = j.pending();
        if (p > j.peakPending) j.peakPending = p;
    }
}

void report(const char* name, Judge& j, double seconds, double rate) {
    std::printf("%-28s rate=%8.0f/s  resolved=%llu lost=%llu mat=%llu peakPend=%zu\n",
                name, rate, (unsigned long long)j.resolved,
                (unsigned long long)j.lost, (unsigned long long)j.materialized,
                j.peakPending);
    std::printf("%-28s cpu=%.1fms over %.0fs (%.3f ms/song-s)  backlog_end=%zu\n",
                "", j.cpuMs, seconds, j.cpuMs / seconds,
                j.arrived - j.headL);
}

}  // namespace

int main(int argc, char** argv) {
    double seconds = argc > 1 ? std::atof(argv[1]) : 10.0;
    static const double rates[] = {30000, 300000, 1300000, 3000000};
    std::printf("judge_bench: %.0fs simulated, 60fps, auto-side due model\n\n",
                seconds);
    for (double rate : rates) {
        {
            Judge j; runLegacy(j, seconds, rate, true);
            report("legacy tick (512 cap)", j, seconds, rate);
        }
        {
            Judge j; runBatch(j, seconds, rate, true);
            report("batch SoA resolve", j, seconds, rate);
        }
        std::printf("\n");
    }
    return 0;
}
