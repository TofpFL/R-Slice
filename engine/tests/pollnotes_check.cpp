// Scratch differential check for the notesOnly pump path: drive
// gh_engine_poll_notes across a whole .raid chart, drain the per-side
// pend queues, and verify per-side stack sums match gh_engine_note_total
// and per-side ids/times are monotonic.
#include <cstdio>
#include <cstdlib>
#include <vector>
#include <algorithm>
#include "engine_abi.h"

int main(int argc, char** argv) {
    if (argc < 2) { std::printf("usage: pollnotes_check <file.raid>\n"); return 2; }
    char err[512] = {0};
    void* eng = gh_engine_open(argv[1], err, sizeof(err));
    if (!eng) { std::printf("open failed: %s\n", err); return 1; }

    GhEngineInfo info{};
    gh_engine_info(eng, &info);
    double total[3] = {0, 0, 0};
    for (int s = 0; s < 3; ++s) total[s] = gh_engine_note_total(eng, s);
    std::printf("note_total: opp=%.0f player=%.0f gf=%.0f\n", total[0], total[1], total[2]);

    // 60 Hz polling like the game; horizon 2300 ms like Strumline.
    double lastTime[2] = {-1e18, -1e18};
    double lastId[2] = {-1, -1};
    uint64_t recs[2] = {0, 0};
    double stackSum[2] = {0, 0};
    double lenMs = 0;
    {
        // probe length via poll until no growth — use info? just run 400s max
        lenMs = 400000.0;
    }
    for (double now = 0; now <= lenMs; now += 1000.0 / 60.0) {
        gh_engine_poll_notes(eng, now, 2300.0);
        for (int side = 0; side < 2; ++side) {
            const double* d = gh_engine_pend_data(eng, side);
            int32_t n = gh_engine_pend_count(eng, side);
            for (int32_t i = 0; i < n; ++i) {
                const double* r = d + i * 5;
                if (r[0] < lastTime[side] - 1e-6) {
                    std::printf("FAIL side%d time went backwards %.3f < %.3f\n",
                                side, r[0], lastTime[side]);
                    return 1;
                }
                if (r[4] <= lastId[side]) {
                    std::printf("FAIL side%d id not increasing %.0f <= %.0f\n",
                                side, r[4], lastId[side]);
                    return 1;
                }
                lastTime[side] = r[0];
                lastId[side] = r[4];
                stackSum[side] += r[3];
                ++recs[side];
            }
            gh_engine_pend_consume(eng, side, n);
        }
    }
    // flush tail
    for (int k = 0; k < 100; ++k) {
        gh_engine_poll_notes(eng, lenMs + k, 2300.0);
        bool any = false;
        for (int side = 0; side < 2; ++side) {
            const double* d = gh_engine_pend_data(eng, side);
            int32_t n = gh_engine_pend_count(eng, side);
            for (int32_t i = 0; i < n; ++i) {
                const double* r = d + i * 5;
                stackSum[side] += r[3]; ++recs[side];
            }
            if (n) any = true;
            gh_engine_pend_consume(eng, side, n);
        }
        if (!any) break;
    }
    std::printf("emitted: opp=%llu (stack %.0f) player=%llu (stack %.0f)\n",
                (unsigned long long)recs[0], stackSum[0],
                (unsigned long long)recs[1], stackSum[1]);
    bool ok = true;
    if (std::llabs((long long)(stackSum[0] - total[0])) > 2) {
        std::printf("FAIL opp stack %.0f != note_total %.0f\n", stackSum[0], total[0]); ok = false;
    }
    if (std::llabs((long long)(stackSum[1] - total[1])) > 2) {
        std::printf("FAIL player stack %.0f != note_total %.0f\n", stackSum[1], total[1]); ok = false;
    }
    gh_engine_close(eng);
    std::printf(ok ? "PASS\n" : "FAIL\n");
    return ok ? 0 : 1;
}
