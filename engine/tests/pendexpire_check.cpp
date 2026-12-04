// Scratch check for gh_engine_pend_expire: simulate the strumline drain —
// poll_notes, expire the past-due band [songStart, now-HIT_WINDOW), then
// consume everything still queued. Verifies judged stats land in-band,
// expire is idempotent, and judged+delivered stack sums reconcile with
// gh_engine_note_total per side.
#include <cstdio>
#include <cstdlib>
#include <cmath>
#include <vector>
#include "engine_abi.h"
#include "pendwalk.h"

int main(int argc, char** argv) {
    if (argc < 2) { std::printf("usage: pendexpire_check <file.raid>\n"); return 2; }
    char err[512] = {0};
    void* eng = gh_engine_open(argv[1], err, sizeof(err));
    if (!eng) { std::printf("open failed: %s\n", err); return 1; }

    const double songStart = 0.0;
    const double hitWin = 160.0;
    const double songLen = 420000.0;  // covers watermelon (372s)

    double total[2] = {gh_engine_note_total(eng, 0), gh_engine_note_total(eng, 1)};
    std::printf("note_total: opp=%.0f player=%.0f\n", total[0], total[1]);

    double judgedStack[2] = {0, 0}, deliveredStack[2] = {0, 0};
    uint64_t judgedN[2] = {0, 0}, silentN[2] = {0, 0}, delivN[2] = {0, 0};
    bool bandOk = true, headOk = true, idemOk = true;

    for (double now = 0; now <= songLen; now += 1000.0 / 60.0) {
        gh_engine_poll_notes(eng, now, 2300.0);
        for (int side = 0; side < 2; ++side) {
            GhPendExpire e{};
            int32_t j = gh_engine_pend_expire(eng, side, songStart, now - hitWin, &e);
            if (j > 0) {
                // judged band must be [songStart, now-hitWin)
                if (e.firstTimeMs < songStart - 1e-6 || e.lastTimeMs >= now - hitWin + 1e-6) {
                    bandOk = false;
                    std::printf("FAIL band side%d first=%.1f last=%.1f now=%.1f\n",
                                side, e.firstTimeMs, e.lastTimeMs, now);
                }
                judgedStack[side] += e.stackSum;
                judgedN[side] += uint64_t(e.judgedCount);
                silentN[side] += uint64_t(e.silentCount);
            }
            // idempotence: immediate second call must drop nothing
            GhPendExpire e2{};
            int32_t j2 = gh_engine_pend_expire(eng, side, songStart, now - hitWin, &e2);
            if (j2 != 0 || e2.judgedCount != 0) {
                idemOk = false;
                std::printf("FAIL idem side%d j2=%d\n", side, j2);
            }
            // head of remaining queue must be >= hitWindowStart
            const double* d = gh_engine_pend_data(eng, side);
            int32_t n = gh_engine_pend_count(eng, side);
            if (n > 0 && gh_engine_pend_elem_time(d) < now - hitWin - 1e-6) {
                headOk = false;
                std::printf("FAIL head side%d t=%.1f cutoff=%.1f\n",
                            side, gh_engine_pend_elem_time(d), now - hitWin);
            }
            // Deliver only elements whose first-note time <= now-200 — a
            // drain running 200ms behind the hit edge, so the
            // [.., now-160) band expires first. BLOCK is atomic; a RUN
            // straddling the cutoff delivers its tail early (stack
            // accounting still reconciles — nothing is dropped).
            int32_t take = 0;
            size_t pos = 0;
            std::vector<double> exp;
            while (take < n) {
                const double* e = d + pos;
                const double sz = gh_engine_pend_elem_size(e);
                if (sz <= 0.0) break;
                if (gh_engine_pend_elem_time(e) > now - 200.0) break;
                pos += size_t(sz);
                ++take;
                exp.clear();
                pendwalk::expandElem(e, exp);
                for (size_t k = 0; k + 4 < exp.size(); k += 5) {
                    deliveredStack[side] += exp[k + 3];
                    ++delivN[side];
                }
            }
            gh_engine_pend_consume(eng, side, take);
        }
    }
    // flush tail
    for (int k = 0; k < 200; ++k) {
        gh_engine_poll_notes(eng, songLen + k * 1000.0, 2300.0);
        bool any = false;
        for (int side = 0; side < 2; ++side) {
            GhPendExpire e{};
            gh_engine_pend_expire(eng, side, songStart, 1e18, &e);
            judgedStack[side] += e.stackSum;
            judgedN[side] += uint64_t(e.judgedCount);
            const double* d = gh_engine_pend_data(eng, side);
            int32_t n = gh_engine_pend_count(eng, side);
            std::vector<double> exp;
            size_t pos = 0;
            for (int32_t i = 0; i < n; ++i) {
                const double* e = d + pos;
                const double sz = gh_engine_pend_elem_size(e);
                if (sz <= 0.0) break;
                pos += size_t(sz);
                exp.clear();
                pendwalk::expandElem(e, exp);
                for (size_t k = 0; k + 4 < exp.size(); k += 5) {
                    deliveredStack[side] += exp[k + 3];
                    ++delivN[side];
                }
            }
            if (n) any = true;
            gh_engine_pend_consume(eng, side, n);
        }
        if (!any) break;
    }

    std::printf("judged: opp=%llu (stack %.0f) player=%llu (stack %.0f)\n",
                (unsigned long long)judgedN[0], judgedStack[0],
                (unsigned long long)judgedN[1], judgedStack[1]);
    std::printf("delivered: opp=%llu (stack %.0f) player=%llu (stack %.0f)\n",
                (unsigned long long)delivN[0], deliveredStack[0],
                (unsigned long long)delivN[1], deliveredStack[1]);
    std::printf("silent: opp=%llu player=%llu\n",
                (unsigned long long)silentN[0], (unsigned long long)silentN[1]);

    bool ok = bandOk && headOk && idemOk;
    for (int s = 0; s < 2; ++s) {
        double accounted = judgedStack[s] + deliveredStack[s];
        if (std::fabs(accounted - total[s]) > 2.0) {
            std::printf("FAIL side%d accounted %.0f != note_total %.0f\n",
                        s, accounted, total[s]);
            ok = false;
        }
    }
    gh_engine_close(eng);
    std::printf(ok ? "PASS\n" : "FAIL\n");
    return ok ? 0 : 1;
}
