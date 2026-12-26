// Scratch benchmark: drives Reader::rangeWindowPackedNotes over a time
// window in ~17 ms slices (mimicking the pump) and reports wall time.
// Usage: leafbench <file.raid> [startMs] [endMs] [iters]
#include "raid.hpp"
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <vector>
using namespace gh::raid;

int main(int argc, char** argv) {
    if (argc < 2) { std::fprintf(stderr, "usage: %s <file.raid> [startMs] [endMs] [iters]\n", argv[0]); return 2; }
    const double startMs = argc > 2 ? std::atof(argv[2]) : 190000;
    const double endMs = argc > 3 ? std::atof(argv[3]) : 230000;
    const int iters = argc > 4 ? std::atoi(argv[4]) : 1;
    const bool useFmt2 = argc <= 5 || std::atoi(argv[5]) != 0;
    Reader rd;
    std::string err;
    if (!rd.open(argv[1], err)) { std::fprintf(stderr, "open: %s\n", err.c_str()); return 1; }

    PendFmt2 fmt2;
    std::vector<double> out0, out1;
    const int64_t startUs = int64_t(startMs * 1000.0);
    const int64_t endUs = int64_t(endMs * 1000.0);
    const int64_t sliceUs = 17000;

    double best = 1e18, total = 0;
    uint64_t totRecs = 0;
    for (int it = 0; it < iters; ++it) {
        uint64_t minIndex = 0, lastIndex = 0;
        int64_t lastTimeUs = startUs;
        uint64_t stackSum = 0;
        int64_t fedUs = startUs;
        int slices = 0;
        double tRange = 0, tFlush = 0;
        auto t0 = std::chrono::steady_clock::now();
        while (fedUs < endUs) {
            const int64_t sliceEnd = std::min(endUs, fedUs + sliceUs);
            out0.clear(); out1.clear();
            fmt2.beginCall();
            bool completed = true;
            const size_t b0 = out0.size(), b1 = out1.size();
            auto ta = std::chrono::steady_clock::now();
            if (!rd.rangeWindowPackedNotes(fedUs, sliceEnd, out0, out1,
                    SIZE_MAX, SIZE_MAX, minIndex, lastIndex, lastTimeUs,
                    completed, stackSum, useFmt2 ? &fmt2 : nullptr, err)) {
                std::fprintf(stderr, "pump: %s\n", err.c_str());
                return 1;
            }
            auto tb = std::chrono::steady_clock::now();
            if (useFmt2) fmt2.flushAll(out0, out1);
            auto tc = std::chrono::steady_clock::now();
            tRange += std::chrono::duration<double, std::milli>(tb - ta).count();
            tFlush += std::chrono::duration<double, std::milli>(tc - tb).count();
            const size_t emitted =
                (out0.size() - b0) / 5 + (out1.size() - b1) / 5;
            totRecs += emitted;
            if (emitted) minIndex = lastIndex + 1;
            if (!completed) fedUs = lastTimeUs; else fedUs = sliceEnd;
            ++slices;
        }
        const double ms = std::chrono::duration<double, std::milli>(
            std::chrono::steady_clock::now() - t0).count();
        total += ms;
        if (ms < best) best = ms;
        std::printf("iter %d: %.1f ms (%d slices) range=%.1f flush=%.1f\n",
                    it, ms, slices, tRange, tFlush);
    }
    std::printf("best=%.1fms avg=%.1fms recs=%llu\n", best, total / iters,
                (unsigned long long)totRecs);
    uint64_t rdNs = 0, emNs = 0, stNs = 0;
    rd.decodePhaseStats(rdNs, emNs, stNs);
    uint64_t ch = 0, cm = 0, cd = 0, cb = 0;
    rd.cacheStats(ch, cm, cd, cb);
    uint64_t w = 0, r = 0, s = 0, ck = 0;
    rd.missPathStats(w, r, s, ck);
    const EvalStats es = rd.evalStats();
    std::printf("phases: rd=%.0fms em=%.0fms st=%.0fms | leaf=%llu it=%llu skip=%llu "
                "ops=%llu | lcHit=%llu lcMiss=%llu lcFb=%llu\n",
                rdNs / 1e6, emNs / 1e6, stNs / 1e6,
                (unsigned long long)es.leafInstances.load(),
                (unsigned long long)es.repeatsIterated.load(),
                (unsigned long long)es.repeatsSkipped.load(),
                (unsigned long long)es.opsDecoded.load(),
                (unsigned long long)es.leafCacheHits.load(),
                (unsigned long long)es.leafCacheMisses.load(),
                (unsigned long long)es.leafCacheFb.load());
    std::printf("cache: hits=%llu misses=%llu decodes=%llu | missPaths warm=%llu range=%llu slice=%llu chunk=%llu\n",
                (unsigned long long)ch, (unsigned long long)cm,
                (unsigned long long)cd,
                (unsigned long long)w, (unsigned long long)r,
                (unsigned long long)s, (unsigned long long)ck);
    return 0;
}
