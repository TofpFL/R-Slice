// Scratch verification for format-2 pend elements (RUN_DESCRIPTOR_ABI v2).
// Runs two engines over the same chart — one pinned to format 1, one on
// format 2 — and checks per poll:
//   1. every format-2 element expands to exactly the format-1 records
//      (timeMs, data, lengthMs, stack, uid all ==),
//   2. gh_engine_pend_expire returns identical judged/silent stats,
//   3. element walk helpers (pend_elem_time/size) stay in sync.
// Usage: fmt2_check <file.raid> [startMs] [durMs]
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cmath>
#include <vector>
#include "engine_abi.h"

namespace {

// Expand one format-2 element into literal records.
// rec: [timeMs, data, lengthMs, stack, uid]
void expandElem(const double* p, std::vector<double>& out) {
    if (p[0] >= 0.0) {
        for (int i = 0; i < 5; ++i) out.push_back(p[i]);
        return;
    }
    if (p[0] == -2.0) {  // RUN (never emitted; decode anyway)
        const double t0 = p[1], dt = p[2], cnt = p[3];
        const double data = p[4], len = p[5], s0 = p[6], sStep = p[7];
        const double u0 = p[8], uStep = p[9];
        for (int64_t i = 0; i < int64_t(cnt); ++i) {
            out.push_back(t0 + double(i) * dt);
            out.push_back(data);
            out.push_back(len);
            out.push_back(s0 + double(i) * sStep);
            out.push_back(u0 + double(i) * uStep);
        }
        return;
    }
    // BLOCK
    const double t = p[1];
    const int64_t G = int64_t(p[2]);
    size_t off = 3;
    for (int64_t g = 0; g < G; ++g) {
        const double data = p[off], len = p[off + 1], cnt = p[off + 2];
        const int64_t mode = int64_t(p[off + 3]);
        const double s0 = p[off + 4], step = p[off + 5];
        const int64_t exc = int64_t(p[off + 6]);
        const size_t segPos = off + 7 + 2 * size_t(exc);
        const int64_t segs = int64_t(p[segPos]);
        const int64_t n = int64_t(cnt);
        std::vector<double> stacks;
        stacks.resize(size_t(n));
        for (int64_t i = 0; i < n; ++i)
            stacks[size_t(i)] = s0 + double(i) * step;
        for (int64_t k = 0; k < exc; ++k) {
            const double idx = p[off + 7 + 2 * size_t(k)];
            const double val = p[off + 7 + 2 * size_t(k) + 1];
            stacks[size_t(idx)] = val;
        }
        (void)mode;
        // uid segments: find covering segment per record
        for (int64_t i = 0; i < n; ++i) {
            // segments stored as (startIdx, uidAtStart, step) triples
            int64_t j = segs - 1;
            for (int64_t s = 0; s < segs; ++s) {
                const double startIdx = p[segPos + 1 + 3 * size_t(s)];
                if (double(i) >= startIdx &&
                    (s + 1 == segs ||
                     double(i) < p[segPos + 1 + 3 * size_t(s + 1)])) {
                    j = s;
                    break;
                }
            }
            const double uidAt = p[segPos + 1 + 3 * size_t(j) + 1];
            const double useg = p[segPos + 1 + 3 * size_t(j) + 2];
            const double startIdx = p[segPos + 1 + 3 * size_t(j)];
            out.push_back(t);
            out.push_back(data);
            out.push_back(len);
            out.push_back(stacks[size_t(i)]);
            out.push_back(uidAt + (double(i) - startIdx) * useg);
        }
        off = segPos + 1 + 3 * size_t(segs);
    }
}

}  // namespace

