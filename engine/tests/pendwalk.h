// Shared format-2 pend element walker for scratch checks.
// expandElem decodes one element (literal / BLOCK / RUN) into literal
// 5-double records [timeMs, data, lengthMs, stack, uid] — the same
// expansion the Haxe drain performs (RaidNoteJudge.forEachElementNote).
#pragma once
#include <cstddef>
#include <cstdint>
#include <vector>
#include "engine_abi.h"

namespace pendwalk {

// Shared BLOCK/REPEAT group-section decoder: `G` groups starting at
// `off`, all notes at timestamp `t` with every uid shifted by `uidBias`.
inline void expandBody(const double* p, size_t off, int64_t G,
                       double t, double uidBias,
                       std::vector<double>& out) {
    for (int64_t g = 0; g < G; ++g) {
        const double data = p[off], len = p[off + 1], cnt = p[off + 2];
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
        for (int64_t i = 0; i < n; ++i) {
            int64_t j = 0;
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
            out.push_back(uidAt + (double(i) - startIdx) * useg + uidBias);
        }
        off = segPos + 1 + 3 * size_t(segs);
    }
}

// Expand one format-2 element into literal records.
// rec: [timeMs, data, lengthMs, stack, uid]
inline void expandElem(const double* p, std::vector<double>& out) {
    if (p[0] >= 0.0) {
        for (int i = 0; i < 5; ++i) out.push_back(p[i]);
        return;
    }
    if (p[0] == -2.0) {  // RUN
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
    if (p[0] == -3.0) {  // REPEAT: R BLOCK bodies at stride dt
        const double t0 = p[1], dt = p[2];
        const int64_t R = int64_t(p[3]);
        const double uStep = p[4];
        const int64_t G = int64_t(p[5]);
        for (int64_t r = 0; r < R; ++r)
            expandBody(p, 6, G, t0 + double(r) * dt,
                       double(r) * uStep, out);
        return;
    }
    if (p[0] != -1.0) return;  // corrupt tag — emit nothing
    // BLOCK
    expandBody(p, 3, int64_t(p[2]), p[1], 0.0, out);
}

// Walk `ne` elements starting at `base`, invoking cb(elemPtr, elemIndex)
// and advancing by gh_engine_pend_elem_size. cb returns false to stop.
template <typename F>
inline void walkElems(void* eng, int32_t side, F&& cb) {
    const double* base = gh_engine_pend_data(eng, side);
    const int32_t ne = gh_engine_pend_elems(eng, side);
    size_t pos = 0;
    for (int32_t i = 0; i < ne; ++i) {
        const double* e = base + pos;
        const double sz = gh_engine_pend_elem_size(e);
        if (sz <= 0.0 || !cb(e, i)) return;
        pos += size_t(sz);
    }
}

}  // namespace pendwalk
