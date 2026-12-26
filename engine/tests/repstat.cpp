// Dump REPEAT element stats: R distribution, notes per element, span ms.
#include <cstdio>
#include <cstdlib>
#include <vector>
#include "engine_abi.h"
#include "pendwalk.h"

int main(int argc, char** argv) {
    if (argc < 2) { std::printf("usage: repstat <file.raid> [startMs] [durMs]\n"); return 2; }
    const double startMs = argc > 2 ? std::atof(argv[2]) : 165000.0;
    const double durMs = argc > 3 ? std::atof(argv[3]) : 3000.0;
    char err[512] = {0};
    void* eng = gh_engine_open(argv[1], err, sizeof(err));
    if (!eng) { std::printf("open failed: %s\n", err); return 1; }
    for (double t = 0; t < startMs; t += 500.0) {
        gh_engine_poll_notes(eng, t, t + 2500.0);
        for (int s = 0; s < 2; ++s)
            gh_engine_pend_consume(eng, s, gh_engine_pend_count(eng, s));
    }
    uint64_t reps = 0, blocks = 0, lits = 0;
    uint64_t maxR = 0, maxNotes = 0, totNotes = 0;
    double maxSpan = 0;
    std::vector<double> histR; // R buckets
    for (double now = startMs; now <= startMs + durMs; now += 8.0) {
        gh_engine_poll_notes(eng, now, now + 2500.0);
        for (int side = 0; side < 2; ++side) {
            const double* base = gh_engine_pend_data(eng, side);
            int32_t ne = gh_engine_pend_elems(eng, side);
            size_t pos = 0;
            for (int32_t i = 0; i < ne; ++i) {
                const double* e = base + pos;
                double sz = gh_engine_pend_elem_size(e);
                if (e[0] == -3.0) {
                    ++reps;
                    double R = e[3], dt = e[2];
                    if (R > maxR) maxR = (uint64_t)R;
                    double span = (R - 1) * dt;
                    if (span > maxSpan) maxSpan = span;
                    uint64_t bucket = (uint64_t)R;
                    if (bucket >= histR.size()) histR.resize(bucket + 1, 0);
                    histR[bucket]++;
                    // count notes: walk groups
                    int64_t G = (int64_t)e[5];
                    size_t off = 6;
                    double cnt = 0;
                    for (int64_t g = 0; g < G; ++g) {
                        cnt += e[off + 2];
                        int64_t exc = (int64_t)e[off + 6];
                        size_t segPos = off + 7 + 2 * (size_t)exc;
                        int64_t segs = (int64_t)e[segPos];
                        off = segPos + 1 + 3 * (size_t)segs;
                    }
                    double notes = cnt * R;
                    totNotes += (uint64_t)notes;
                    if (notes > maxNotes) maxNotes = (uint64_t)notes;
                } else if (e[0] == -1.0) ++blocks;
                else if (e[0] >= 0) ++lits;
                pos += (size_t)sz;
            }
            gh_engine_pend_consume_elems(eng, side, ne);
        }
    }
    std::printf("repeats=%llu blocks=%llu lits=%llu\n",
        (unsigned long long)reps, (unsigned long long)blocks,
        (unsigned long long)lits);
    std::printf("maxR=%llu maxNotesPerElem=%llu totExpanded=%llu maxSpanMs=%.1f\n",
        (unsigned long long)maxR, (unsigned long long)maxNotes,
        (unsigned long long)totNotes, maxSpan);
    std::printf("R histogram (nonzero buckets):\n");
    for (size_t i = 0; i < histR.size(); ++i)
        if (histR[i]) std::printf("  R=%zu x%llu\n", i, (unsigned long long)histR[i]);
    gh_engine_close(eng);
    return 0;
}
