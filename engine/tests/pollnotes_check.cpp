// Scratch differential check for the notesOnly pump path: drive
// gh_engine_poll_notes across a whole .raid chart, drain the per-side
// pend queues (format-aware element walk — literals and BLOCK/RUN
// descriptors both expand to literal records), and verify per-side stack
// sums match gh_engine_note_total and per-side times are monotonic.
// uid is checked monotonic across timestamp boundaries only: BLOCK
// groups reorder records WITHIN a timestamp (spec §3.1.3).
#include <cstdio>
#include <cstdlib>
#include <vector>
#include <algorithm>
#include "engine_abi.h"
#include "pendwalk.h"

int main(int argc, char** argv) {
    if (argc < 2) { std::printf("usage: pollnotes_check <file.raid>\n"); return 2; }
    char err[512] = {0};
    void* eng = gh_engine_open(argv[1], err, sizeof(err));
    if (!eng) { std::printf("open failed: %s\n", err); return 1; }

    GhEngineInfo info{};
    gh_engine_info(eng, &info);
    double total[3] = {0, 0, 0};
    for (int s = 0; s < 3; ++s) total[s] = gh_engine_note_total(eng, s);
    std::printf("note_total: opp=%.0f player=%.0f gf=%.0f fmt=%d\n",
                total[0], total[1], total[2], gh_engine_pend_format(eng));

    double lastTime[2] = {-1e18, -1e18};
    double lastIdMax[2] = {-1, -1};
    uint64_t recs[2] = {0, 0};
    double stackSum[2] = {0, 0};
    const double lenMs = 400000.0;
    std::vector<double> exp;

    auto drainSide = [&](int side, bool checkOrder) {
        const double* d = gh_engine_pend_data(eng, side);
        const int32_t n = gh_engine_pend_elems(eng, side);
        size_t pos = 0;
        for (int32_t i = 0; i < n; ++i) {
            const double* e = d + pos;
            const double sz = gh_engine_pend_elem_size(e);
            if (sz <= 0.0) { std::printf("FAIL bad elem side%d i%d\n", side, i); exit(1); }
            pos += size_t(sz);
            exp.clear();
            pendwalk::expandElem(e, exp);
            for (size_t k = 0; k + 4 < exp.size(); k += 5) {
                const double t = exp[k], uid = exp[k + 4];
                if (checkOrder) {
                    if (t < lastTime[side] - 1e-6) {
                        std::printf("FAIL side%d time went backwards %.3f < %.3f\n",
                                    side, t, lastTime[side]);
                        exit(1);
                    }
                    if (t > lastTime[side] + 1e-6 && uid <= lastIdMax[side]) {
                        std::printf("FAIL side%d id not increasing %.0f <= %.0f\n",
                                    side, uid, lastIdMax[side]);
                        exit(1);
                    }
                    if (uid > lastIdMax[side]) lastIdMax[side] = uid;
                    lastTime[side] = t;
                }
                stackSum[side] += exp[k + 3];
                ++recs[side];
            }
        }
        gh_engine_pend_consume_elems(eng, side, n);
    };

    for (double now = 0; now <= lenMs; now += 1000.0 / 60.0) {
        gh_engine_poll_notes(eng, now, 2300.0);
        for (int side = 0; side < 2; ++side) drainSide(side, true);
    }
    // flush tail
    for (int k = 0; k < 100; ++k) {
        gh_engine_poll_notes(eng, lenMs + k, 2300.0);
        bool any = false;
        for (int side = 0; side < 2; ++side) {
            if (gh_engine_pend_elems(eng, side)) any = true;
            drainSide(side, false);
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
