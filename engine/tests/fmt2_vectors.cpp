// Golden test vectors from RUN_DESCRIPTOR_ABI.md §12. V1-V4 verify
// element walk helpers + literal expansion; V8 verifies corrupt-tag
// rejection (elem_size == 0). V5/V6/V7/V9 exercise engine emit/expire
// paths covered by fmt2_check's fmt1-vs-fmt2 equivalence run.
#include <cstdio>
#include <cmath>
#include <vector>
#include "engine_abi.h"
#include "pendwalk.h"

namespace {

int fails = 0;

void expectRec(const std::vector<double>& v, size_t k,
               double t, double data, double len, double stack, double uid) {
    const double got[5] = {v[k], v[k + 1], v[k + 2], v[k + 3], v[k + 4]};
    const double want[5] = {t, data, len, stack, uid};
    for (int j = 0; j < 5; ++j) {
        if (got[j] != want[j]) {
            std::printf("FAIL rec k=%zu j=%d got=%.6g want=%.6g\n",
                        k, j, got[j], want[j]);
            ++fails;
            return;
        }
    }
}

void runVec(const char* name, const std::vector<double>& elem,
            const std::vector<double>& want) {
    // element helpers on the raw array
    if (gh_engine_pend_elem_size(elem.data()) != double(elem.size())) {
        std::printf("FAIL %s elem_size=%.0f want=%zu\n", name,
                    gh_engine_pend_elem_size(elem.data()), elem.size());
        ++fails;
    }
    std::vector<double> got;
    pendwalk::expandElem(elem.data(), got);
    if (got.size() != want.size()) {
        std::printf("FAIL %s expanded %zu doubles, want %zu\n",
                    name, got.size(), want.size());
        ++fails;
        return;
    }
    for (size_t k = 0; k < got.size(); k += 5)
        expectRec(got, k, want[k], want[k + 1], want[k + 2],
                  want[k + 3], want[k + 4]);
    if (fails == 0) std::printf("PASS %s\n", name);
}

}  // namespace

int main() {
    // V1 — literals (format-1 equivalence): two separate elements.
    {
        std::vector<double> e1 = {169000.0, 4.0, 0.0, 65535.0, 4824975.0};
        std::vector<double> e2 = {169000.0, 4.0, 0.0, 65535.0, 4824976.0};
        std::vector<double> w = {169000, 4, 0, 65535, 4824975,
                                 169000, 4, 0, 65535, 4824976};
        std::vector<double> got;
        pendwalk::expandElem(e1.data(), got);
        pendwalk::expandElem(e2.data(), got);
        bool ok = got.size() == w.size();
        for (size_t k = 0; ok && k < got.size(); k += 5)
            for (int j = 0; j < 5; ++j) ok = got[k + j] == w[k + j];
        std::printf(ok ? "PASS V1\n" : "FAIL V1\n");
        if (!ok) ++fails;
    }

    // V2 — BLOCK / STACK_CONST / single uid segment
    runVec("V2",
        {-1.0, 169000.0, 1,
         4.0, 0.0, 3,
         1, 65535.0, 0.0, 0,
         1, 0.0, 4824975.0, 1.0},
        {169000, 4, 0, 65535, 4824975,
         169000, 4, 0, 65535, 4824976,
         169000, 4, 0, 65535, 4824977});

    // V3 — BLOCK / STACK_EXC / multi-segment uid
    runVec("V3",
        {-1.0, 169000.0, 1,
         4.0, 0.0, 4,
         3, 65535.0, 0.0, 2,
         1.0, 57762.0,
         3.0, 40465.0,
         2,
         0.0, 100.0, 1.0,
         2.0, 200.0, 1.0},
        {169000, 4, 0, 65535, 100,
         169000, 4, 0, 57762, 101,
         169000, 4, 0, 65535, 200,
         169000, 4, 0, 40465, 201});

    // V4 — RUN arithmetic progression
    runVec("V4",
        {-2.0, 1000.0, 10.0, 5, 0.0, 0.0, 2.0, 0.0, 500.0, 3.0},
        {1000, 0, 0, 2, 500,
         1010, 0, 0, 2, 503,
         1020, 0, 0, 2, 506,
         1030, 0, 0, 2, 509,
         1040, 0, 0, 2, 512});

    // V10 — REPEAT: 3 identical two-group BLOCK bodies at stride 500ms,
    // uidRepStep 6. Repeat r sits at 1000 + r*500 with uids +6r.
    runVec("V10",
        {-3.0, 1000.0, 500.0, 3.0, 6.0, 2.0,
         // group 0: data=4, count=2, CONST stack 65535, uid seg [0,100,1]
         4.0, 0.0, 2.0, 1.0, 65535.0, 0.0, 0.0,
         1.0, 0.0, 100.0, 1.0,
         // group 1: data=2, count=1, CONST stack 3, uid seg [0,200,1]
         2.0, 0.0, 1.0, 1.0, 3.0, 0.0, 0.0,
         1.0, 0.0, 200.0, 1.0},
        {1000, 4, 0, 65535, 100,
         1000, 4, 0, 65535, 101,
         1000, 2, 0, 3, 200,
         1500, 4, 0, 65535, 106,
         1500, 4, 0, 65535, 107,
         1500, 2, 0, 3, 206,
         2000, 4, 0, 65535, 112,
         2000, 4, 0, 65535, 113,
         2000, 2, 0, 3, 212});

    // V8 — corrupt tag: consumer must reject (elem_size == 0)
    {
        std::vector<double> bad = {-9.0, 1.0, 2.0};
        double sz = gh_engine_pend_elem_size(bad.data());
        double tm = gh_engine_pend_elem_time(bad.data());
        // elem_time on corrupt tag reads p[1] — only size is contractual
        if (sz != 0.0) {
            std::printf("FAIL V8 corrupt tag size=%.0f\n", sz);
            ++fails;
        } else std::printf("PASS V8\n");
        (void)tm;
    }

    std::printf(fails == 0 ? "ALL PASS\n" : "FAILURES=%d\n", fails);
    return fails == 0 ? 0 : 1;
}