int main(int argc, char** argv) {
    if (argc < 2) {
        std::printf("usage: fmt2_check <file.raid> [startMs] [durMs]\n");
        return 2;
    }
    const double startMs = argc > 2 ? std::atof(argv[2]) : 0.0;
    const double durMs = argc > 3 ? std::atof(argv[3]) : 30000.0;
    const double pollMs = 8.0;

    char err[512] = {0};
    void* eng1 = gh_engine_open(argv[1], err, sizeof(err));
    if (!eng1) { std::printf("open1 failed: %s\n", err); return 1; }
    if (gh_engine_set_pend_format(eng1, 1) != 0) {
        std::printf("set format 1 failed\n"); return 1;
    }
    void* eng2 = gh_engine_open(argv[1], err, sizeof(err));
    if (!eng2) { std::printf("open2 failed: %s\n", err); return 1; }
    std::printf("formats: e1=%d e2=%d\n", gh_engine_pend_format(eng1),
                gh_engine_pend_format(eng2));

    // Prime both engines to startMs.
    for (double t = 0; t < startMs; t += 500.0) {
        gh_engine_poll_notes(eng1, t, t + 2500.0);
        gh_engine_poll_notes(eng2, t, t + 2500.0);
        for (int s = 0; s < 2; ++s) {
            gh_engine_pend_consume(eng1, s, gh_engine_pend_count(eng1, s));
            gh_engine_pend_consume(eng2, s, gh_engine_pend_count(eng2, s));
        }
    }

    uint64_t recs1 = 0, elems2 = 0, blocks = 0, literals = 0;
    uint64_t mismatches = 0, expireMism = 0;
    std::vector<double> exp2;   // expanded format-2 records for this poll
    std::vector<double> lit1;   // format-1 records for this poll

    const double endMs = startMs + durMs;
    for (double now = startMs; now <= endMs; now += pollMs) {
        gh_engine_poll_notes(eng1, now, now + 2500.0);
        gh_engine_poll_notes(eng2, now, now + 2500.0);

        for (int side = 0; side < 2; ++side) {
            // format 1: literal records
            const double* p1 = gh_engine_pend_data(eng1, side);
            const int32_t n1 = gh_engine_pend_count(eng1, side);
            lit1.clear();
            for (int32_t i = 0; i < n1; ++i)
                for (int j = 0; j < 5; ++j) lit1.push_back(p1[i * 5 + j]);

            // format 2: walk elements, expand
            const double* p2 = gh_engine_pend_data(eng2, side);
            int32_t ne = gh_engine_pend_elems(eng2, side);
            exp2.clear();
            size_t pos = 0;
            for (int32_t i = 0; i < ne; ++i) {
                const double* e = p2 + pos;
                const double sz = gh_engine_pend_elem_size(e);
                if (e[0] == -1.0) ++blocks; else ++literals;
                expandElem(e, exp2);
                pos += size_t(sz);
                // walk-helper sanity: elem_time must match expansion head
                if (exp2.size() >= 5 &&
                    gh_engine_pend_elem_time(e) != exp2[exp2.size() - 5]) {
                    ++mismatches;
                    std::printf("FAIL elem_time side%d i%d et=%.3f rec=%.3f\n",
                                side, i, gh_engine_pend_elem_time(e),
                                exp2[exp2.size() - 5]);
                }
            }
            elems2 += uint64_t(ne);
            recs1 += uint64_t(n1);

            // Compare expanded vs literal record streams. BLOCK groups
            // reorder records WITHIN a timestamp (spec §3.1.3 — groups
            // emit in ascending data order), so compare per-poll
            // multisets: sort both sides lexicographically first.
            auto sortRecs = [](std::vector<double>& v) {
                const size_t n = v.size() / 5;
                std::vector<size_t> idx(n);
                for (size_t i = 0; i < n; ++i) idx[i] = i;
                std::sort(idx.begin(), idx.end(), [&](size_t a, size_t b) {
                    for (int j = 0; j < 5; ++j) {
                        if (v[a * 5 + j] != v[b * 5 + j])
                            return v[a * 5 + j] < v[b * 5 + j];
                    }
                    return false;
                });
                std::vector<double> tmp;
                tmp.reserve(v.size());
                for (size_t i : idx)
                    for (int j = 0; j < 5; ++j) tmp.push_back(v[i * 5 + j]);
                v.swap(tmp);
            };
            sortRecs(lit1);
            sortRecs(exp2);
            if (exp2.size() / 5 != lit1.size() / 5) {
                ++mismatches;
                std::printf("FAIL count side%d now=%.0f fmt1=%zu fmt2=%zu\n",
                            side, now, lit1.size() / 5, exp2.size() / 5);
            } else {
                for (size_t k = 0; k < lit1.size(); k += 5) {
                    for (int j = 0; j < 5; ++j) {
                        if (lit1[k + j] != exp2[k + j]) {
                            ++mismatches;
                            std::printf("FAIL rec side%d now=%.0f k=%zu "
                                        "j=%d f1=%.6g f2=%.6g\n",
                                        side, now, k / 5, j,
                                        lit1[k + j], exp2[k + j]);
                            k = lit1.size();  // bail this poll
                            break;
                        }
                    }
                }
            }

            // expire equivalence on identical bounds
            GhPendExpire x1{}, x2{};
            const double bound1 = now - 160.0, bound2 = now - 60.0;
            const int32_t j1 = gh_engine_pend_expire(
                eng1, side, 0.0, bound1 > bound2 ? bound1 : bound2, &x1);
            const int32_t j2 = gh_engine_pend_expire(
                eng2, side, 0.0, bound1 > bound2 ? bound1 : bound2, &x2);
            if (j1 != j2 || x1.judgedCount != x2.judgedCount ||
                x1.stackSum != x2.stackSum ||
                x1.silentCount != x2.silentCount) {
                ++expireMism;
                std::printf("FAIL expire side%d now=%.0f j %d/%d "
                            "jc %.0f/%.0f ss %.0f/%.0f sc %.0f/%.0f\n",
                            side, now, j1, j2, x1.judgedCount,
                            x2.judgedCount, x1.stackSum, x2.stackSum,
                            x1.silentCount, x2.silentCount);
            }

            // consume everything remaining on both
            gh_engine_pend_consume(eng1, side, gh_engine_pend_count(eng1, side));
            gh_engine_pend_consume(eng2, side, gh_engine_pend_count(eng2, side));
        }
    }

    // drain tails
    for (int k = 0; k < 400; ++k) {
        gh_engine_poll_notes(eng1, endMs + k, endMs + k + 2500.0);
        gh_engine_poll_notes(eng2, endMs + k, endMs + k + 2500.0);
        bool any = false;
        for (int s = 0; s < 2; ++s) {
            if (gh_engine_pend_count(eng1, s) ||
                gh_engine_pend_count(eng2, s)) any = true;
            gh_engine_pend_consume(eng1, s, gh_engine_pend_count(eng1, s));
            gh_engine_pend_consume(eng2, s, gh_engine_pend_count(eng2, s));
        }
        if (!any) break;
    }

    std::printf("fmt1 records=%llu  fmt2 elements=%llu (blocks=%llu lit=%llu)\n",
                (unsigned long long)recs1, (unsigned long long)elems2,
                (unsigned long long)blocks, (unsigned long long)literals);
    std::printf("mismatches=%llu expireMismatches=%llu\n",
                (unsigned long long)mismatches,
                (unsigned long long)expireMism);
    gh_engine_close(eng1);
    gh_engine_close(eng2);
    const bool ok = mismatches == 0 && expireMism == 0;
    std::printf(ok ? "PASS\n" : "FAIL\n");
    return ok ? 0 : 1;
}
