// RAID Engine: .raid binary chart format â€” writer, streaming reader,
// pattern-matching encoder. See raid.hpp for the format overview.
//
// Op encoding inside chunk/pattern payloads (all LEB128 varints, signed
// values zigzagged):
//
//   op 0  literal, absolute (chunk level):
//         u32 count
//         timeUs:   first i64 zigzag, then count-1 u64 deltas (non-decreasing)
//         lengthUs: count x u64
//         pitch:    count x zigzag of pitch+1 (-1 -> 0)
//         lane:     count x u64
//         attr:     count x u64  (side | kind<<1 | flags<<2)
//         type:     count x u64
//         stack:    count x u64
//
//   op 1  literal, relative (pattern level): same columns, but the first
//         relTimeUs is the note's offset from the pattern start (the rest
//         are deltas), pitch is pitchRel (pitch - pattern pitch origin,
//         zigzag; meaningful only when the pattern's hasPitch flag is set)
//         and lane is laneRel (zigzag).
//
//   op 2  pattern instance:
//         u32 patternId, u32 repeatCount,
//         i64 anchorUs         (zigzag; chunk level: absolute timeUs; inside a
//                              pattern: offset from the parent pattern start)
//         i64 pitchOriginDelta (zigzag; added to the current pitch base,
//                              which is 0 at chunk level -> absolute pitch
//                              of the pattern's first note)
//         i64 laneOriginDelta  (zigzag; same for lane)
//         The child pattern repeats repeatCount times, each copy shifted by
//         the child pattern's spanUs.
//
//   op 3  pattern group ("play these tables together"):
//         u32 entryCount (1..4096), then per entry:
//           u32 patternId, u32 repeatCount, i64 anchorUs, i64 pitchDelta,
//           i64 laneDelta   (same meaning as op 2)
//           i64 winLoUs, i64 winHiUs  (zigzag; absolute song microseconds â€”
//                              only events with timeUs in [winLoUs, winHiUs)
//                              are emitted; INT64_MIN/INT64_MAX = unbounded)
//         Every entry expands independently (its own repeats and window)
//         and the results are merged by timeUs, so several pattern tables
//         can sound at once â€” the playlist-overlap case. Entries' windows
//         are absolute, so they stay correct under repeat shifts and
//         nesting.
//
//   op 4  pattern burst (explicit stride):
//         u32 patternId, u32 repeatCount,
//         i64 anchorUs, i64 pitchDelta, i64 laneDelta  (as op 2)
//         i64 strideUs   (zigzag, >= 0)
//         Like op 2, but copy r anchors at anchorUs + r*strideUs instead of
//         r*pattern.spanUs. Used for runs of identical playlist placements
//         (FL clip stacks / back-to-back loops) where the spacing is the
//         clip pitch, not the pattern's content span.
//
//   op 5  affine run (v3+, chunk level only — absolute times):
//         u32 count
//         7 field specs in fixed order: timeUs, lengthUs, pitchW (=pitch+1),
//         lane, attr (side|kind<<1|flags<<2), type, stack. Per field:
//           u8 mode (0 = CONST, 1 = ARITH), zigzag base, and for ARITH a
//           zigzag step; decoded value_k = base + k*step. stack decodes with
//           the literal 0->1 fixup. Fields are range-checked at the AP
//           endpoints (monotone runs) and times must be non-decreasing.
//
// Pattern section payload: u32 count, then per pattern
// {u64 spanUs, u8 flags (bit0 hasPitch), u32 opsLen, ops[opsLen]} where ops
// is a u32 opCount followed by ops, then u32 crc32 of the preceding bytes.
// Chunk payloads are opCount + ops + u64 expandedCount; the chunk index
// entry carries the crc32 of the whole decompressed payload.
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <map>
#include <mutex>
#include <queue>
#include <tuple>
#include <unordered_map>

#if defined(_WIN32)
#include <io.h>
#else
#include <unistd.h>
#endif

#include "miniz.h"
#include "raid.hpp"
#include "raid_chart.hpp"
#include "flp_import.hpp"

namespace gh::raid {

namespace {

// ------------------------------------------------------------ byte I/O ----

struct Buf {
    std::vector<char> b;
    void u8(uint32_t v) { b.push_back(char(v & 0xFF)); }
    void u16(uint32_t v) { u8(v); u8(v >> 8); }
    void u32(uint32_t v) { u16(v); u16(v >> 16); }
    void u64(uint64_t v) { u32(uint32_t(v)); u32(uint32_t(v >> 32)); }
    void i64(int64_t v) { u64(uint64_t(v)); }
    void var(uint64_t v) {
        while (v >= 0x80) { u8(uint32_t(v) | 0x80); v >>= 7; }
        u8(uint32_t(v));
    }
    void zig(int64_t v) { var((uint64_t(v) << 1) ^ uint64_t(v >> 63)); }
    void raw(const void* p, size_t n) {
        const char* c = static_cast<const char*>(p);
        b.insert(b.end(), c, c + n);
    }
    void padTo(size_t n) { while (b.size() < n) b.push_back(0); }
};

struct Cur {
    const char* p = nullptr;
    const char* end = nullptr;
    bool ok = true;
    uint8_t u8() {
        if (p >= end) { ok = false; return 0; }
        return uint8_t(*p++);
    }
    uint16_t u16() { return uint16_t(u8() | (u8() << 8)); }
    uint32_t u32() { return uint32_t(u16()) | (uint32_t(u16()) << 16); }
    uint64_t u64() { return uint64_t(u32()) | (uint64_t(u32()) << 32); }
    int64_t i64() { return int64_t(u64()); }
    uint64_t var() {
        // Fast path: single-byte varint (values < 128) — the common case for
        // time deltas, lengths, attrs, types and stacks in dense charts.
        if (p >= end) { ok = false; return 0; }
        uint8_t c = uint8_t(*p);
        if (!(c & 0x80)) { ++p; return c; }
        uint64_t v = c & 0x7F;
        int s = 7;
        ++p;
        for (;;) {
            if (p >= end) { ok = false; return 0; }
            c = uint8_t(*p++);
            v |= uint64_t(c & 0x7F) << s;
            if (!(c & 0x80)) return v;
            s += 7;
            if (s > 63) { ok = false; return 0; }
        }
    }
    int64_t zig() {
        uint64_t v = var();
        return int64_t((v >> 1) ^ uint64_t(0) - (v & 1));
    }
    bool skip(size_t n) {
        if (size_t(end - p) < n) { ok = false; return false; }
        p += n;
        return true;
    }
};

// ------------------------------------------------------- compression -------

bool deflate(const char* src, size_t n, int level, std::vector<char>& out) {
    mz_ulong cap = mz_compressBound(mz_ulong(n));
    out.resize(cap);
    mz_ulong dst = cap;
    if (mz_compress2(reinterpret_cast<unsigned char*>(out.data()), &dst,
                     reinterpret_cast<const unsigned char*>(src), mz_ulong(n), level) != MZ_OK)
        return false;
    out.resize(dst);
    return true;
}

bool inflate(const char* src, size_t n, size_t rawSize, std::vector<char>& out) {
    out.resize(rawSize);
    mz_ulong dst = mz_ulong(rawSize);
    if (mz_uncompress(reinterpret_cast<unsigned char*>(out.data()), &dst,
                      reinterpret_cast<const unsigned char*>(src), mz_ulong(n)) != MZ_OK ||
        dst != rawSize)
        return false;
    return true;
}

uint32_t crcOf(const void* p, size_t n) {
    return uint32_t(mz_crc32(0, reinterpret_cast<const unsigned char*>(p), n));
}

uint32_t getU32(const unsigned char* p) {
    return uint32_t(p[0]) | (uint32_t(p[1]) << 8) | (uint32_t(p[2]) << 16) | (uint32_t(p[3]) << 24);
}

// ------------------------------------------------------------ op codec ----

constexpr uint8_t kOpLiteralAbs = 0;
constexpr uint8_t kOpLiteralRel = 1;
constexpr uint8_t kOpPattern = 2;
constexpr uint8_t kOpGroup = 3;
constexpr uint8_t kOpBurst = 4;
constexpr uint8_t kOpAffine = 5;
constexpr int kMaxDepth = 8;
// kMaxChunkExpand lives in raid.hpp so the encoder can enforce it too.

void writeAttr(Buf& b, const Event& e) {
    b.var(uint64_t(e.side) | (uint64_t(e.kind) << 1) | (uint64_t(e.flags) << 2));
}

void writeLiteralAbs(Buf& b, const Event* e, size_t n, size_t startIdx) {
    b.u8(kOpLiteralAbs);
    b.u32(uint32_t(n));
    b.zig(e[startIdx].timeUs);
    for (size_t k = 1; k < n; ++k)
        b.var(uint64_t(e[startIdx + k].timeUs - e[startIdx + k - 1].timeUs));
    for (size_t k = 0; k < n; ++k) b.var(e[startIdx + k].lengthUs);
    for (size_t k = 0; k < n; ++k) b.zig(int64_t(e[startIdx + k].pitch) + 1);
    for (size_t k = 0; k < n; ++k) b.var(e[startIdx + k].lane);
    for (size_t k = 0; k < n; ++k) writeAttr(b, e[startIdx + k]);
    for (size_t k = 0; k < n; ++k) b.var(e[startIdx + k].type);
    for (size_t k = 0; k < n; ++k) b.var(e[startIdx + k].stack);
}

// Pattern-local literal: e[0..n) are consecutive events of one pattern run.
// t0/pitch0/lane0 are the run's first event (the pattern's canonical origin).
void writeLiteralRel(Buf& b, const Event* e, size_t n, int64_t t0,
                     int32_t pitch0, int32_t lane0) {
    b.u8(kOpLiteralRel);
    b.u32(uint32_t(n));
    b.var(uint64_t(e[0].timeUs - t0));
    for (size_t k = 1; k < n; ++k)
        b.var(uint64_t(e[k].timeUs - e[k - 1].timeUs));
    for (size_t k = 0; k < n; ++k) b.var(e[k].lengthUs);
    for (size_t k = 0; k < n; ++k) b.zig(int64_t(e[k].pitch) - pitch0);
    for (size_t k = 0; k < n; ++k) b.zig(int64_t(e[k].lane) - lane0);
    for (size_t k = 0; k < n; ++k) writeAttr(b, e[k]);
    for (size_t k = 0; k < n; ++k) b.var(e[k].type);
    for (size_t k = 0; k < n; ++k) b.var(e[k].stack);
}

void writeInst(Buf& b, uint32_t patternId, uint32_t repeatCount, int64_t anchorUs,
               int64_t pitchDelta, int64_t laneDelta) {
    b.u8(kOpPattern);
    b.u32(patternId);
    b.u32(repeatCount);
    b.zig(anchorUs);
    b.zig(pitchDelta);
    b.zig(laneDelta);
}

struct GroupEntry {
    uint32_t patternId = 0, repeatCount = 1;
    int64_t anchorUs = 0, pitchDelta = 0, laneDelta = 0;
    int64_t winLoUs = INT64_MIN, winHiUs = INT64_MAX;
};

void writeGroupOp(Buf& b, const GroupEntry* e, size_t n) {
    b.u8(kOpGroup);
    b.u32(uint32_t(n));
    for (size_t i = 0; i < n; ++i) {
        b.u32(e[i].patternId);
        b.u32(e[i].repeatCount);
        b.zig(e[i].anchorUs);
        b.zig(e[i].pitchDelta);
        b.zig(e[i].laneDelta);
        b.zig(e[i].winLoUs);
        b.zig(e[i].winHiUs);
    }
}

void writeBurst(Buf& b, uint32_t patternId, uint32_t repeatCount, int64_t anchorUs,
                int64_t pitchDelta, int64_t laneDelta, int64_t strideUs) {
    b.u8(kOpBurst);
    b.u32(patternId);
    b.u32(repeatCount);
    b.zig(anchorUs);
    b.zig(pitchDelta);
    b.zig(laneDelta);
    b.zig(strideUs);
}

struct Ctx {
    int64_t timeBase = 0, pitchBase = 0, laneBase = 0;
    // Absolute-time clip for group-op entries: literal events outside
    // [clipLo, clipHi) are dropped during expansion.
    int64_t clipLo = INT64_MIN, clipHi = INT64_MAX;
};

struct LeafCache;  // defined with the compiled-leaf cache below

struct Env {
    const std::vector<char>* blob = nullptr;   // pattern section payload
    const std::vector<PatternRec>* pats = nullptr;
    // patHasInst[i]: pattern i's op stream contains pattern ops (it is not
    // a leaf). Only used by the op-log walker.
    const std::vector<uint8_t>* hasInst = nullptr;
    // patUniform[i]: pattern i's expansion shifts rigidly with the repeat
    // stride — no kOpGroup anywhere in its transitive op closure (group
    // entries clip by absolute time, which does not shift per repeat).
    // Absolute literals are still rejected dynamically via sawAbsLiteral.
    const std::vector<uint8_t>* uniform = nullptr;
    // Decoded-leaf cache for emitLeafCachedC (uniform patterns only).
    LeafCache* leafCache = nullptr;
};
// (blob->size() bounds every PatternRec.off + len)

struct EmitOut {
    std::vector<Event>* out;
    uint64_t produced = 0;
    uint64_t limit = kMaxChunkExpand;
    // Sliced-decode playback window: events outside [qLo,qHi) are not
    // appended, but still count toward `produced` (they occupy output
    // slots). indices, when set, receives each emitted event's position in
    // the chunk's FULL output sequence (== the index range() would assign).
    int64_t qLo = INT64_MIN, qHi = INT64_MAX;
    std::vector<uint64_t>* indices = nullptr;
    uint64_t indexBase = 0;  // added to every emitted index (chunk firstEvent)
    EvalStats* stats = nullptr;  // optional decode-work counters
    // Optional fused sink: when set, emitOne delivers (event, globalIndex)
    // here instead of appending to out/indices — the packed-notes miss path
    // uses it to skip the Event-vector round-trip. Decode errors are fatal
    // to the pump anyway, so partial delivery before a failure is harmless.
    void* sinkCtx = nullptr;
    void (*sink)(void* ctx, const Event& e, uint64_t index) = nullptr;
    // Set when an absolute literal (kOpLiteralAbs) is decoded: those times
    // ignore ctx.timeBase, so they do NOT shift per pattern repeat. The
    // cached-leaf fast path requires uniformly shifting events.
    bool sawAbsLiteral = false;
};

// Appends one event plus its output-sequence index (when requested).
inline void emitOne(EmitOut& eo, const Event& e, uint64_t seqIdx) {
    const uint64_t idx = eo.indexBase + seqIdx;
    if (eo.sink) { eo.sink(eo.sinkCtx, e, idx); return; }
    eo.out->push_back(e);
    if (eo.indices) eo.indices->push_back(idx);
}

// Saturating w - s for window arithmetic on int64 bounds (s is a repeat
// shift, always far below 2^62 in valid files).
inline int64_t satSub(int64_t w, int64_t s) {
    if (s > 0) return w < INT64_MIN + s ? INT64_MIN : w - s;
    if (s < 0) return w > INT64_MAX + s ? INT64_MAX : w - s;
    return w;
}

bool emitOps(Cur& cur, const Env& env, const PatternRec* pat, const Ctx& ctx,
             int depth, EmitOut& eo, std::string& err);

// Adds a non-negative delta to a time base without signed overflow.
bool addTime(int64_t& t, uint64_t d, std::string& err) {
    if (d > uint64_t(INT64_MAX)) { err = "time delta out of range"; return false; }
    if (t >= 0 && d > uint64_t(INT64_MAX - t)) { err = "time overflow"; return false; }
    t += int64_t(d);
    return true;
}

// Fields decoded from varints/zigzags are bounded so accumulated pattern
// transforms cannot overflow int64 even with deep nesting.
constexpr int64_t kFieldBound = int64_t(1) << 40;

// ------------------------------------------------------------ affine ops --
// Op-5 field order on the wire (see the op-5 comment above). pitchW is the
// wire domain pitch+1 (literal ops store the same transform); stack uses
// the decoded (post 0->1 fixup) domain so encoder and decoder agree.
constexpr int kAffFields = 7;
enum AffField : int {
    kAffTime = 0, kAffLen, kAffPitch, kAffLane, kAffAttr, kAffType, kAffStack
};

// One affine run's per-field encoding. Wire modes: 0 = CONST (base only),
// 1 = ARITH (base + k*step), 2 = LITERAL (n varints of wire-domain values,
// carried in the op itself — see readAffineSpec/writeAffineOp). The time
// field may not use mode 2: clip/window resolution stays O(1) arithmetic.
struct AffineSpec {
    int64_t base[kAffFields] = {};
    int64_t step[kAffFields] = {};
    uint8_t mode[kAffFields] = {};      // wire mode per field
    uint32_t litOff[kAffFields] = {};   // decoder: column offset into lit
};

inline int64_t affField(const Event& e, int f) {
    switch (f) {
        case kAffTime:  return e.timeUs;
        case kAffLen:   return e.lengthUs;
        case kAffPitch: return int64_t(e.pitch) + 1;
        case kAffLane:  return e.lane;
        case kAffAttr:  return int64_t(e.side) | (int64_t(e.kind) << 1) |
                               (int64_t(e.flags) << 2);
        case kAffType:  return e.type;
        default:        return e.stack ? e.stack : 1;
    }
}

// Inclusive [lo,hi] endpoint range a field's AP values must stay inside.
// APs are monotone, so checking both endpoints covers every intermediate.
inline bool affRangeOk(int f, int64_t lo, int64_t hi) {
    switch (f) {
        case kAffTime:  return lo >= 0;                    // hi <= INT64_MAX
        case kAffLen:   return lo >= 0 && hi <= 0xFFFFFFFFll;
        case kAffPitch: return lo >= 0 && hi <= 0x10000000ll;
        case kAffLane:  return lo >= 0 && hi <= 255;
        case kAffAttr:  return lo >= 0 && hi <= 0x3FF;
        case kAffType:  return lo >= 0 && hi <= 0xFFFF;
        default:        return lo >= 0 && hi <= 0xFFFF;    // stack
    }
}

// Decoder bound on literal (mode-2) column entries: 7 fields x
// kMaxChunkExpand entries ~= 118 MiB of uint32 — same order as the event
// buffer a maximal literal op already forces (emitLiteral).
constexpr size_t kMaxAffineLitEntries =
    size_t(kAffFields) * size_t(kMaxChunkExpand);

// Reads the 7 field specs of an op-5 payload (count already consumed).
// Mode-2 fields carry n wire-domain varints each; when `lit` is non-null
// they are decoded into it (columns contiguous in field order, s.litOff[f]
// gives each field's first entry) and range-checked, otherwise they are
// consumed and validated but not stored (op-log walk path).
bool readAffineSpec(Cur& cur, AffineSpec& s, uint32_t n,
                    std::vector<uint32_t>* lit, std::string& err) {
    size_t litTotal = 0;
    for (int f = 0; f < kAffFields; ++f) {
        const uint8_t mode = cur.u8();
        if (!cur.ok || mode > 2) {
            err = "bad affine field mode";
            return false;
        }
        if (mode == 2) {
            if (f == kAffTime) { err = "affine time cannot be literal"; return false; }
            s.mode[f] = 2;
            s.litOff[f] = uint32_t(litTotal);
            litTotal += n;
            if (litTotal > kMaxAffineLitEntries) {
                err = "affine literal columns too large";
                return false;
            }
            for (uint32_t k = 0; k < n; ++k) {
                const uint64_t v = cur.var();
                if (!cur.ok) { err = "truncated affine literal column"; return false; }
                if (!affRangeOk(f, int64_t(v), int64_t(v))) {
                    err = "affine literal value out of range";
                    return false;
                }
                if (lit) lit->push_back(uint32_t(v));
            }
            continue;
        }
        s.mode[f] = mode;
        s.base[f] = cur.zig();
        s.step[f] = 0;
        if (mode == 1) s.step[f] = cur.zig();
        if (!cur.ok || s.base[f] < -kFieldBound || s.base[f] > kFieldBound ||
            s.step[f] < -kFieldBound || s.step[f] > kFieldBound) {
            err = "affine field out of range";
            return false;
        }
    }
    return true;
}

// Endpoint validation shared by emitAffine and walkAffine: every field's
// AP must land inside its wire range, and times must be non-decreasing.
// n <= kMaxChunkExpand and |base|,|step| <= kFieldBound keep every product
// below 2^63.
bool validateAffineSpec(const AffineSpec& s, uint32_t n, std::string& err) {
    const int64_t span = int64_t(n - 1);
    for (int f = 0; f < kAffFields; ++f) {
        if (s.mode[f] == 2) continue;  // literal columns checked per value
        const int64_t v0 = s.base[f];
        const int64_t v1 = s.base[f] + span * s.step[f];
        if (f == kAffTime && v1 < v0) { err = "affine time goes backwards"; return false; }
        if (!affRangeOk(f, std::min(v0, v1), std::max(v0, v1))) {
            err = "affine field out of range";
            return false;
        }
    }
    return true;
}

// Encoder-side affine run descriptor: the field spec plus the literal
// (mode-2) columns. `lit` holds each literal field's wire-domain values
// concatenated in field order, every column litStride entries long
// (litStride == the full detected run length, so chunk splits slice
// [offset, offset+n) out of each column).
struct AffineDesc {
    AffineSpec s;
    std::vector<uint32_t> lit;
    uint32_t litStride = 0;
};

// Op-5 affine run covering events [runStart+offset, runStart+offset+n) of
// the detected run described by d (AP bases are re-anchored per piece so
// chunk packing can split runs at room boundaries; literal columns are
// sliced at the same offset).
void writeAffineOp(Buf& b, const AffineDesc& d, uint32_t offset, uint32_t n) {
    b.u8(kOpAffine);
    b.u32(n);
    uint32_t colBase = 0;  // entry offset into d.lit for the next lit field
    for (int f = 0; f < kAffFields; ++f) {
        const uint8_t m = d.s.mode[f];
        if (m == 2) {
            b.u8(2);
            const uint32_t cb = colBase;
            colBase += d.litStride;
            for (uint32_t k = 0; k < n; ++k) b.var(d.lit[cb + offset + k]);
            continue;
        }
        const int64_t base = d.s.base[f] + int64_t(offset) * d.s.step[f];
        if (m == 0) {
            b.u8(0);
            b.zig(base);
        } else {
            b.u8(1);
            b.zig(base);
            b.zig(d.s.step[f]);
        }
    }
}

bool emitLiteral(Cur& cur, bool relative, const PatternRec* pat, const Ctx& ctx,
                 EmitOut& eo, std::string& err) {
    if (!relative) eo.sawAbsLiteral = true;
    uint32_t n = uint32_t(cur.u32());
    if (!cur.ok || n == 0 || n > (1u << 24)) { err = "bad literal count"; return false; }
    // Column decode needs all n events buffered before fields interleave.
    // A thread_local scratch avoids a heap allocation per literal op;
    // decode runs are serialized per thread by the decode semaphore.
    static thread_local std::vector<Event> tmp;
    tmp.resize(n);  // (extra parens: not a function decl)
    // time column
    int64_t t = relative ? ctx.timeBase : 0;
    if (relative) {
        if (!addTime(t, cur.var(), err)) return false;
    } else {
        t = cur.zig();
    }
    if (!cur.ok) { err = "truncated literal"; return false; }
    // Deltas are unsigned, so times are non-decreasing within a literal: one
    // check on the first time bounds the whole run.
    if (t < 0) { err = "negative event time"; return false; }
    tmp[0].timeUs = t;
    for (uint32_t k = 1; k < n; ++k) {
        uint64_t d = cur.var();
        if (!cur.ok) { err = "truncated literal"; return false; }
        if (!addTime(t, d, err)) return false;
        tmp[k].timeUs = t;
    }
    // Group-op windows clip by absolute time; count what survives before
    // spending work on the property columns. Unclipped literals keep all n.
    const bool unclipped = ctx.clipLo == INT64_MIN && ctx.clipHi == INT64_MAX;
    size_t kept = n;
    if (!unclipped) {
        kept = 0;
        for (uint32_t k = 0; k < n; ++k)
            kept += tmp[k].timeUs >= ctx.clipLo && tmp[k].timeUs < ctx.clipHi;
    }
    if (eo.produced + kept > eo.limit) { err = "chunk expands beyond its declared size"; return false; }
    // length column
    for (uint32_t k = 0; k < n; ++k) {
        uint64_t v = cur.var();
        if (!cur.ok || v > 0xFFFFFFFFull) { err = "truncated literal"; return false; }
        tmp[k].lengthUs = uint32_t(v);
    }
    // pitch column
    for (uint32_t k = 0; k < n; ++k) {
        int64_t p = cur.zig();
        if (!cur.ok || p < -kFieldBound || p > kFieldBound) { err = "pitch out of range"; return false; }
        int64_t pv = relative ? (pat && pat->hasPitch ? ctx.pitchBase + p : -1) : p - 1;
        if (pv < -1 || pv > 0x0FFFFFFF) { err = "pitch out of range"; return false; }
        tmp[k].pitch = int32_t(pv);
    }
    // lane column
    for (uint32_t k = 0; k < n; ++k) {
        int64_t l = relative ? cur.zig() : int64_t(cur.var());
        if (!cur.ok || l < -kFieldBound || l > kFieldBound) { err = "lane out of range"; return false; }
        int64_t lane = relative ? ctx.laneBase + l : l;
        if (lane < 0 || lane > 255) { err = "lane out of range"; return false; }
        tmp[k].lane = uint8_t(lane);
    }
    // attr / type / stack columns
    for (uint32_t k = 0; k < n; ++k) {
        uint64_t a = cur.var();
        if (!cur.ok || a > 0x3FF) { err = "bad note attr"; return false; }
        tmp[k].side = uint8_t(a & 1);
        tmp[k].kind = uint8_t((a >> 1) & 1);
        tmp[k].flags = uint8_t((a >> 2) & 0xFF);
    }
    for (uint32_t k = 0; k < n; ++k) {
        uint64_t v = cur.var();
        if (!cur.ok || v > 0xFFFF) { err = "bad note type"; return false; }
        tmp[k].type = uint16_t(v);
    }
    for (uint32_t k = 0; k < n; ++k) {
        uint64_t v = cur.var();
        if (!cur.ok || v > 0xFFFF) { err = "bad note stack"; return false; }
        tmp[k].stack = uint16_t(v);
        if (tmp[k].stack == 0) tmp[k].stack = 1;
    }
    // tmp[0..w) are the format-kept events in output order; w == kept.
    size_t w = n;
    if (!unclipped) {
        w = 0;
        for (uint32_t k = 0; k < n; ++k) {
            if (tmp[k].timeUs < ctx.clipLo || tmp[k].timeUs >= ctx.clipHi) continue;
            tmp[w++] = tmp[k];
        }
    }
    if (!eo.indices && eo.qLo == INT64_MIN && eo.qHi == INT64_MAX) {
        eo.out->insert(eo.out->end(), tmp.begin(), tmp.begin() + w);
    } else {
        // Sliced decode: emit only events inside the playback window, each
        // tagged with its slot in the chunk's full output sequence.
        const uint64_t seqBase = eo.produced;
        for (size_t j = 0; j < w; ++j) {
            const Event& e = tmp[j];
            if (e.timeUs < eo.qLo || e.timeUs >= eo.qHi) continue;
            emitOne(eo, e, seqBase + j);
        }
    }
    eo.produced += kept;
    return true;
}

// floor/ceil division by a positive int64 divisor. Numerators are produced
// by satSub so they cannot overflow; quotients fit int64 and callers clamp
// to the repeat domain anyway.
static inline int64_t floorDiv64(int64_t a, int64_t b) {
    int64_t q = a / b;
    if (a % b < 0) --q;
    return q;
}
static inline int64_t ceilDiv64(int64_t a, int64_t b) {
    int64_t q = a / b;
    if (a % b > 0) ++q;
    return q;
}
// a + 1 saturated at INT64_MAX (used for exclusive range ends).
static inline int64_t satInc(int64_t a) { return a == INT64_MAX ? a : a + 1; }

// Leaf-pattern instance expansion for sliced decode. A leaf pattern's op
// stream contains only literals, so its expansion is a fixed local event
// list: decode it once at the repeat-0 transform, then serve every repeat
// by arithmetic windowing — two binary searches per repeat instead of a
// full op-stream re-expansion. Returns 0 = emitted, 1 = caller should use
// the reference per-repeat loop (pattern too large for scratch or unsorted),
// -1 = hard error (err set).
// Shared tail of the cached-leaf fast path: given a leaf pattern's decoded
// local event list (repeat-0 transform baked in), serve every repeat by
// arithmetic windowing. Used by both the reference decoder (emitLeafCached)
// and the compiled-op decoder (emitLeafCachedC) so the tricky repeat/clip/
// window math has exactly one implementation.
// Returns 0 = emitted, 1 = caller should use the reference per-repeat loop,
// -1 = hard error (err set).
int leafTail(const std::vector<Event>& pat, bool absLit, int64_t unit,
             uint32_t reps, const Ctx& ctx, EmitOut& eo, std::string& err) {
    // Absolute literals do not shift with the repeat stride, so the
    // arithmetic path is only valid for uniformly-relative leaves.
    if (absLit) {
        if (eo.stats) ++eo.stats->leafFbAbs;
        return 1;
    }
    // Binary search below requires sorted local times; the format's output
    // order guarantees it, but a pathological pattern falls back safely.
    for (size_t i = 1; i < pat.size(); ++i)
        if (pat[i].timeUs < pat[i - 1].timeUs) {
            if (eo.stats) ++eo.stats->leafFbUnsorted;
            return 1;
        }
    if (pat.empty()) return 0;  // every repeat keeps 0 events; nothing to do
    auto cmp = [](const Event& e, int64_t v) { return e.timeUs < v; };

    // One repeat's expansion: clip-window kept count, limit check, windowed
    // emission, produced accounting. Identical to the reference loop body.
    auto runRepeat = [&](uint32_t r) -> int {
        const int64_t shift = int64_t(r) * unit;
        // Reference emitLiteral rejects a negative first-event time per
        // repeat; pat.front() is the minimum (sortedness checked above).
        if (pat.front().timeUs + shift < 0) {
            err = "negative event time";
            return -1;
        }
        // Format clip and playback window, shifted into repeat-0 time.
        const int64_t kLo = satSub(ctx.clipLo, shift), kHi = satSub(ctx.clipHi, shift);
        const int64_t qLo = satSub(eo.qLo, shift),   qHi = satSub(eo.qHi, shift);
        auto first = std::lower_bound(pat.begin(), pat.end(), kLo, cmp);
        auto last  = std::lower_bound(pat.begin(), pat.end(), kHi, cmp);
        const uint64_t kept = uint64_t(last - first);
        if (eo.produced + kept > eo.limit) {
            err = "chunk expands beyond its declared size";
            return -1;
        }
        const uint64_t repBase = eo.produced;
        if (kept && qLo < qHi) {
            auto qf = std::lower_bound(first, last, qLo, cmp);
            auto ql = std::lower_bound(first, last, qHi, cmp);
            for (auto it = qf; it != ql; ++it) {
                Event e = *it;
                e.timeUs += shift;
                emitOne(eo, e, repBase + uint64_t(it - first));
            }
        }
        eo.produced += kept;
        return 0;
    };

    // Lazy path: with a positive stride, repeats are evenly spaced, so the
    // repeats that can emit (playback window ∩ clip window) form one
    // contiguous range computable in O(1). Everything outside it either
    // keeps zero events or is bulk-accounted in O(pattern size) — the
    // difference between O(repeats) and O(repeats-in-window) work.
    if (unit > 0 && reps > 0) {
        if (eo.stats) ++eo.stats->leafInstances;
        const int64_t L = int64_t(pat.size());
        // The reference loop runs every repeat through runRepeat, whose
        // first check rejects a negative first-event time. With unit > 0
        // that time is nondecreasing in r, so a negative can only occur at
        // r = 0 (pat.front() already includes the repeat-0 transform).
        if (pat.front().timeUs < 0) {
            err = "negative event time";
            return -1;
        }
        // Repeat r can emit only if [r*unit + front, r*unit + back] meets
        // [qLo, qHi); it can keep clip events only if it meets
        // [clipLo, clipHi). Integer times make t < hi equivalent to
        // t <= hi - 1. Unbounded sides saturate to the repeat domain.
        const int64_t eLo = ceilDiv64(satSub(eo.qLo, pat.back().timeUs), unit);
        const int64_t eHi = satInc(floorDiv64(satSub(satSub(eo.qHi, 1),
                                                       pat.front().timeUs), unit));
        const int64_t cLo = ceilDiv64(satSub(ctx.clipLo, pat.back().timeUs), unit);
        const int64_t cHi = satInc(floorDiv64(satSub(satSub(ctx.clipHi, 1),
                                                       pat.front().timeUs), unit));
        auto clampR = [&](int64_t v) -> int64_t {
            if (v < 0) return 0;
            if (v > int64_t(reps)) return int64_t(reps);
            return v;
        };
        const int64_t rLo = clampR(eLo > cLo ? eLo : cLo);
        int64_t rHi = clampR(eHi < cHi ? eHi : cHi);
        if (rHi < rLo) rHi = rLo;

        // Exact kept(r) summed over repeat range [a,b) in O(L): each
        // pattern event survives the clip window for a contiguous j range.
        auto keptSum = [&](int64_t a, int64_t b) -> uint64_t {
            if (b <= a || L == 0) return 0;
            if (ctx.clipLo == INT64_MIN && ctx.clipHi == INT64_MAX)
                return uint64_t(b - a) * uint64_t(L);
            uint64_t sum = 0;
            for (const Event& e : pat) {
                const int64_t lo = ceilDiv64(satSub(ctx.clipLo, e.timeUs), unit);
                const int64_t hi = ceilDiv64(satSub(ctx.clipHi, e.timeUs), unit);
                const int64_t l = lo > a ? lo : a;
                const int64_t h = hi < b ? hi : b;
                if (h > l) sum += uint64_t(h - l);
            }
            return sum;
        };

        uint64_t skipped = keptSum(0, rLo);
        if (eo.produced + skipped > eo.limit) {
            err = "chunk expands beyond its declared size";
            return -1;
        }
        eo.produced += skipped;
        for (int64_t r = rLo; r < rHi; ++r) {
            if (runRepeat(uint32_t(r)) < 0) return -1;
            if (eo.stats) ++eo.stats->repeatsIterated;
        }
        skipped = keptSum(rHi, reps);
        if (eo.produced + skipped > eo.limit) {
            err = "chunk expands beyond its declared size";
            return -1;
        }
        eo.produced += skipped;
        if (eo.stats) eo.stats->repeatsSkipped += uint64_t(rLo) + uint64_t(reps - rHi);
        return 0;
    }

    // Reference loop: non-positive strides and unbounded edge cases.
    if (eo.stats) { ++eo.stats->leafInstances; ++eo.stats->leafFallbacks; }
    for (uint32_t r = 0; r < reps; ++r) {
        if (runRepeat(r) < 0) return -1;
        if (eo.stats) ++eo.stats->repeatsIterated;
    }
    return 0;
}

int emitLeafCached(const Env& env, const PatternRec& child, int64_t unit,
                   uint32_t reps, int64_t anchor, int64_t pitchDelta,
                   int64_t laneDelta, const Ctx& ctx, int depth,
                   EmitOut& eo, std::string& err) {
    std::vector<Event> pat;
    bool absLit = false;
    {
        EmitOut pe{&pat, 0, kMaxChunkExpand};
        pe.stats = eo.stats;
        Ctx pc{ctx.timeBase + anchor, ctx.pitchBase + pitchDelta,
               ctx.laneBase + laneDelta, INT64_MIN, INT64_MAX};
        Cur cc{env.blob->data() + child.off, env.blob->data() + child.off + child.len};
        if (!emitOps(cc, env, &child, pc, depth + 1, pe, err)) {
            if (err == "chunk expands beyond its declared size") {
                err.clear();
                if (eo.stats) ++eo.stats->leafFbDecode;
                return 1;
            }
            return -1;
        }
        absLit = pe.sawAbsLiteral;
    }
    return leafTail(pat, absLit, unit, reps, ctx, eo, err);
}

// First index k in [0,n) whose affine time t0 + k*d is >= bound (d >= 0 is
// enforced by validateAffineSpec). Equivalent to the count of events with
// timeUs < bound; used to resolve clip/playback windows in O(1).
uint32_t affTimeGE(const AffineSpec& s, uint32_t n, int64_t bound) {
    const int64_t t0 = s.base[kAffTime];
    const int64_t d = s.step[kAffTime];
    if (d == 0) return t0 >= bound ? 0 : n;
    const int64_t diff = satSub(bound, t0);
    const int64_t c = ceilDiv64(diff, d);
    if (c <= 0) return 0;
    if (c >= int64_t(n)) return n;
    return uint32_t(c);
}

// Decodes an op-5 affine run (chunk level only — absolute times, no pattern
// transforms). Window/clip resolution is arithmetic on the time AP, so a
// huge run costs O(emitted) not O(count).
bool emitAffine(Cur& cur, const Ctx& ctx, EmitOut& eo, std::string& err) {
    const uint32_t n = uint32_t(cur.u32());
    if (!cur.ok || n == 0 || n > uint32_t(kMaxChunkExpand)) {
        err = "bad affine count";
        return false;
    }
    AffineSpec s;
    std::vector<uint32_t> lit;
    if (!readAffineSpec(cur, s, n, &lit, err)) return false;
    if (!validateAffineSpec(s, n, err)) return false;
    // Clip-kept events form the contiguous index range [cLo,cHi); the
    // playback window intersects it arithmetically.
    const uint32_t cLo = affTimeGE(s, n, ctx.clipLo);
    const uint32_t cHi = affTimeGE(s, n, ctx.clipHi);
    const uint64_t kept = uint64_t(cHi - cLo);
    if (eo.produced + kept > eo.limit) {
        err = "chunk expands beyond its declared size";
        return false;
    }
    const uint32_t qLo = affTimeGE(s, n, eo.qLo);
    const uint32_t qHi = affTimeGE(s, n, eo.qHi);
    const uint32_t eLo = std::max(cLo, qLo);
    const uint32_t eHi = std::min(cHi, qHi);
    if (eHi <= eLo) { eo.produced += kept; return true; }
    const uint64_t seqBase = eo.produced;
    int64_t val[kAffFields];
    for (int f = 0; f < kAffFields; ++f)
        val[f] = s.mode[f] == 2 ? 0 : s.base[f] + int64_t(eLo) * s.step[f];
    for (uint32_t k = eLo; k < eHi; ++k) {
        Event e;
        for (int f = 0; f < kAffFields; ++f)
            if (s.mode[f] == 2) val[f] = lit[s.litOff[f] + k];
        e.timeUs = val[kAffTime];
        e.lengthUs = uint32_t(val[kAffLen]);
        e.pitch = int32_t(val[kAffPitch] - 1);
        e.lane = uint8_t(val[kAffLane]);
        const int64_t a = val[kAffAttr];
        e.side = uint8_t(a & 1);
        e.kind = uint8_t((a >> 1) & 1);
        e.flags = uint8_t((a >> 2) & 0xFF);
        e.type = uint16_t(val[kAffType]);
        e.stack = uint16_t(val[kAffStack]);
        if (e.stack == 0) e.stack = 1;
        emitOne(eo, e, seqBase + uint64_t(k - cLo));
        for (int f = 0; f < kAffFields; ++f) val[f] += s.step[f];
    }
    eo.produced += kept;
    return true;
}

bool emitOps(Cur& cur, const Env& env, const PatternRec* pat, const Ctx& ctx,
             int depth, EmitOut& eo, std::string& err) {
    if (depth > kMaxDepth) { err = "pattern nesting too deep"; return false; }
    uint32_t opCount = uint32_t(cur.u32());
    if (!cur.ok || opCount > (1u << 22)) { err = "bad op count"; return false; }
    for (uint32_t o = 0; o < opCount; ++o) {
        uint8_t kind = cur.u8();
        if (!cur.ok) { err = "truncated op"; return false; }
        if (eo.stats) ++eo.stats->opsDecoded;
        if (kind == kOpLiteralAbs) {
            if (!emitLiteral(cur, false, nullptr, ctx, eo, err)) return false;
        } else if (kind == kOpLiteralRel) {
            if (!pat) { err = "relative literal outside a pattern"; return false; }
            if (!emitLiteral(cur, true, pat, ctx, eo, err)) return false;
        } else if (kind == kOpAffine) {
            if (pat) { err = "affine op inside pattern"; return false; }
            if (!emitAffine(cur, ctx, eo, err)) return false;
        } else if (kind == kOpPattern) {
            uint32_t pid = uint32_t(cur.u32());
            uint32_t reps = uint32_t(cur.u32());
            int64_t anchor = cur.zig();
            int64_t pitchDelta = cur.zig();
            int64_t laneDelta = cur.zig();
            if (!cur.ok) { err = "truncated pattern op"; return false; }
            if (!env.pats || pid >= env.pats->size()) { err = "bad pattern id"; return false; }
            const PatternRec& child = (*env.pats)[pid];
            if (child.len < 4 || child.off > env.blob->size() ||
                child.len > env.blob->size() - child.off ||
                child.spanUs > (1ull << 50) ||
                (child.spanUs && uint64_t(reps) > (1ull << 50) / child.spanUs) ||
                anchor < -(int64_t(1) << 50) || anchor > (int64_t(1) << 50) ||
                pitchDelta < -kFieldBound || pitchDelta > kFieldBound ||
                laneDelta < -kFieldBound || laneDelta > kFieldBound) {
                err = "pattern transform out of range";
                return false;
            }
            if (reps > eo.limit) { err = "pattern repeat count too large"; return false; }
            bool done = false;
            if (reps && env.uniform && pid < env.uniform->size() &&
                (*env.uniform)[pid]) {
                const int rc = emitLeafCached(env, child, int64_t(child.spanUs),
                                              reps, anchor, pitchDelta, laneDelta,
                                              ctx, depth, eo, err);
                if (rc < 0) return false;
                done = (rc == 0);
            } else if (eo.stats && reps) {
                ++eo.stats->uniformSkip;
            }
            if (!done)
            for (uint32_t r = 0; r < reps; ++r) {
                Ctx sub{ctx.timeBase + anchor + int64_t(r) * int64_t(child.spanUs),
                        ctx.pitchBase + pitchDelta, ctx.laneBase + laneDelta,
                        ctx.clipLo, ctx.clipHi};
                Cur cc{env.blob->data() + child.off, env.blob->data() + child.off + child.len};
                if (!emitOps(cc, env, &child, sub, depth + 1, eo, err)) return false;
            }
        } else if (kind == kOpBurst) {
            uint32_t pid = uint32_t(cur.u32());
            uint32_t reps = uint32_t(cur.u32());
            int64_t anchor = cur.zig();
            int64_t pitchDelta = cur.zig();
            int64_t laneDelta = cur.zig();
            int64_t stride = cur.zig();
            if (!cur.ok) { err = "truncated burst op"; return false; }
            if (!env.pats || pid >= env.pats->size()) { err = "bad pattern id"; return false; }
            const PatternRec& child = (*env.pats)[pid];
            if (child.len < 4 || child.off > env.blob->size() ||
                child.len > env.blob->size() - child.off ||
                child.spanUs > (1ull << 50) ||
                (uint64_t(stride) && uint64_t(reps) > (1ull << 50) / uint64_t(stride)) ||
                stride < 0 || stride > kFieldBound ||
                anchor < -(int64_t(1) << 50) || anchor > (int64_t(1) << 50) ||
                pitchDelta < -kFieldBound || pitchDelta > kFieldBound ||
                laneDelta < -kFieldBound || laneDelta > kFieldBound) {
                err = "pattern transform out of range";
                return false;
            }
            if (reps > eo.limit) { err = "pattern repeat count too large"; return false; }
            bool done = false;
            if (reps && env.uniform && pid < env.uniform->size() &&
                (*env.uniform)[pid]) {
                const int rc = emitLeafCached(env, child, stride, reps,
                                              anchor, pitchDelta, laneDelta,
                                              ctx, depth, eo, err);
                if (rc < 0) return false;
                done = (rc == 0);
            } else if (eo.stats && reps) {
                ++eo.stats->uniformSkip;
            }
            if (!done)
            for (uint32_t r = 0; r < reps; ++r) {
                Ctx sub{ctx.timeBase + anchor + int64_t(r) * stride,
                        ctx.pitchBase + pitchDelta, ctx.laneBase + laneDelta,
                        ctx.clipLo, ctx.clipHi};
                Cur cc{env.blob->data() + child.off, env.blob->data() + child.off + child.len};
                if (!emitOps(cc, env, &child, sub, depth + 1, eo, err)) return false;
            }
        } else if (kind == kOpGroup) {
            uint32_t nEnt = uint32_t(cur.u32());
            if (!cur.ok || nEnt == 0 || nEnt > 4096) { err = "bad group count"; return false; }
            struct GEnt {
                const PatternRec* child;
                uint32_t pid;
                uint32_t reps;
                int64_t anchor, pd, ld, lo, hi;
            };
            std::vector<GEnt> ents;
            ents.reserve(nEnt);
            for (uint32_t i = 0; i < nEnt; ++i) {
                const uint32_t pid = uint32_t(cur.u32());
                const uint32_t reps = uint32_t(cur.u32());
                const int64_t anchor = cur.zig(), pd = cur.zig(), ld = cur.zig();
                const int64_t lo = cur.zig(), hi = cur.zig();
                if (!cur.ok) { err = "truncated group op"; return false; }
                if (!env.pats || pid >= env.pats->size()) { err = "bad pattern id"; return false; }
                const PatternRec& child = (*env.pats)[pid];
                if (child.len < 4 || child.off > env.blob->size() ||
                    child.len > env.blob->size() - child.off ||
                    child.spanUs > (1ull << 50) ||
                    (child.spanUs && uint64_t(reps) > (1ull << 50) / child.spanUs) ||
                    anchor < -(int64_t(1) << 50) || anchor > (int64_t(1) << 50) ||
                    pd < -kFieldBound || pd > kFieldBound ||
                    ld < -kFieldBound || ld > kFieldBound ||
                    lo > hi) {
                    err = "pattern transform out of range";
                    return false;
                }
                if (reps > eo.limit) { err = "pattern repeat count too large"; return false; }
                ents.push_back({&child, pid, reps, anchor, pd, ld, lo, hi});
            }
            // Expand each entry independently (entries may overlap â€” that is
            // the point of the op), then k-way merge the sorted runs into
            // the output. No merged copy: peak memory stays one chunk's
            // worth of events, same as a literal run.
            const uint64_t budget = eo.limit - eo.produced;
            // One contiguous arena + per-entry offset/count instead of a
            // vector per entry; merge via min-heap on (timeUs, part index),
            // which reproduces the old linear scan's tie-break exactly.
            std::vector<Event> arena;
            arena.reserve(size_t(std::min<uint64_t>(budget, uint64_t(1) << 16)));
            std::vector<size_t> partOff(ents.size()), partCnt(ents.size());
            uint64_t total = 0;
            for (size_t i = 0; i < ents.size(); ++i) {
                const GEnt& ge = ents[i];
                const size_t start = arena.size();
                EmitOut sub{&arena, 0, budget};
                sub.stats = eo.stats;
                // Uniform-shift children (no transitive group ops) decode
                // once and skip irrelevant repeats arithmetically; the
                // entry's absolute clip window becomes the ctx clip.
                bool done = false;
                if (ge.reps && env.uniform && ge.pid < env.uniform->size() &&
                    (*env.uniform)[ge.pid]) {
                    Ctx gctx{ctx.timeBase, ctx.pitchBase, ctx.laneBase,
                             ge.lo, ge.hi};
                    const int rc = emitLeafCached(env, *ge.child,
                                                  int64_t(ge.child->spanUs),
                                                  ge.reps, ge.anchor, ge.pd,
                                                  ge.ld, gctx, depth, sub, err);
                    if (rc < 0) return false;
                    done = (rc == 0);
                } else if (sub.stats && ge.reps) {
                    ++sub.stats->uniformSkip;
                }
                if (!done)
                for (uint32_t r = 0; r < ge.reps; ++r) {
                    Ctx sctx{ctx.timeBase + ge.anchor + int64_t(r) * int64_t(ge.child->spanUs),
                             ctx.pitchBase + ge.pd, ctx.laneBase + ge.ld, ge.lo, ge.hi};
                    Cur cc{env.blob->data() + ge.child->off,
                           env.blob->data() + ge.child->off + ge.child->len};
                    if (!emitOps(cc, env, ge.child, sctx, depth + 1, sub, err)) return false;
                }
                partOff[i] = start;
                partCnt[i] = arena.size() - start;
                total += sub.produced;
                if (total > budget) { err = "chunk expands beyond its declared size"; return false; }
            }
            std::priority_queue<std::pair<int64_t, size_t>,
                                std::vector<std::pair<int64_t, size_t>>,
                                std::greater<>> heap;
            for (size_t i = 0; i < ents.size(); ++i)
                if (partCnt[i]) heap.emplace(arena[partOff[i]].timeUs, i);
            std::vector<size_t> pos(ents.size(), 0);
            // gBase: this group's first slot in the chunk's output sequence.
            // Merged events keep reference order; only the playback-window
            // subset is appended, each tagged with its merge rank.
            const uint64_t gBase = eo.produced;
            uint64_t mergePos = 0;
            while (!heap.empty()) {
                const size_t i = heap.top().second;
                heap.pop();
                const size_t k = partOff[i] + pos[i]++;
                const Event& e = arena[k];
                if (e.timeUs >= eo.qLo && e.timeUs < eo.qHi)
                    emitOne(eo, e, gBase + mergePos);
                ++mergePos;
                if (pos[i] < partCnt[i])
                    heap.emplace(arena[partOff[i] + pos[i]].timeUs, i);
            }
            eo.produced += total;
        } else {
            err = "unknown op kind";
            return false;
        }
    }
    return cur.ok;
}

// ------------------------------------------- compiled op cache (Phase D) ---
// Each PatternRec's op stream is parsed ONCE into COp structs with fully
// decoded literal columns, so per-instance expansion skips varint/op-header
// parsing entirely — the dominant cost on instance-dense charts. The
// reference emitOps above remains the semantic reference: any compile-time
// anomaly marks the pattern uncompilable (state 2) and it stays on the
// reference path forever. Compiled patterns still re-run every emit-time
// validation (pid bounds, transform ranges, limit checks) so error behavior
// is identical.
//
// CLitEvent stores transform-READY raw fields: localUs is the event time
// with ctx.timeBase removed (relative literals) or the absolute time
// (absolute literals); pitchRaw/laneRaw are the decoded zigzag/varint values
// before the pitchBase/laneBase transform. Min/max of the raw columns are
// kept per-op so the transformed range checks stay O(1) per instance.
struct CLitEvent {
    int64_t localUs;
    int64_t pitchRaw;
    int64_t laneRaw;
    uint32_t lengthUs;
    uint16_t attr;   // raw attr value (side | kind<<1 | flags<<2)
    uint16_t type;
    uint16_t stack;  // post 0->1 fixup, same as reference decode
};
struct COp {
    uint8_t kind;    // kOpLiteralAbs/Rel/Pattern/Group/Burst
    uint8_t rel;     // literal: 1 = relative
    uint16_t pad;
    uint32_t a, b;   // lit: evOff/evCount | pat/burst: pid/reps | group: gOff/gCount
    int64_t x, y, z, w;      // pat/burst: anchor,pitchDelta,laneDelta[,stride]
    int64_t pLo, pHi, lLo, lHi;  // literal raw pitch/lane min/max
};
struct CGroupEnt {
    uint32_t pid, reps;
    int64_t anchor, pd, ld, lo, hi;
};
struct CPattern {
    uint8_t state = 0;  // 0 uncompiled, 1 ok, 2 bad -> reference path
    std::vector<COp> ops;
    std::vector<CLitEvent> lit;
    std::vector<CGroupEnt> gents;
};
struct CEnv {
    const Env* env = nullptr;
    const std::vector<CPattern>* comp = nullptr;  // indexed by pattern id
};

bool emitOpsC(const CPattern& cp, const CEnv& ce, const PatternRec* pat,
              const Ctx& ctx, int depth, EmitOut& eo, std::string& err);

inline const CPattern* compChild(const CEnv& ce, uint32_t pid) {
    if (!ce.comp || pid >= ce.comp->size()) return nullptr;
    const CPattern& c = (*ce.comp)[pid];
    return c.state == 1 ? &c : nullptr;
}

// Decodes one literal op's columns into cp.lit (appended), filling op's
// event range and raw min/max. Mirrors emitLiteral's decode-time validation
// exactly; any anomaly returns false (pattern stays on reference path).
bool compileLiteral(Cur& cur, bool relative, CPattern& cp, COp& op,
                    std::string& err) {
    uint32_t n = uint32_t(cur.u32());
    if (!cur.ok || n == 0 || n > (1u << 24)) return false;
    op.a = uint32_t(cp.lit.size());
    op.b = n;
    op.rel = relative ? 1 : 0;
    const size_t base = cp.lit.size();
    if (base + n < base || base + n > SIZE_MAX) return false;
    cp.lit.resize(base + n);
    int64_t pLo = INT64_MAX, pHi = INT64_MIN, lLo = INT64_MAX, lHi = INT64_MIN;
    // time column -> localUs (sorted non-decreasing; verified below)
    int64_t t = 0;
    if (relative) {
        if (!addTime(t, cur.var(), err)) return false;
    } else {
        t = cur.zig();
        if (!cur.ok) { err = "truncated literal"; return false; }
        if (t < 0) { err = "negative event time"; return false; }
    }
    if (!cur.ok) { err = "truncated literal"; return false; }
    cp.lit[base].localUs = t;
    for (uint32_t k = 1; k < n; ++k) {
        if (!addTime(t, cur.var(), err)) return false;
        if (!cur.ok) { err = "truncated literal"; return false; }
        cp.lit[base + k].localUs = t;
    }
    for (uint32_t k = 0; k < n; ++k) {
        uint64_t v = cur.var();
        if (!cur.ok || v > 0xFFFFFFFFull) { err = "truncated literal"; return false; }
        cp.lit[base + k].lengthUs = uint32_t(v);
    }
    for (uint32_t k = 0; k < n; ++k) {
        int64_t p = cur.zig();
        if (!cur.ok || p < -kFieldBound || p > kFieldBound) { err = "pitch out of range"; return false; }
        cp.lit[base + k].pitchRaw = p;
        if (p < pLo) pLo = p;
        if (p > pHi) pHi = p;
    }
    for (uint32_t k = 0; k < n; ++k) {
        int64_t l = relative ? cur.zig() : int64_t(cur.var());
        if (!cur.ok || l < -kFieldBound || l > kFieldBound) { err = "lane out of range"; return false; }
        cp.lit[base + k].laneRaw = l;
        if (l < lLo) lLo = l;
        if (l > lHi) lHi = l;
    }
    for (uint32_t k = 0; k < n; ++k) {
        uint64_t a = cur.var();
        if (!cur.ok || a > 0x3FF) { err = "bad note attr"; return false; }
        cp.lit[base + k].attr = uint16_t(a);
    }
    for (uint32_t k = 0; k < n; ++k) {
        uint64_t v = cur.var();
        if (!cur.ok || v > 0xFFFF) { err = "bad note type"; return false; }
        cp.lit[base + k].type = uint16_t(v);
    }
    for (uint32_t k = 0; k < n; ++k) {
        uint64_t v = cur.var();
        if (!cur.ok || v > 0xFFFF) { err = "bad note stack"; return false; }
        cp.lit[base + k].stack = uint16_t(v);
        if (cp.lit[base + k].stack == 0) cp.lit[base + k].stack = 1;
    }
    // Binary-search emission requires sorted local times.
    for (uint32_t k = 1; k < n; ++k)
        if (cp.lit[base + k].localUs < cp.lit[base + k - 1].localUs) return false;
    op.pLo = pLo; op.pHi = pHi; op.lLo = lLo; op.lHi = lHi;
    return true;
}

// Parses opCount + ops from cur into cp.ops/cp.gents/cp.lit. Consumes exactly
// the op bytes; returns false on ANY anomaly — the caller then keeps the
// pattern on the reference emitOps path, so a failed compile can never
// change semantics.
bool compileOps(Cur& cur, CPattern& cp, std::string& err) {
    uint32_t opCount = uint32_t(cur.u32());
    if (!cur.ok || opCount > (1u << 22)) { err = "bad op count"; return false; }
    cp.ops.clear();
    cp.ops.reserve(opCount);
    cp.gents.clear();
    for (uint32_t o = 0; o < opCount; ++o) {
        uint8_t kind = cur.u8();
        if (!cur.ok) { err = "truncated op"; return false; }
        COp op{};
        op.kind = kind;
        if (kind == kOpLiteralAbs || kind == kOpLiteralRel) {
            if (!compileLiteral(cur, kind == kOpLiteralRel, cp, op, err)) return false;
        } else if (kind == kOpPattern || kind == kOpBurst) {
            op.a = uint32_t(cur.u32());
            op.b = uint32_t(cur.u32());
            op.x = cur.zig();
            op.y = cur.zig();
            op.z = cur.zig();
            op.w = (kind == kOpBurst) ? cur.zig() : 0;
            if (!cur.ok) { err = kind == kOpPattern ? "truncated pattern op" : "truncated burst op"; return false; }
        } else if (kind == kOpGroup) {
            uint32_t nEnt = uint32_t(cur.u32());
            if (!cur.ok || nEnt == 0 || nEnt > 4096) { err = "bad group count"; return false; }
            if (cp.gents.size() + nEnt > 0xFFFFFF00u) return false;
            op.a = uint32_t(cp.gents.size());
            op.b = nEnt;
            for (uint32_t i = 0; i < nEnt; ++i) {
                CGroupEnt ge;
                ge.pid = uint32_t(cur.u32());
                ge.reps = uint32_t(cur.u32());
                ge.anchor = cur.zig(); ge.pd = cur.zig(); ge.ld = cur.zig();
                ge.lo = cur.zig(); ge.hi = cur.zig();
                if (!cur.ok) { err = "truncated group op"; return false; }
                cp.gents.push_back(ge);
            }
        } else {
            return false;  // unknown op kind -> reference path reports it
        }
        cp.ops.push_back(op);
    }
    return cur.ok;
}

// Compiled literal emission. localUs space maps to absolute timeUs by
// timeUs = ctx.timeBase + localUs (relative) or timeUs = localUs (absolute);
// clip and playback windows are mapped into localUs space with satSub and
// resolved by binary search — kept events are a contiguous index range
// because localUs is sorted.
bool emitLiteralC(const COp& op, const CLitEvent* evs, const PatternRec* pat,
                  const Ctx& ctx, EmitOut& eo, std::string& err) {
    const uint32_t n = op.b;
    const bool relative = op.rel != 0;
    if (!relative) eo.sawAbsLiteral = true;
    const int64_t tOff = relative ? ctx.timeBase : 0;
    // Decode-time checks the reference performs before counting kept events:
    // first-event negativity and timeBase overflow on the maximum (sorted)
    // local time. Intermediate sums are monotone, so checking the last event
    // covers every partial sum.
    int64_t t0 = tOff;
    if (relative) {
        if (!addTime(t0, uint64_t(evs[0].localUs), err)) return false;
    } else {
        t0 = evs[0].localUs;
        if (t0 < 0) { err = "negative event time"; return false; }
    }
    if (t0 < 0) { err = "negative event time"; return false; }
    if (relative && n > 1) {
        int64_t tMax = ctx.timeBase;
        if (!addTime(tMax, uint64_t(evs[n - 1].localUs), err)) return false;
    }
    // Clip-kept range in localUs space.
    int64_t kLo = INT64_MIN, kHi = INT64_MAX;
    if (ctx.clipLo != INT64_MIN || ctx.clipHi != INT64_MAX) {
        kLo = relative ? satSub(ctx.clipLo, ctx.timeBase) : ctx.clipLo;
        kHi = relative ? satSub(ctx.clipHi, ctx.timeBase) : ctx.clipHi;
    }
    auto byTime = [](const CLitEvent& e, int64_t v) { return e.localUs < v; };
    const CLitEvent* kb = evs, *ke = evs + n;
    const CLitEvent* k0 = std::lower_bound(kb, ke, kLo, byTime);
    const CLitEvent* k1 = std::lower_bound(kb, ke, kHi, byTime);
    const uint64_t kept = uint64_t(k1 - k0);
    if (eo.produced + kept > eo.limit) {
        err = "chunk expands beyond its declared size";
        return false;
    }
    // Transformed pitch/lane range checks — O(1) via compile-time raw
    // min/max. Reference validates every decoded event; the extremes of the
    // transform are attained at the raw extremes, so interval checks are
    // exact. Order matches reference: pitch before lane.
    if (relative) {
        if (pat && pat->hasPitch) {
            const int64_t lo = ctx.pitchBase + op.pLo;
            const int64_t hi = ctx.pitchBase + op.pHi;
            if (lo < -1 || hi > 0x0FFFFFFF) { err = "pitch out of range"; return false; }
        }
        const int64_t lo = ctx.laneBase + op.lLo;
        const int64_t hi = ctx.laneBase + op.lHi;
        if (lo < 0 || hi > 255) { err = "lane out of range"; return false; }
    } else {
        if (op.pLo - 1 < -1 || op.pHi - 1 > 0x0FFFFFFF) { err = "pitch out of range"; return false; }
        if (op.lLo < 0 || op.lHi > 255) { err = "lane out of range"; return false; }
    }
    // Playback window in localUs space, intersected with the kept range.
    int64_t qLo = eo.qLo, qHi = eo.qHi;
    if (relative) { qLo = satSub(qLo, ctx.timeBase); qHi = satSub(qHi, ctx.timeBase); }
    const CLitEvent* e0 = std::max(k0, std::lower_bound(k0, k1, qLo, byTime));
    const CLitEvent* e1 = std::min(k1, std::lower_bound(k0, k1, qHi, byTime));
    const uint64_t seqBase = eo.produced;
    const CLitEvent* it = e0;
    for (uint64_t j = uint64_t(e0 - k0); it != e1; ++it, ++j) {
        const CLitEvent& ev = *it;
        Event e;
        e.timeUs = tOff + ev.localUs;
        e.lengthUs = ev.lengthUs;
        const int64_t pv = relative
            ? (pat && pat->hasPitch ? ctx.pitchBase + ev.pitchRaw : -1)
            : ev.pitchRaw - 1;
        e.pitch = int32_t(pv);
        const int64_t lv = relative ? ctx.laneBase + ev.laneRaw : ev.laneRaw;
        e.lane = uint8_t(lv);
        e.side = uint8_t(ev.attr & 1);
        e.kind = uint8_t((ev.attr >> 1) & 1);
        e.flags = uint8_t((ev.attr >> 2) & 0xFF);
        e.type = ev.type;
        e.stack = ev.stack;
        emitOne(eo, e, seqBase + j);
    }
    eo.produced += kept;
    return true;
}

// ------------------------------------- decoded-leaf cache (emit path) ---
// A uniform leaf pattern's expansion is affine in exactly three per-call
// transforms (ctx.timeBase+anchor, ctx.pitchBase+pitchDelta,
// ctx.laneBase+laneDelta); everything else is fixed by the pattern
// definition. emitLeafCachedC used to re-run the full op decode for every
// instance — millions of times on instance-dense charts. Instead we collect
// each leaf's expansion ONCE into transform-free LeafEv records and let
// leafTailLE apply the transforms arithmetically, exactly like leafTail
// already does for the repeat stride.
//
// LeafEv fields carry only the pattern-INTERNAL transform chain (nested
// instance anchors/repeat shifts and pitch/lane deltas accumulated from 0);
// the top-level instance transform is applied per call. Any collection
// anomaly marks the entry Fallback and the caller runs the legacy decode —
// the cache can only fail to optimize, never change semantics.
struct LeafEv {
    int64_t timeUs;     // internal anchor chain + literal localUs
    int64_t pitchRaw;   // internal pitch chain + raw pitch, or kLeafNoPitch
    int64_t laneRaw;    // internal lane chain + raw lane
    uint32_t lengthUs;
    uint16_t attr;      // raw attr (side | kind<<1 | flags<<2)
    uint16_t type;
    uint16_t stack;     // post 0->1 fixup, same as CLitEvent
};
constexpr int64_t kLeafNoPitch = INT64_MIN;

struct LeafEntry {
    enum State : uint8_t { Good, Fallback } state = Good;
    bool hasPitch = false;          // any event carries a pitch transform
    int64_t pitchMin = 0, pitchMax = 0;   // over non-sentinel pitchRaw
    int64_t laneMin = INT64_MAX, laneMax = INT64_MIN;
    std::vector<LeafEv> evs;
};

struct LeafCache {
    std::mutex mu;
    std::unordered_map<uint32_t, std::shared_ptr<LeafEntry>> map;
    uint64_t bytes = 0;
    static constexpr uint64_t kBudget = uint64_t(1) << 29;  // 512 MiB
};

// Appends the transform-free expansion of one compiled pattern instance
// into ent.evs. aAcc/pAcc/lAcc carry the pattern-internal transform chain
// (nested instance anchors, repeat shifts, pitch/lane deltas); the
// top-level instance transform is NOT included — it varies per call.
// Returns with ent.state == Fallback on any anomaly.
bool collectLeafC(const Env& env, const CEnv& ce,
                  const PatternRec& pat, const CPattern& cp,
                  int64_t aAcc, int64_t pAcc, int64_t lAcc,
                  LeafEntry& ent, uint64_t& produced, int depth,
                  std::unordered_map<uint32_t, std::unique_ptr<CPattern>>& localCp) {
    if (depth > kMaxDepth) { ent.state = LeafEntry::Fallback; return true; }
    for (const COp& op : cp.ops) {
        if (op.kind == kOpLiteralRel) {
            const CLitEvent* ev = cp.lit.data() + op.a;
            const bool hp = pat.hasPitch;
            ent.evs.reserve(ent.evs.size() + op.b);
            for (uint32_t k = 0; k < op.b; ++k) {
                LeafEv d;
                d.timeUs = aAcc + ev[k].localUs;
                d.pitchRaw = hp ? pAcc + ev[k].pitchRaw : kLeafNoPitch;
                d.laneRaw = lAcc + ev[k].laneRaw;
                d.lengthUs = ev[k].lengthUs;
                d.attr = ev[k].attr;
                d.type = ev[k].type;
                d.stack = ev[k].stack;
                ent.evs.push_back(d);
                if (hp) {
                    ent.hasPitch = true;
                    if (d.pitchRaw < ent.pitchMin) ent.pitchMin = d.pitchRaw;
                    if (d.pitchRaw > ent.pitchMax) ent.pitchMax = d.pitchRaw;
                }
                if (d.laneRaw < ent.laneMin) ent.laneMin = d.laneRaw;
                if (d.laneRaw > ent.laneMax) ent.laneMax = d.laneRaw;
            }
            produced += op.b;
            if (produced > kMaxChunkExpand) {
                ent.state = LeafEntry::Fallback;
                return true;
            }
        } else if (op.kind == kOpLiteralAbs) {
            // Absolute columns do not shift with the repeat stride — same
            // rejection the reference decoder applies via sawAbsLiteral.
            ent.state = LeafEntry::Fallback;
            return true;
        } else if (op.kind == kOpPattern || op.kind == kOpBurst) {
            const uint32_t cpid = op.a, reps = op.b;
            if (!env.pats || cpid >= env.pats->size()) {
                ent.state = LeafEntry::Fallback;
                return true;
            }
            const PatternRec& child = (*env.pats)[cpid];
            const CPattern* ccp = compChild(ce, cpid);
            if (!ccp) {
                // Not in the shared compiled cache — compile into a
                // build-local map so collection still works (and stays
                // read-only with respect to cpat_).
                auto it = localCp.find(cpid);
                if (it == localCp.end()) {
                    auto owned = std::make_unique<CPattern>();
                    Cur cc2{env.blob->data() + child.off,
                            env.blob->data() + child.off + child.len};
                    std::string cerr;
                    if (!compileOps(cc2, *owned, cerr)) {
                        ent.state = LeafEntry::Fallback;
                        return true;
                    }
                    ccp = owned.get();
                    localCp.emplace(cpid, std::move(owned));
                } else {
                    ccp = it->second.get();
                }
            }
            const int64_t stride =
                op.kind == kOpBurst ? op.w : int64_t(child.spanUs);
            for (uint32_t r = 0; r < reps; ++r) {
                collectLeafC(env, ce, child, *ccp,
                             aAcc + op.x + int64_t(r) * stride,
                             pAcc + op.y, lAcc + op.z,
                             ent, produced, depth + 1, localCp);
                if (ent.state == LeafEntry::Fallback) return true;
            }
        } else {
            // kOpGroup (and anything unknown): uniform patterns never
            // contain groups, but stay conservative regardless.
            ent.state = LeafEntry::Fallback;
            return true;
        }
    }
    return true;
}

void buildLeafEntry(const Env& env, const CEnv& ce, uint32_t pid,
                    const PatternRec& child, const CPattern& cc,
                    LeafEntry& ent, int depth) {
    std::unordered_map<uint32_t, std::unique_ptr<CPattern>> localCp;
    uint64_t produced = 0;
    collectLeafC(env, ce, child, cc, 0, 0, 0, ent, produced, depth + 1,
                 localCp);
    if (ent.state == LeafEntry::Fallback) return;
    // leafTail binary-searches the event list — require sorted times.
    for (size_t i = 1; i < ent.evs.size(); ++i)
        if (ent.evs[i].timeUs < ent.evs[i - 1].timeUs) {
            ent.state = LeafEntry::Fallback;
            return;
        }
    (void)pid;
}

std::shared_ptr<LeafEntry> leafCacheGet(const Env& env, const CEnv& ce,
                                        uint32_t pid, const PatternRec& child,
                                        const CPattern& cc, int depth,
                                        EvalStats* stats) {
    LeafCache& lc = *env.leafCache;
    {
        std::lock_guard<std::mutex> lk(lc.mu);
        auto it = lc.map.find(pid);
        if (it != lc.map.end()) {
            if (stats) ++stats->leafCacheHits;
            return it->second;
        }
    }
    if (stats) ++stats->leafCacheMisses;
    auto ent = std::make_shared<LeafEntry>();
    buildLeafEntry(env, ce, pid, child, cc, *ent, depth);
    if (stats && ent->state == LeafEntry::Fallback) ++stats->leafCacheFb;
    const size_t bytes = sizeof(LeafEntry) + ent->evs.size() * sizeof(LeafEv);
    {
        std::lock_guard<std::mutex> lk(lc.mu);
        auto it = lc.map.find(pid);
        if (it != lc.map.end()) return it->second;  // raced insert
        if (lc.bytes + bytes <= LeafCache::kBudget) {
            lc.map.emplace(pid, ent);
            lc.bytes += bytes;
        }
    }
    return ent;
}

// leafTail variant over a cached transform-free LeafEntry. baseUs /
// pitchAdd / laneAdd are the per-call transforms (ctx.timeBase+anchor,
// ctx.pitchBase+pitchDelta, ctx.laneBase+laneDelta). Entry times compare in
// local space, so each repeat's window bounds shift by effBase =
// baseUs + r*unit — the same arithmetic leafTail applies to pat.timeUs.
int leafTailLE(const LeafEntry& le, int64_t unit, uint32_t reps,
               int64_t baseUs, int64_t pitchAdd, int64_t laneAdd,
               const Ctx& ctx, EmitOut& eo, std::string& err) {
    const std::vector<LeafEv>& pat = le.evs;
    if (eo.stats) ++eo.stats->leafInstances;
    if (pat.empty()) return 0;
    // Per-call transform validation — the bounds emitLiteralC checks per
    // instance, evaluated once via the entry's raw min/max. Order mirrors
    // the reference: negative time, overflow, pitch, lane.
    if (baseUs + pat.front().timeUs < 0) {
        err = "negative event time";
        return -1;
    }
    if (baseUs > 0 && pat.back().timeUs > INT64_MAX - baseUs) {
        err = "time overflow";
        return -1;
    }
    if (le.hasPitch &&
        (pitchAdd + le.pitchMin < -1 || pitchAdd + le.pitchMax > 0x0FFFFFFF)) {
        err = "pitch out of range";
        return -1;
    }
    if (laneAdd + le.laneMin < 0 || laneAdd + le.laneMax > 255) {
        err = "lane out of range";
        return -1;
    }
    auto cmp = [](const LeafEv& e, int64_t v) { return e.timeUs < v; };

    auto runRepeat = [&](uint32_t r) -> int {
        const int64_t shift = int64_t(r) * unit;
        const int64_t effBase = baseUs + shift;
        if (pat.front().timeUs + effBase < 0) {
            err = "negative event time";
            return -1;
        }
        const int64_t kLo = satSub(ctx.clipLo, effBase);
        const int64_t kHi = satSub(ctx.clipHi, effBase);
        const int64_t qLo = satSub(eo.qLo, effBase);
        const int64_t qHi = satSub(eo.qHi, effBase);
        auto first = std::lower_bound(pat.begin(), pat.end(), kLo, cmp);
        auto last  = std::lower_bound(pat.begin(), pat.end(), kHi, cmp);
        const uint64_t kept = uint64_t(last - first);
        if (eo.produced + kept > eo.limit) {
            err = "chunk expands beyond its declared size";
            return -1;
        }
        const uint64_t repBase = eo.produced;
        if (kept && qLo < qHi) {
            auto qf = std::lower_bound(first, last, qLo, cmp);
            auto ql = std::lower_bound(first, last, qHi, cmp);
            for (auto it = qf; it != ql; ++it) {
                const LeafEv& ev = *it;
                Event e;
                e.timeUs = ev.timeUs + effBase;
                e.lengthUs = ev.lengthUs;
                e.pitch = ev.pitchRaw == kLeafNoPitch
                    ? -1 : int32_t(pitchAdd + ev.pitchRaw);
                e.lane = uint8_t(laneAdd + ev.laneRaw);
                e.side = uint8_t(ev.attr & 1);
                e.kind = uint8_t((ev.attr >> 1) & 1);
                e.flags = uint8_t((ev.attr >> 2) & 0xFF);
                e.type = ev.type;
                e.stack = ev.stack;
                emitOne(eo, e, repBase + uint64_t(it - first));
            }
        }
        eo.produced += kept;
        return 0;
    };

    if (unit > 0 && reps > 0) {
        const int64_t L = int64_t(pat.size());
        const int64_t effFront = baseUs + pat.front().timeUs;
        const int64_t effBack  = baseUs + pat.back().timeUs;
        const int64_t eLo = ceilDiv64(satSub(eo.qLo, effBack), unit);
        const int64_t eHi = satInc(floorDiv64(satSub(satSub(eo.qHi, 1),
                                                       effFront), unit));
        const int64_t cLo = ceilDiv64(satSub(ctx.clipLo, effBack), unit);
        const int64_t cHi = satInc(floorDiv64(satSub(satSub(ctx.clipHi, 1),
                                                       effFront), unit));
        auto clampR = [&](int64_t v) -> int64_t {
            if (v < 0) return 0;
            if (v > int64_t(reps)) return int64_t(reps);
            return v;
        };
        const int64_t rLo = clampR(eLo > cLo ? eLo : cLo);
        int64_t rHi = clampR(eHi < cHi ? eHi : cHi);
        if (rHi < rLo) rHi = rLo;

        auto keptSum = [&](int64_t a, int64_t b) -> uint64_t {
            if (b <= a || L == 0) return 0;
            if (ctx.clipLo == INT64_MIN && ctx.clipHi == INT64_MAX)
                return uint64_t(b - a) * uint64_t(L);
            uint64_t sum = 0;
            for (const LeafEv& ev : pat) {
                const int64_t effT = baseUs + ev.timeUs;
                const int64_t lo = ceilDiv64(satSub(ctx.clipLo, effT), unit);
                const int64_t hi = ceilDiv64(satSub(ctx.clipHi, effT), unit);
                const int64_t l = lo > a ? lo : a;
                const int64_t h = hi < b ? hi : b;
                if (h > l) sum += uint64_t(h - l);
            }
            return sum;
        };

        uint64_t skipped = keptSum(0, rLo);
        if (eo.produced + skipped > eo.limit) {
            err = "chunk expands beyond its declared size";
            return -1;
        }
        eo.produced += skipped;
        for (int64_t r = rLo; r < rHi; ++r) {
            if (runRepeat(uint32_t(r)) < 0) return -1;
            if (eo.stats) ++eo.stats->repeatsIterated;
        }
        skipped = keptSum(rHi, reps);
        if (eo.produced + skipped > eo.limit) {
            err = "chunk expands beyond its declared size";
            return -1;
        }
        eo.produced += skipped;
        if (eo.stats) eo.stats->repeatsSkipped += uint64_t(rLo) + uint64_t(reps - rHi);
        return 0;
    }

    for (uint32_t r = 0; r < reps; ++r) {
        if (runRepeat(r) < 0) return -1;
        if (eo.stats) ++eo.stats->repeatsIterated;
    }
    return 0;
}

// Compiled leaf fast path: identical contract to emitLeafCached, but the
// child's ops come from the compiled cache instead of re-parsing the blob.
int emitLeafCachedC(const CEnv& ce, uint32_t pid, const PatternRec& child,
                    const CPattern& cc, int64_t unit, uint32_t reps,
                    int64_t anchor, int64_t pitchDelta, int64_t laneDelta,
                    const Ctx& ctx, int depth, EmitOut& eo, std::string& err) {
    static const bool noLeafCache = [] {
        const char* s = ::getenv("RAID_NO_LEAF_CACHE");
        return s && s[0] == '1';
    }();
    if (ce.env->leafCache && !noLeafCache) {
        std::shared_ptr<LeafEntry> ent =
            leafCacheGet(*ce.env, ce, pid, child, cc, depth, eo.stats);
        if (ent->state == LeafEntry::Good) {
            return leafTailLE(*ent, unit, reps,
                              ctx.timeBase + anchor,
                              ctx.pitchBase + pitchDelta,
                              ctx.laneBase + laneDelta,
                              ctx, eo, err);
        }
        // Fallback entries take the legacy decode below — identical
        // semantics, just without the cache win.
    }
    std::vector<Event> pat;
    bool absLit = false;
    {
        EmitOut pe{&pat, 0, kMaxChunkExpand};
        pe.stats = eo.stats;
        Ctx pc{ctx.timeBase + anchor, ctx.pitchBase + pitchDelta,
               ctx.laneBase + laneDelta, INT64_MIN, INT64_MAX};
        if (!emitOpsC(cc, ce, &child, pc, depth + 1, pe, err)) {
            if (err == "chunk expands beyond its declared size") {
                err.clear();
                if (eo.stats) ++eo.stats->leafFbDecode;
                return 1;
            }
            return -1;
        }
        absLit = pe.sawAbsLiteral;
    }
    return leafTail(pat, absLit, unit, reps, ctx, eo, err);
}

// Dispatches one child-pattern instance to the compiled path when available,
// else the reference byte parser. pat is the child's own PatternRec (needed
// for relative-literal hasPitch).
bool emitChildOps(const CEnv& ce, const PatternRec& child, const CPattern* cc,
                  const Ctx& ctx, int depth, EmitOut& eo, std::string& err) {
    if (cc) return emitOpsC(*cc, ce, &child, ctx, depth, eo, err);
    Cur c{ce.env->blob->data() + child.off,
          ce.env->blob->data() + child.off + child.len};
    return emitOps(c, *ce.env, &child, ctx, depth, eo, err);
}

// Attempts the cached-leaf fast path for one child instance (compiled
// variant). Returns 0 when the leaf path emitted, 1 when the caller must run
// the per-repeat loop, -1 on hard error. pid drives the uniform check.
int tryLeafC(const CEnv& ce, uint32_t pid, const PatternRec& child,
             const CPattern* cc, int64_t unit, uint32_t reps, int64_t anchor,
             int64_t pitchDelta, int64_t laneDelta, const Ctx& ctx, int depth,
             EmitOut& eo, std::string& err) {
    if (!reps || !ce.env->uniform || pid >= ce.env->uniform->size() ||
        !(*ce.env->uniform)[pid]) {
        if (eo.stats && reps) ++eo.stats->uniformSkip;
        return 1;
    }
    const int rc = cc
        ? emitLeafCachedC(ce, pid, child, *cc, unit, reps, anchor, pitchDelta,
                          laneDelta, ctx, depth, eo, err)
        : emitLeafCached(*ce.env, child, unit, reps, anchor, pitchDelta,
                         laneDelta, ctx, depth, eo, err);
    if (rc < 0) return -1;
    return rc == 0 ? 0 : 1;
}

// Validates a child reference + transform with the reference emitOps
// parse-time checks, in the same order and with the same error strings.
bool checkChildRef(const Env& env, uint32_t pid, uint32_t reps, int64_t anchor,
                   int64_t pitchDelta, int64_t laneDelta, int64_t stride,
                   bool isBurst, uint64_t limit, std::string& err) {
    if (!env.pats || pid >= env.pats->size()) { err = "bad pattern id"; return false; }
    const PatternRec& child = (*env.pats)[pid];
    const uint64_t span = child.spanUs;
    const bool spanBad = child.len < 4 || child.off > env.blob->size() ||
        child.len > env.blob->size() - child.off || span > (1ull << 50) ||
        (!isBurst && span && uint64_t(reps) > (1ull << 50) / span) ||
        anchor < -(int64_t(1) << 50) || anchor > (int64_t(1) << 50) ||
        pitchDelta < -kFieldBound || pitchDelta > kFieldBound ||
        laneDelta < -kFieldBound || laneDelta > kFieldBound;
    const bool burstBad = isBurst &&
        ((uint64_t(stride) && uint64_t(reps) > (1ull << 50) / uint64_t(stride)) ||
         stride < 0 || stride > kFieldBound);
    if (spanBad || burstBad) { err = "pattern transform out of range"; return false; }
    if (reps > limit) { err = "pattern repeat count too large"; return false; }
    return true;
}

bool emitOpsC(const CPattern& cp, const CEnv& ce, const PatternRec* pat,
              const Ctx& ctx, int depth, EmitOut& eo, std::string& err) {
    if (depth > kMaxDepth) { err = "pattern nesting too deep"; return false; }
    for (const COp& op : cp.ops) {
        if (eo.stats) ++eo.stats->opsDecoded;
        if (op.kind == kOpLiteralAbs) {
            if (!emitLiteralC(op, cp.lit.data() + op.a, nullptr, ctx, eo, err))
                return false;
        } else if (op.kind == kOpLiteralRel) {
            if (!pat) { err = "relative literal outside a pattern"; return false; }
            if (!emitLiteralC(op, cp.lit.data() + op.a, pat, ctx, eo, err))
                return false;
        } else if (op.kind == kOpPattern || op.kind == kOpBurst) {
            const bool isBurst = op.kind == kOpBurst;
            const uint32_t pid = op.a, reps = op.b;
            const int64_t anchor = op.x, pitchDelta = op.y, laneDelta = op.z;
            const int64_t stride = isBurst ? op.w : 0;
            if (!checkChildRef(*ce.env, pid, reps, anchor, pitchDelta, laneDelta,
                               stride, isBurst, eo.limit, err))
                return false;
            const PatternRec& child = (*ce.env->pats)[pid];
            const CPattern* cc = compChild(ce, pid);
            const int64_t unit = isBurst ? stride : int64_t(child.spanUs);
            const int tr = tryLeafC(ce, pid, child, cc, unit, reps, anchor,
                                    pitchDelta, laneDelta, ctx, depth, eo, err);
            if (tr < 0) return false;
            if (tr == 1)
            for (uint32_t r = 0; r < reps; ++r) {
                Ctx sub{ctx.timeBase + anchor + int64_t(r) * unit,
                        ctx.pitchBase + pitchDelta, ctx.laneBase + laneDelta,
                        ctx.clipLo, ctx.clipHi};
                if (!emitChildOps(ce, child, cc, sub, depth + 1, eo, err))
                    return false;
            }
        } else if (op.kind == kOpGroup) {
            const CGroupEnt* gents = cp.gents.data() + op.a;
            const uint32_t nEnt = op.b;
            struct GE {
                const PatternRec* child;
                const CPattern* cc;
                uint32_t pid, reps;
                int64_t anchor, pd, ld, lo, hi;
            };
            std::vector<GE> ents;
            ents.reserve(nEnt);
            for (uint32_t i = 0; i < nEnt; ++i) {
                const CGroupEnt& ge = gents[i];
                if (!ce.env->pats || ge.pid >= ce.env->pats->size()) {
                    err = "bad pattern id"; return false;
                }
                const PatternRec& child = (*ce.env->pats)[ge.pid];
                if (child.len < 4 || child.off > ce.env->blob->size() ||
                    child.len > ce.env->blob->size() - child.off ||
                    child.spanUs > (1ull << 50) ||
                    (child.spanUs && uint64_t(ge.reps) > (1ull << 50) / child.spanUs) ||
                    ge.anchor < -(int64_t(1) << 50) || ge.anchor > (int64_t(1) << 50) ||
                    ge.pd < -kFieldBound || ge.pd > kFieldBound ||
                    ge.ld < -kFieldBound || ge.ld > kFieldBound ||
                    ge.lo > ge.hi) {
                    err = "pattern transform out of range"; return false;
                }
                if (ge.reps > eo.limit) {
                    err = "pattern repeat count too large"; return false;
                }
                ents.push_back({&child, compChild(ce, ge.pid), ge.pid, ge.reps,
                                ge.anchor, ge.pd, ge.ld, ge.lo, ge.hi});
            }
            const uint64_t budget = eo.limit - eo.produced;
            std::vector<Event> arena;
            arena.reserve(size_t(std::min<uint64_t>(budget, uint64_t(1) << 16)));
            std::vector<size_t> partOff(ents.size()), partCnt(ents.size());
            uint64_t total = 0;
            for (size_t i = 0; i < ents.size(); ++i) {
                const GE& ge = ents[i];
                const size_t start = arena.size();
                EmitOut sub{&arena, 0, budget};
                sub.stats = eo.stats;
                Ctx gctx{ctx.timeBase, ctx.pitchBase, ctx.laneBase, ge.lo, ge.hi};
                const int tr = tryLeafC(ce, ge.pid, *ge.child, ge.cc,
                                        int64_t(ge.child->spanUs), ge.reps,
                                        ge.anchor, ge.pd, ge.ld, gctx, depth,
                                        sub, err);
                if (tr < 0) return false;
                if (tr == 1)
                for (uint32_t r = 0; r < ge.reps; ++r) {
                    Ctx sctx{ctx.timeBase + ge.anchor + int64_t(r) * int64_t(ge.child->spanUs),
                             ctx.pitchBase + ge.pd, ctx.laneBase + ge.ld,
                             ge.lo, ge.hi};
                    if (!emitChildOps(ce, *ge.child, ge.cc, sctx, depth + 1, sub, err))
                        return false;
                }
                partOff[i] = start;
                partCnt[i] = arena.size() - start;
                total += sub.produced;
                if (total > budget) {
                    err = "chunk expands beyond its declared size";
                    return false;
                }
            }
            std::priority_queue<std::pair<int64_t, size_t>,
                                std::vector<std::pair<int64_t, size_t>>,
                                std::greater<>> heap;
            for (size_t i = 0; i < ents.size(); ++i)
                if (partCnt[i]) heap.emplace(arena[partOff[i]].timeUs, i);
            std::vector<size_t> pos(ents.size(), 0);
            const uint64_t gBase = eo.produced;
            uint64_t mergePos = 0;
            while (!heap.empty()) {
                const size_t i = heap.top().second;
                heap.pop();
                const size_t k = partOff[i] + pos[i]++;
                const Event& e = arena[k];
                if (e.timeUs >= eo.qLo && e.timeUs < eo.qHi)
                    emitOne(eo, e, gBase + mergePos);
                ++mergePos;
                if (pos[i] < partCnt[i])
                    heap.emplace(arena[partOff[i] + pos[i]].timeUs, i);
            }
            eo.produced += total;
        } else {
            err = "unknown op kind";
            return false;
        }
    }
    return true;
}

// -------------------------------------------------- op-log walker ---------
// Mirrors emitOps but records segments instead of events. Only LEAF ops
// produce segments: literal runs always, pattern instances only when the
// pattern's own op stream contains no further pattern ops. Patterns that
// merely wrap other patterns are traversed (per repeat, with the same
// time/pitch/lane transforms emitOps applies) but not logged, so the
// resulting segment stream is a flat "what is sounding" timeline.

// Skips the fixed fields of a pattern-instance op (op 2 or 4): both are
// u32 patternId + u32 repeatCount + zigzag fields (3 for op 2, 4 for op 4).
// Zigzag and varint consume identically, so cur.var() skips either.
bool skipInstFields(Cur& cur, int zigCount, std::string& err) {
    (void)cur.u32(); (void)cur.u32();
    for (int i = 0; i < zigCount; ++i) (void)cur.var();
    if (!cur.ok) { err = "truncated pattern op"; return false; }
    return true;
}

// Scans a pattern def's op stream once, reporting (a) whether it nests
// further pattern ops, (b) how many literal events it physically stores,
// and (c) their stack-weighted note total. Instance/group/burst ops only
// reference other defs — their events are counted in those defs' own
// scans, so nothing is double-counted and nothing expanded is materialized.
bool scanPatternOps(Cur& cur, bool& hasInst, uint64_t& ev, uint64_t& notes,
                    std::string& err) {
    hasInst = false;
    ev = 0;
    notes = 0;
    uint32_t opCount = uint32_t(cur.u32());
    if (!cur.ok || opCount > (1u << 22)) { err = "bad op count"; return false; }
    for (uint32_t o = 0; o < opCount; ++o) {
        uint8_t kind = cur.u8();
        if (!cur.ok) { err = "truncated op"; return false; }
        if (kind == kOpLiteralAbs || kind == kOpLiteralRel) {
            uint32_t n = uint32_t(cur.u32());
            if (!cur.ok || n == 0 || n > (1u << 24)) { err = "bad literal count"; return false; }
            // time column, then length/pitch/lane/attr/type columns.
            for (uint32_t k = 0; k < n; ++k) {
                (void)cur.var();
                if (!cur.ok) { err = "truncated literal"; return false; }
            }
            for (int col = 0; col < 5; ++col)
                for (uint32_t k = 0; k < n; ++k) {
                    (void)cur.var();
                    if (!cur.ok) { err = "truncated literal"; return false; }
                }
            // stack column (last): plain varints, value = merged count.
            for (uint32_t k = 0; k < n; ++k) {
                const uint64_t s = cur.var();
                if (!cur.ok) { err = "truncated literal"; return false; }
                notes += s ? s : 1;
            }
            ev += n;
        } else if (kind == kOpPattern) {
            hasInst = true;
            if (!skipInstFields(cur, 3, err)) return false;
        } else if (kind == kOpBurst) {
            hasInst = true;
            if (!skipInstFields(cur, 4, err)) return false;
        } else if (kind == kOpGroup) {
            hasInst = true;
            uint32_t nEnt = uint32_t(cur.u32());
            if (!cur.ok || nEnt == 0 || nEnt > 4096) { err = "bad group count"; return false; }
            for (uint32_t i = 0; i < nEnt; ++i) {
                // 2 x u32 + 5 zigzag per entry.
                (void)cur.u32(); (void)cur.u32();
                for (int z = 0; z < 5; ++z) (void)cur.var();
                if (!cur.ok) { err = "truncated group op"; return false; }
            }
        } else {
            err = "unknown op kind";
            return false;
        }
    }
    return cur.ok;
}

// Scans one pattern def's op stream for group ops and instance references.
// Unlike scanPatternOps this does not count events — it only needs the op
// kinds and child pattern ids to prove (or disprove) uniform time shifts.
// Fills `refs` with every pattern/burst child pid in op order.
bool scanPatternGroupInfo(Cur& cur, bool& hasGroup,
                          std::vector<uint32_t>& refs, std::string& err) {
    hasGroup = false;
    refs.clear();
    uint32_t opCount = uint32_t(cur.u32());
    if (!cur.ok || opCount > (1u << 22)) { err = "bad op count"; return false; }
    for (uint32_t o = 0; o < opCount; ++o) {
        uint8_t kind = cur.u8();
        if (!cur.ok) { err = "truncated op"; return false; }
        if (kind == kOpLiteralAbs || kind == kOpLiteralRel) {
            uint32_t n = uint32_t(cur.u32());
            if (!cur.ok || n == 0 || n > (1u << 24)) { err = "bad literal count"; return false; }
            for (uint32_t k = 0; k < n; ++k) { (void)cur.var(); if (!cur.ok) { err = "truncated literal"; return false; } }
            for (int col = 0; col < 6; ++col)
                for (uint32_t k = 0; k < n; ++k) {
                    (void)cur.var();
                    if (!cur.ok) { err = "truncated literal"; return false; }
                }
        } else if (kind == kOpPattern || kind == kOpBurst) {
            const uint32_t pid = uint32_t(cur.u32());
            (void)cur.u32();  // reps
            const int zig = kind == kOpPattern ? 3 : 4;
            for (int z = 0; z < zig; ++z) (void)cur.var();
            if (!cur.ok) { err = "truncated pattern op"; return false; }
            refs.push_back(pid);
        } else if (kind == kOpGroup) {
            hasGroup = true;
            uint32_t nEnt = uint32_t(cur.u32());
            if (!cur.ok || nEnt == 0 || nEnt > 4096) { err = "bad group count"; return false; }
            for (uint32_t i = 0; i < nEnt; ++i) {
                (void)cur.u32(); (void)cur.u32();
                for (int z = 0; z < 5; ++z) (void)cur.var();
                if (!cur.ok) { err = "truncated group op"; return false; }
            }
        } else {
            err = "unknown op kind";
            return false;
        }
    }
    return cur.ok;
}

struct WalkOut {
    std::vector<Reader::OpSegment>* segs;
    uint32_t chunk = 0;
    uint64_t produced = 0;   // expanded events accounted for (== emitOps' eo.produced)
    uint64_t limit = 0;      // chunk's declared expanded count
    uint64_t visits = 0;     // op visits, capped against hostile nesting
};

bool walkLiteral(Cur& cur, bool relative, const Ctx& ctx, WalkOut& wo,
                 bool emit, std::string& err) {
    uint32_t n = uint32_t(cur.u32());
    if (!cur.ok || n == 0 || n > (1u << 24)) { err = "bad literal count"; return false; }
    int64_t t = relative ? ctx.timeBase : 0;
    if (relative) {
        if (!addTime(t, cur.var(), err)) return false;
    } else {
        t = cur.zig();
    }
    if (!cur.ok) { err = "truncated literal"; return false; }
    if (t < 0) { err = "negative event time"; return false; }
    // Group-op windows clip by absolute time; times are non-decreasing so
    // the surviving run is contiguous â€” track its bounds and count.
    uint32_t kept = 0;
    int64_t kFirst = 0, kLast = 0;
    auto note = [&](int64_t tt) {
        if (tt >= ctx.clipLo && tt < ctx.clipHi) {
            if (kept == 0) kFirst = tt;
            kLast = tt;
            ++kept;
        }
    };
    note(t);
    for (uint32_t k = 1; k < n; ++k) {
        uint64_t d = cur.var();
        if (!cur.ok) { err = "truncated literal"; return false; }
        if (!addTime(t, d, err)) return false;
        note(t);
    }
    if (wo.produced + kept > wo.limit) { err = "chunk expands beyond its declared size"; return false; }
    // Property columns (length, pitch, lane, attr, type, stack): n varints
    // each â€” zigzag and varint consume identically, values unneeded here.
    for (int col = 0; col < 6; ++col)
        for (uint32_t k = 0; k < n; ++k) {
            (void)cur.var();
            if (!cur.ok) { err = "truncated literal"; return false; }
        }
    if (emit && kept) {
        Reader::OpSegment s;
        s.startUs = kFirst; s.endUs = kLast; s.chunk = wo.chunk;
        s.kind = 0; s.count = kept;
        wo.segs->push_back(s);
    }
    wo.produced += kept;
    return true;
}

// Op-log walk for op-5 affine runs: same parse/validation as emitAffine,
// clip-kept count resolved arithmetically on the time AP.
bool walkAffine(Cur& cur, const Ctx& ctx, WalkOut& wo, bool emit,
                std::string& err) {
    const uint32_t n = uint32_t(cur.u32());
    if (!cur.ok || n == 0 || n > uint32_t(kMaxChunkExpand)) {
        err = "bad affine count";
        return false;
    }
    AffineSpec s;
    if (!readAffineSpec(cur, s, n, nullptr, err)) return false;
    if (!validateAffineSpec(s, n, err)) return false;
    const uint32_t cLo = affTimeGE(s, n, ctx.clipLo);
    const uint32_t cHi = affTimeGE(s, n, ctx.clipHi);
    const uint64_t kept = uint64_t(cHi - cLo);
    if (wo.produced + kept > wo.limit) {
        err = "chunk expands beyond its declared size";
        return false;
    }
    if (emit && kept) {
        const int64_t t0 = s.base[kAffTime], d = s.step[kAffTime];
        Reader::OpSegment seg;
        seg.startUs = t0 + int64_t(cLo) * d;
        seg.endUs = t0 + int64_t(cHi - 1) * d;
        seg.chunk = wo.chunk;
        seg.kind = 0; seg.count = uint32_t(kept);
        wo.segs->push_back(seg);
    }
    wo.produced += kept;
    return true;
}

// `emit` is false while walking inside a leaf pattern instance: events are
// still counted (produced/visits bounds apply) but no segments are
// recorded, so a pattern's own literal content doesn't double-cover the
// pattern segment that represents it.
bool walkOps(Cur& cur, const Env& env, const Ctx& ctx, int depth,
             WalkOut& wo, bool emit, std::string& err) {
    if (depth > kMaxDepth) { err = "pattern nesting too deep"; return false; }
    uint32_t opCount = uint32_t(cur.u32());
    if (!cur.ok || opCount > (1u << 22)) { err = "bad op count"; return false; }
    for (uint32_t o = 0; o < opCount; ++o) {
        if (++wo.visits > (1ull << 25)) { err = "op log too large"; return false; }
        uint8_t kind = cur.u8();
        if (!cur.ok) { err = "truncated op"; return false; }
        if (kind == kOpLiteralAbs) {
            if (!walkLiteral(cur, false, ctx, wo, emit, err)) return false;
        } else if (kind == kOpLiteralRel) {
            if (depth == 0) { err = "relative literal outside a pattern"; return false; }
            if (!walkLiteral(cur, true, ctx, wo, emit, err)) return false;
        } else if (kind == kOpAffine) {
            if (depth != 0) { err = "affine op inside pattern"; return false; }
            if (!walkAffine(cur, ctx, wo, emit, err)) return false;
        } else if (kind == kOpPattern) {
            uint32_t pid = uint32_t(cur.u32());
            uint32_t reps = uint32_t(cur.u32());
            int64_t anchor = cur.zig();
            int64_t pitchDelta = cur.zig();
            int64_t laneDelta = cur.zig();
            if (!cur.ok) { err = "truncated pattern op"; return false; }
            if (!env.pats || pid >= env.pats->size()) { err = "bad pattern id"; return false; }
            const PatternRec& child = (*env.pats)[pid];
            if (child.len < 4 || child.off > env.blob->size() ||
                child.len > env.blob->size() - child.off ||
                child.spanUs > (1ull << 50) ||
                (child.spanUs && uint64_t(reps) > (1ull << 50) / child.spanUs) ||
                anchor < -(int64_t(1) << 50) || anchor > (int64_t(1) << 50) ||
                pitchDelta < -kFieldBound || pitchDelta > kFieldBound ||
                laneDelta < -kFieldBound || laneDelta > kFieldBound) {
                err = "pattern transform out of range";
                return false;
            }
            if (reps > wo.limit) { err = "pattern repeat count too large"; return false; }
            const bool leaf = !env.hasInst || pid >= env.hasInst->size() ||
                              (*env.hasInst)[pid] == 0;
            if (leaf && emit) {
                const int64_t startUs = ctx.timeBase + anchor;
                int64_t endUs = startUs + int64_t(reps) * int64_t(child.spanUs);
                if (endUs < startUs) endUs = INT64_MAX;
                Reader::OpSegment s;
                s.startUs = startUs; s.endUs = endUs; s.chunk = wo.chunk;
                s.kind = 2; s.count = pid; s.aux = reps;
                s.pitchDelta = int32_t(pitchDelta); s.laneDelta = int32_t(laneDelta);
                wo.segs->push_back(s);
            }
            // Leaf instances are walked with emit=false: their expanded
            // events still count toward produced/visits, but their literal
            // content stays hidden behind the pattern segment.
            const bool childEmit = emit && !leaf;
            for (uint32_t r = 0; r < reps; ++r) {
                Ctx sub{ctx.timeBase + anchor + int64_t(r) * int64_t(child.spanUs),
                        ctx.pitchBase + pitchDelta, ctx.laneBase + laneDelta,
                        ctx.clipLo, ctx.clipHi};
                Cur cc{env.blob->data() + child.off,
                       env.blob->data() + child.off + child.len};
                if (!walkOps(cc, env, sub, depth + 1, wo, childEmit, err)) return false;
            }
        } else if (kind == kOpBurst) {
            uint32_t pid = uint32_t(cur.u32());
            uint32_t reps = uint32_t(cur.u32());
            int64_t anchor = cur.zig();
            int64_t pitchDelta = cur.zig();
            int64_t laneDelta = cur.zig();
            int64_t stride = cur.zig();
            if (!cur.ok) { err = "truncated burst op"; return false; }
            if (!env.pats || pid >= env.pats->size()) { err = "bad pattern id"; return false; }
            const PatternRec& child = (*env.pats)[pid];
            if (child.len < 4 || child.off > env.blob->size() ||
                child.len > env.blob->size() - child.off ||
                child.spanUs > (1ull << 50) ||
                (uint64_t(stride) && uint64_t(reps) > (1ull << 50) / uint64_t(stride)) ||
                stride < 0 || stride > kFieldBound ||
                anchor < -(int64_t(1) << 50) || anchor > (int64_t(1) << 50) ||
                pitchDelta < -kFieldBound || pitchDelta > kFieldBound ||
                laneDelta < -kFieldBound || laneDelta > kFieldBound) {
                err = "pattern transform out of range";
                return false;
            }
            if (reps > wo.limit) { err = "pattern repeat count too large"; return false; }
            const bool leaf = !env.hasInst || pid >= env.hasInst->size() ||
                              (*env.hasInst)[pid] == 0;
            if (leaf && emit && reps) {
                const int64_t startUs = ctx.timeBase + anchor;
                int64_t endUs = startUs + int64_t(reps - 1) * stride +
                                int64_t(child.spanUs);
                if (endUs < startUs) endUs = INT64_MAX;
                Reader::OpSegment s;
                s.startUs = startUs; s.endUs = endUs; s.chunk = wo.chunk;
                s.kind = 2; s.count = pid; s.aux = reps;
                s.pitchDelta = int32_t(pitchDelta); s.laneDelta = int32_t(laneDelta);
                wo.segs->push_back(s);
            }
            const bool childEmit = emit && !leaf;
            for (uint32_t r = 0; r < reps; ++r) {
                Ctx sub{ctx.timeBase + anchor + int64_t(r) * stride,
                        ctx.pitchBase + pitchDelta, ctx.laneBase + laneDelta,
                        ctx.clipLo, ctx.clipHi};
                Cur cc{env.blob->data() + child.off,
                       env.blob->data() + child.off + child.len};
                if (!walkOps(cc, env, sub, depth + 1, wo, childEmit, err)) return false;
            }
        } else if (kind == kOpGroup) {
            uint32_t nEnt = uint32_t(cur.u32());
            if (!cur.ok || nEnt == 0 || nEnt > 4096) { err = "bad group count"; return false; }
            for (uint32_t i = 0; i < nEnt; ++i) {
                const uint32_t pid = uint32_t(cur.u32());
                const uint32_t reps = uint32_t(cur.u32());
                const int64_t anchor = cur.zig(), pd = cur.zig(), ld = cur.zig();
                const int64_t lo = cur.zig(), hi = cur.zig();
                if (!cur.ok) { err = "truncated group op"; return false; }
                if (!env.pats || pid >= env.pats->size()) { err = "bad pattern id"; return false; }
                const PatternRec& child = (*env.pats)[pid];
                if (child.len < 4 || child.off > env.blob->size() ||
                    child.len > env.blob->size() - child.off ||
                    child.spanUs > (1ull << 50) ||
                    (child.spanUs && uint64_t(reps) > (1ull << 50) / child.spanUs) ||
                    anchor < -(int64_t(1) << 50) || anchor > (int64_t(1) << 50) ||
                    pd < -kFieldBound || pd > kFieldBound ||
                    ld < -kFieldBound || ld > kFieldBound ||
                    lo > hi) {
                    err = "pattern transform out of range";
                    return false;
                }
                if (reps > wo.limit) { err = "pattern repeat count too large"; return false; }
                const bool leaf = !env.hasInst || pid >= env.hasInst->size() ||
                                  (*env.hasInst)[pid] == 0;
                if (leaf && emit) {
                    const int64_t startUs = ctx.timeBase + anchor;
                    int64_t endUs = startUs + int64_t(reps) * int64_t(child.spanUs);
                    if (endUs < startUs) endUs = INT64_MAX;
                    // Clip the logged span to the entry's event window.
                    Reader::OpSegment s;
                    s.startUs = std::max(startUs, lo);
                    s.endUs = std::min(endUs, hi);
                    if (s.endUs < s.startUs) { s.startUs = s.endUs = startUs; }
                    s.chunk = wo.chunk;
                    s.kind = 2; s.count = pid; s.aux = reps;
                    s.pitchDelta = int32_t(pd); s.laneDelta = int32_t(ld);
                    wo.segs->push_back(s);
                }
                const bool childEmit = emit && !leaf;
                for (uint32_t r = 0; r < reps; ++r) {
                    Ctx sub{ctx.timeBase + anchor + int64_t(r) * int64_t(child.spanUs),
                            ctx.pitchBase + pd, ctx.laneBase + ld, lo, hi};
                    Cur cc{env.blob->data() + child.off,
                           env.blob->data() + child.off + child.len};
                    if (!walkOps(cc, env, sub, depth + 1, wo, childEmit, err)) return false;
                }
            }
        } else {
            err = "unknown op kind";
            return false;
        }
    }
    return cur.ok;
}

// ------------------------------------------------------- pattern match ----

struct Sig {
    int64_t dtUs;
    int32_t pitchDelta, laneDelta;
    uint32_t lenUs;
    uint8_t side, kind, flags;
    uint16_t type, stack;
    bool operator==(const Sig& o) const {
        return dtUs == o.dtUs && pitchDelta == o.pitchDelta && laneDelta == o.laneDelta &&
               lenUs == o.lenUs && side == o.side && kind == o.kind && flags == o.flags &&
               type == o.type && stack == o.stack;
    }
};

inline Sig sigAt(const std::vector<Event>& e, size_t i) {  // i >= 1
    const Event& a = e[i - 1];
    const Event& b = e[i];
    Sig s;
    s.dtUs = b.timeUs - a.timeUs;
    s.pitchDelta = (a.pitch >= 0 && b.pitch >= 0) ? b.pitch - a.pitch : 0;
    s.laneDelta = int32_t(b.lane) - int32_t(a.lane);
    s.lenUs = b.lengthUs;
    s.side = b.side; s.kind = b.kind; s.flags = b.flags;
    s.type = b.type; s.stack = b.stack;
    return s;
}

inline bool firstEq(const Event& a, const Event& b) {
    return a.lengthUs == b.lengthUs && a.side == b.side && a.kind == b.kind &&
           a.flags == b.flags && a.type == b.type && a.stack == b.stack;
}

// Longest run length L (capped) whose internal step signatures match between
// i and j, with equal first-note fields. Pitch/lane transforms are uniform
// shifts, so rel patterns are what matter.
size_t matchLen(const std::vector<Event>& e, size_t i, size_t j, size_t maxLen) {
    if (i == j || !firstEq(e[i], e[j])) return 0;
    size_t l = 1;
    while (l < maxLen && i + l < e.size() && j + l < e.size() &&
           sigAt(e, i + l) == sigAt(e, j + l))
        ++l;
    return l;
}

// 1 = every pitch present (>= 0), 0 = every pitch absent (-1), -1 = mixed
// (cannot be a pattern: pitch information would be lost).
int pitchMode(const std::vector<Event>& e, size_t i, size_t n) {
    bool any = false, none = false;
    for (size_t k = 0; k < n; ++k) {
        if (e[i + k].pitch >= 0) any = true; else none = true;
        if (any && none) return -1;
    }
    return any ? 1 : 0;
}

uint64_t hashRun(const std::vector<Event>& e, size_t i, size_t L, int64_t spanUs) {
    uint64_t h = 1469598103934665603ull;
    auto mix = [&](uint64_t v) { h ^= v; h *= 1099511628211ull; };
    mix(uint64_t(spanUs));
    mix(uint64_t(pitchMode(e, i, L) + 1));
    const Event& f = e[i];
    mix(f.lengthUs);
    mix(uint64_t(f.side) | (uint64_t(f.kind) << 1) | (uint64_t(f.flags) << 2));
    mix(f.type); mix(f.stack);
    for (size_t k = 1; k < L; ++k) {
        Sig s = sigAt(e, i + k);
        mix(uint64_t(s.dtUs));
        mix(uint64_t(uint32_t(s.pitchDelta)));
        mix(uint64_t(uint32_t(s.laneDelta)));
        mix(s.lenUs);
        mix(uint64_t(s.side) | (uint64_t(s.kind) << 1) | (uint64_t(s.flags) << 2) |
             (uint64_t(s.type) << 10) | (uint64_t(s.stack) << 26));
    }
    return h;
}

// Hash of just the first `count` step signatures at position i (for the
// candidate index).
uint64_t hashSigs(const std::vector<Event>& e, size_t i, int count) {
    uint64_t h = 1469598103934665603ull;
    auto mix = [&](uint64_t v) { h ^= v; h *= 1099511628211ull; };
    for (int k = 1; k <= count && i + size_t(k) < e.size(); ++k) {
        Sig s = sigAt(e, i + size_t(k));
        mix(uint64_t(s.dtUs));
        mix(uint64_t(uint32_t(s.pitchDelta)));
        mix(uint64_t(uint32_t(s.laneDelta)));
        mix(s.lenUs);
        mix(uint64_t(s.side) | (uint64_t(s.kind) << 1) | (uint64_t(s.flags) << 2) |
             (uint64_t(s.type) << 10) | (uint64_t(s.stack) << 26));
    }
    return h;
}

struct Plan {
    size_t evStart = 0;
    uint32_t evCount = 0;    // expanded events covered
    int32_t patId = -1;      // >= 0: pattern instance; -2: affine run
    uint32_t repCount = 0;   // pattern instances of patLen events each
    uint32_t patLen = 0;
    uint32_t affId = 0;      // affine runs: index into affDescs
};

struct Tmpl {
    size_t start = 0;
    uint32_t len = 0;
    int64_t spanUs = 0;
    bool hasPitch = false;
    int64_t lastRelUs = 0;
};

struct ChunkOut {
    Buf payload;  // u32 opCount + ops + u64 expandedCount (sealed)
    uint64_t firstEvent = 0;
    int64_t firstTimeUs = 0, lastTimeUs = 0;
    uint32_t expanded = 0, opCount = 0;
};

// Compresses chunk payloads + meta + pattern section and writes the whole
// Minimum format version a sealed chunk payload requires: 4 for affine
// runs with literal (mode-2) columns, 3 for pure-AP affine runs, 2 for
// group/burst ops, 1 otherwise, 0 when the op stream cannot be parsed
// (the decoder will report the real error).
uint32_t payloadMinVersion(const std::vector<char>& p) {
    if (p.size() < 12) return 0;
    Cur cur{p.data(), p.data() + p.size()};
    const uint32_t opCount = uint32_t(cur.u32());
    const char* opsEnd = p.data() + p.size() - 8;  // expanded-count trailer
    uint32_t need = kMinVersion;
    for (uint32_t o = 0; o < opCount; ++o) {
        if (!cur.ok || cur.p >= opsEnd) return 0;
        const uint8_t kind = cur.u8();
        if (kind == kOpLiteralAbs || kind == kOpLiteralRel) {
            const uint32_t n = uint32_t(cur.u32());
            if (!cur.ok || n == 0 || n > (1u << 24)) return 0;
            // 7 varint columns of n events: time, length, pitch, lane,
            // attr, type, stack.
            for (uint32_t k = 0; k < n * 7u; ++k) (void)cur.var();
        } else if (kind == kOpAffine) {
            const uint32_t n = uint32_t(cur.u32());
            if (!cur.ok || n == 0 || n > uint32_t(kMaxChunkExpand)) return 0;
            uint32_t affNeed = 3;
            for (int f = 0; f < kAffFields; ++f) {
                const uint8_t mode = cur.u8();
                if (!cur.ok || mode > 2) return 0;
                if (mode == 2) {
                    affNeed = 4;  // literal columns need v4
                    for (uint32_t k = 0; k < n; ++k) (void)cur.var();
                } else {
                    (void)cur.var();                // base (zigzag == varint)
                    if (mode == 1) (void)cur.var(); // step
                }
            }
            // affine ops need >= v3; a later op could still raise `need`
            // to 4, so keep scanning instead of returning early.
            need = std::max(need, affNeed);
        } else if (kind == kOpPattern) {
            (void)cur.u32(); (void)cur.u32();
            for (int i = 0; i < 3; ++i) (void)cur.var();
        } else if (kind == kOpBurst || kind == kOpGroup) {
            need = 2;
        } else {
            return 0;
        }
        if (!cur.ok || cur.p > opsEnd) return 0;
    }
    return need;
}

// .raid file (header, index, sections, chunks). Shared by writeRaid and the
// FL Studio playlist encoder.
bool writeRaidDone(const std::string& path, const std::vector<char>& patSection,
                   std::vector<ChunkOut>& chunks, uint64_t logicalN,
                   uint64_t literalEvents, uint64_t patternCount,
                   uint64_t uniqueEvents, uint64_t uniqueNotes,
                   std::string_view metaJson, const EncodeOptions& opt,
                   Info* statsOut, std::string& err) {
    chunks.erase(std::remove_if(chunks.begin(), chunks.end(),
                                [](const ChunkOut& c) { return c.opCount == 0; }),
                 chunks.end());
    // ---- compress --------------------------------------------------------
    struct ChunkFile {
        std::vector<char> blob;
        uint64_t rawSize = 0;
        uint32_t crc = 0;
        bool compressed = false;
    };
    std::vector<ChunkFile> cf(chunks.size());
    uint64_t storedBytes = 0, rawBytes = 0;
    for (size_t k = 0; k < chunks.size(); ++k) {
        const ChunkOut& c = chunks[k];
        rawBytes += c.payload.b.size();
        cf[k].rawSize = c.payload.b.size();
        cf[k].crc = crcOf(c.payload.b.data(), c.payload.b.size());
        std::vector<char> comp;
        if (deflate(c.payload.b.data(), c.payload.b.size(), opt.compressLevel, comp) &&
            comp.size() < c.payload.b.size()) {
            cf[k].blob = std::move(comp);
            cf[k].compressed = true;
        } else {
            cf[k].blob = c.payload.b;
        }
        storedBytes += cf[k].blob.size();
    }

    // meta payload = metaJson + crc trailer
    std::vector<char> metaPayload(metaJson.begin(), metaJson.end());
    {
        Buf t;
        t.u32(crcOf(metaPayload.data(), metaPayload.size()));
        metaPayload.insert(metaPayload.end(), t.b.begin(), t.b.end());
    }
    std::vector<char> metaStored;
    uint64_t metaComp = 0, metaRaw = metaPayload.size();
    {
        std::vector<char> comp;
        if (deflate(metaPayload.data(), metaPayload.size(), opt.compressLevel, comp) &&
            comp.size() < metaPayload.size()) {
            metaComp = comp.size();
            metaStored = std::move(comp);
        } else {
            metaStored = metaPayload;
        }
    }
    std::vector<char> patStored;
    uint64_t patComp = 0, patRaw = patSection.size();
    {
        std::vector<char> comp;
        if (deflate(patSection.data(), patSection.size(), opt.compressLevel, comp) &&
            comp.size() < patSection.size()) {
            patComp = comp.size();
            patStored = std::move(comp);
        } else {
            patStored = patSection;
        }
    }

    // ---- write -----------------------------------------------------------
    const uint64_t indexOff = kHeaderSize;
    const uint64_t indexSize = chunks.size() * kIndexEntrySize;
    const uint64_t metaOffAbs = indexOff + indexSize;
    const uint64_t patOffAbs = metaOffAbs + metaStored.size();
    uint64_t chunkOffAbs = patOffAbs + patStored.size();

    // Emit the lowest version that expresses this file (see
    // payloadMinVersion: v4 affine literal columns > v3 affine > v2
    // group/burst > v1 plain).
    uint32_t outVersion = kMinVersion;
    for (const ChunkOut& c : chunks) {
        const uint32_t need = payloadMinVersion(c.payload.b);
        if (need > outVersion) {
            outVersion = need;
            if (outVersion >= kVersion) break;
        }
    }

    Buf hdr;
    hdr.raw(kMagic, 4);
    hdr.u32(outVersion);
    hdr.u32(0);                     // flags
    hdr.u32(0);                     // reserved (keyCount lives in meta)
    hdr.u32(0);                     // reserved
    hdr.u64(logicalN);              // logicalEventCount (expanded)
    hdr.u64(chunks.size());
    hdr.u64(patternCount);
    hdr.u64(indexOff);
    hdr.u64(indexSize);
    hdr.u64(metaOffAbs);
    hdr.u64(metaComp);
    hdr.u64(metaRaw);
    hdr.u64(patOffAbs);
    hdr.u64(patComp);
    hdr.u64(patRaw);
    hdr.u32(0);                     // crc placeholder at byte 108
    hdr.u32(0);                     // reserved
    hdr.padTo(kHeaderSize);
    uint32_t hcrc = crcOf(hdr.b.data(), kHeaderSize);
    hdr.b[108] = char(hcrc); hdr.b[109] = char(hcrc >> 8);
    hdr.b[110] = char(hcrc >> 16); hdr.b[111] = char(hcrc >> 24);

    Buf idx;
    uint64_t coff = chunkOffAbs;
    for (size_t k = 0; k < chunks.size(); ++k) {
        const ChunkOut& c = chunks[k];
        idx.u64(c.firstEvent);
        idx.i64(c.firstTimeUs);
        idx.i64(c.lastTimeUs);
        idx.u64(coff);
        idx.u32(uint32_t(cf[k].blob.size()));
        idx.u32(uint32_t(cf[k].rawSize));
        idx.u32(c.expanded);
        idx.u32(c.opCount);
        idx.u32(cf[k].crc);
        idx.u32(cf[k].compressed ? 1u : 0u);
        coff += cf[k].blob.size();
    }

    FILE* f = std::fopen(path.c_str(), "wb");
    if (!f) { err = "cannot write " + path; return false; }
    bool ok = std::fwrite(hdr.b.data(), 1, hdr.b.size(), f) == hdr.b.size() &&
              std::fwrite(idx.b.data(), 1, idx.b.size(), f) == idx.b.size() &&
              std::fwrite(metaStored.data(), 1, metaStored.size(), f) == metaStored.size() &&
              std::fwrite(patStored.data(), 1, patStored.size(), f) == patStored.size();
    for (size_t k = 0; ok && k < cf.size(); ++k)
        ok = std::fwrite(cf[k].blob.data(), 1, cf[k].blob.size(), f) == cf[k].blob.size();
    std::fclose(f);
    if (!ok) { err = "write failed: " + path; return false; }

    if (statsOut) {
        statsOut->version = outVersion;
        statsOut->flags = 0;
        statsOut->keyCount = 0;
        statsOut->logicalEvents = logicalN;
        statsOut->chunkCount = chunks.size();
        statsOut->patternCount = patternCount;
        statsOut->literalEvents = literalEvents;
        statsOut->uniqueEvents = uniqueEvents;
        statsOut->uniqueNotes = uniqueNotes;
        statsOut->storedBytes = storedBytes;
        statsOut->rawBytes = rawBytes;
    }
    return true;
}

}  // namespace

// ------------------------------------------------------------ public API ---

// Minimum format version that can express a sealed chunk payload
// (u32 opCount + ops + u64 expanded trailer): 3 for affine runs, 2 for
// group/burst ops, 1 otherwise (0/unparseable also reports 1 — the decoder
// reports the real error). Used by writeRaidDone and by
// `raid_engine upgrade` to re-stamp mislabeled files losslessly.
uint32_t chunkPayloadVersion(const std::vector<char>& payload) {
    const uint32_t v = payloadMinVersion(payload);
    return v ? v : kMinVersion;
}

bool isRaidFile(const std::string& path) {
    FILE* f = std::fopen(path.c_str(), "rb");
    if (!f) return false;
    char m[4] = {};
    const bool ok = std::fread(m, 1, 4, f) == 4 && std::memcmp(m, kMagic, 4) == 0;
    std::fclose(f);
    return ok;
}

// ------------------------------------------------------- embedded packs --
//
// Trailer appended after the last chunk (see raid.hpp). The footer is the
// last 24 bytes of the file: magic + absolute offset of the assets blob +
// crc32 of the blob + reserved.
namespace {
constexpr char kAssetsMagic[8] = {'R', 'A', 'I', 'D', 'A', 'S', 'S', 'T'};
constexpr size_t kAssetsFooterSize = 24;
constexpr uint32_t kMaxEmbeddedAssets = 256;
constexpr uint64_t kMaxAssetBytes = 512ull << 20;
}  // namespace

bool embedAssets(const std::string& path,
                 const std::vector<EmbeddedAsset>& assets, std::string& err) {
    err.clear();
    if (assets.size() > kMaxEmbeddedAssets) {
        err = "too many embedded assets";
        return false;
    }
    FILE* f = std::fopen(path.c_str(), "r+b");
    if (!f) { err = "cannot open " + path; return false; }
    auto fail = [&](const char* m) { std::fclose(f); err = m; return false; };

    unsigned char h[4] = {};
    if (std::fread(h, 1, 4, f) != 4 || std::memcmp(h, kMagic, 4) != 0)
        return fail("not a raid file");
#if defined(_WIN32)
    if (_fseeki64(f, 0, SEEK_END) != 0) return fail("cannot seek");
    const uint64_t fileSize = uint64_t(_ftelli64(f));
#else
    if (fseeko(f, 0, SEEK_END) != 0) return fail("cannot seek");
    const uint64_t fileSize = uint64_t(ftello(f));
#endif

    // An existing trailer is overwritten in place; anything else appends
    // at EOF.
    uint64_t writeOff = fileSize;
    if (fileSize >= kHeaderSize + kAssetsFooterSize) {
        unsigned char foot[kAssetsFooterSize];
#if defined(_WIN32)
        const bool seekOk = _fseeki64(f, (long long)(fileSize - kAssetsFooterSize), SEEK_SET) == 0;
#else
        const bool seekOk = fseeko(f, off_t(fileSize - kAssetsFooterSize), SEEK_SET) == 0;
#endif
        if (seekOk && std::fread(foot, 1, kAssetsFooterSize, f) == kAssetsFooterSize &&
            std::memcmp(foot, kAssetsMagic, 8) == 0) {
            writeOff = uint64_t(foot[8]) | (uint64_t(foot[9]) << 8) |
                       (uint64_t(foot[10]) << 16) | (uint64_t(foot[11]) << 24) |
                       (uint64_t(foot[12]) << 32) | (uint64_t(foot[13]) << 40) |
                       (uint64_t(foot[14]) << 48) | (uint64_t(foot[15]) << 56);
            if (writeOff > fileSize - kAssetsFooterSize) writeOff = fileSize;
        }
    }

    // v2 trailer when any record is an external reference; pure-embed files
    // keep the v1 layout byte-for-byte.
    bool hasRef = false;
    for (const EmbeddedAsset& a : assets) hasRef |= a.reference;
    const uint32_t blobVersion = hasRef ? 1 : 0;

    Buf blob;
    blob.u32(uint32_t(assets.size()));
    for (const EmbeddedAsset& a : assets) {
        if (a.reference) {
            if (a.name.size() > 4096 || a.refPath.size() > 4096) {
                err = "asset reference too long: " + a.name;
                std::fclose(f);
                return false;
            }
            blob.u8(1);
            blob.u32(uint32_t(a.name.size()));
            blob.raw(a.name.data(), a.name.size());
            blob.u64(uint64_t(a.refPath.size()));
            if (!a.refPath.empty()) blob.raw(a.refPath.data(), a.refPath.size());
            continue;
        }
        if (a.name.size() > 4096 || a.data.size() > size_t(kMaxAssetBytes)) {
            err = "embedded asset too large: " + a.name;
            std::fclose(f);
            return false;
        }
        if (blobVersion) blob.u8(0);
        blob.u32(uint32_t(a.name.size()));
        blob.raw(a.name.data(), a.name.size());
        blob.u64(uint64_t(a.data.size()));
        if (!a.data.empty()) blob.raw(a.data.data(), a.data.size());
    }
    Buf foot;
    foot.raw(kAssetsMagic, 8);
    foot.u64(writeOff);
    foot.u32(crcOf(blob.b.data(), blob.b.size()));
    foot.u32(blobVersion);

#if defined(_WIN32)
    const bool seekOk = _fseeki64(f, (long long)writeOff, SEEK_SET) == 0;
#else
    const bool seekOk = fseeko(f, off_t(writeOff), SEEK_SET) == 0;
#endif
    if (!seekOk) return fail("cannot seek");
    const bool wrote =
        (blob.b.empty() || std::fwrite(blob.b.data(), 1, blob.b.size(), f) == blob.b.size()) &&
        std::fwrite(foot.b.data(), 1, foot.b.size(), f) == foot.b.size();
    if (!wrote) return fail("cannot write assets trailer");
    const uint64_t newSize = writeOff + blob.b.size() + foot.b.size();
#if defined(_WIN32)
    const bool truncOk = _chsize_s(_fileno(f), (long long)newSize) == 0;
#else
    const bool truncOk = ftruncate(fileno(f), off_t(newSize)) == 0;
#endif
    std::fclose(f);
    if (!truncOk) { err = "cannot truncate assets trailer"; return false; }
    return true;
}

// ---- affine run detection (encoder, shared by writeRaid + transcode) ---

// Exact encoded sizes for the benefit gate.
inline uint32_t uvarintLen(uint64_t v) {
    uint32_t n = 1;
    while (v >= 0x80) { v >>= 7; ++n; }
    return n;
}
inline uint32_t zigLen(int64_t v) {
    return uvarintLen(uint64_t((uint64_t(v) << 1) ^ uint64_t(v >> 63)));
}

// Deflated-size estimate for the keep/skip call. Chunk payloads are
// deflated as a whole, so comparing independently deflated candidates
// mirrors what the chunk compressor will see closely enough.
size_t storedSizeOf(const std::vector<char>& raw, int level) {
    std::vector<char> comp;
    if (deflate(raw.data(), raw.size(), level, comp) &&
        comp.size() < raw.size())
        return comp.size();
    return raw.size();
}

// "Kink" bitset for one field: bit k set when the field's second
// difference at index k is nonzero — the furthest an AP can reach.
struct KinkBits {
    std::vector<uint64_t> w;
};

// Amortized O(1) "first kink >= pos" queries over one field's kink bitset;
// positions only move forward across a scan.
struct KinkIter {
    const uint64_t* bits = nullptr;
    size_t nbits = 0, nWords = 0, word = 0, base = 0;
    uint64_t w = 0;
    KinkIter() = default;
    KinkIter(const std::vector<uint64_t>& b, size_t nb)
        : bits(b.empty() ? nullptr : b.data()), nbits(nb),
          nWords((nb + 63) >> 6), w(b.empty() ? 0 : b[0]) {}
    size_t nextGE(size_t pos) {
        if (pos >= nbits) return nbits;
        while (base + 64 <= pos) {
            ++word; base += 64;
            w = word < nWords ? bits[word] : 0;
        }
        if (pos > base) w &= ~uint64_t(0) << (pos - base);
        for (;;) {
            if (w) {
                const size_t r = base + size_t(std::countr_zero(w));
                return r < nbits ? r : nbits;
            }
            if (++word >= nWords) return nbits;
            base += 64;
            w = bits[word];
        }
    }
};

// Encoder-side acceptance check for a candidate affine run ev[0..L)
// described by d: the spec must satisfy the decoder's endpoint rules AND
// reproduce every event field exactly (guards any kink-math or
// column-layout edge case).
bool affineDescValid(const Event* ev, size_t L, const AffineDesc& d,
                     std::string& err) {
    if (L < 2 || L > uint64_t(kMaxChunkExpand)) return false;
    uint32_t colBase = 0;
    for (int f = 0; f < kAffFields; ++f) {
        if (d.s.mode[f] == 2) {
            for (size_t k = 0; k < L; ++k)
                if (d.lit[colBase + k] != uint64_t(affField(ev[k], f)))
                    return false;
            colBase += uint32_t(L);
            continue;
        }
        if (d.s.base[f] > kFieldBound || d.s.base[f] < -kFieldBound ||
            d.s.step[f] > kFieldBound || d.s.step[f] < -kFieldBound)
            return false;
        for (size_t k = 0; k < L; ++k)
            if (affField(ev[k], f) != d.s.base[f] + int64_t(k) * d.s.step[f])
                return false;
    }
    std::string verr;
    if (!validateAffineSpec(d.s, uint32_t(L), verr)) {
        err = verr;
        return false;
    }
    return true;
}

struct AffineHit {
    size_t start = 0;    // offset into the scanned event range
    uint32_t len = 0;
    uint32_t desc = 0;   // index into descs
};

// Scans ev[0..n) for affine-coverable runs, appending accepted runs to
// `hits` (in order) and their descriptors to `descs`. Only the time field
// must be an AP — it keeps clip/window resolution O(1); every other field
// is stored as an AP when kink-free across the window and as a literal
// column otherwise, which is what makes real note streams (AP time,
// arbitrary lanes/sides) compressible at all.
//
// A candidate is emitted only when its deflated op size beats the
// literal-op alternative plus a per-extra-op margin for runs that will
// split across chunk boundaries — affine extraction can never grow a
// file. `eventsPerOp` is the chunk packing target for that margin
// (pass UINT32_MAX on the transcode path, where each hit is one op).
// Returns hits in order; gaps between them stay literal.
std::vector<AffineHit> findAffineRuns(const Event* ev, size_t n,
                                      const EncodeOptions& opt,
                                      uint32_t eventsPerOp,
                                      std::vector<AffineDesc>& descs) {
    std::vector<AffineHit> hits;
    if (!opt.affine || n < opt.minAffine) return hits;
    const size_t nWords = (n + 63) >> 6;
    std::vector<std::vector<uint64_t>> kinks(
        kAffFields, std::vector<uint64_t>(nWords, 0));
    {
        int64_t p2[kAffFields], p1[kAffFields];
        for (int f = 0; f < kAffFields; ++f)
            p2[f] = p1[f] = affField(ev[0], f);
        for (size_t k = 1; k < n; ++k) {
            for (int f = 0; f < kAffFields; ++f) {
                const int64_t cur = affField(ev[k], f);
                if (k >= 2 && cur - p1[f] != p1[f] - p2[f])
                    kinks[f][k >> 6] |= uint64_t(1) << (k & 63);
                p2[f] = p1[f];
                p1[f] = cur;
            }
        }
    }
    KinkIter kit[kAffFields];
    for (int f = 0; f < kAffFields; ++f) kit[f] = KinkIter(kinks[f], n);

    Buf litScratch, affScratch;
    std::string verr;
    size_t i = 0;
    while (i < n) {
        // Maximal window from i with an AP time field: bounded by the
        // plan end, the decoder's per-op expansion bound, and the next
        // time kink. Other fields do not bound the window — they fall
        // back to literal columns.
        size_t end = std::min(n, i + size_t(kMaxChunkExpand));
        const size_t kt = kit[kAffTime].nextGE(i + 2);
        if (kt < end) end = kt;
        const size_t L = end - i;
        if (L < opt.minAffine) { ++i; continue; }

        AffineDesc d;
        d.litStride = uint32_t(L);
        for (int f = 0; f < kAffFields; ++f) {
            const bool isAP =
                f == kAffTime || kit[f].nextGE(i + 2) >= end;
            if (isAP) {
                const int64_t b0 = affField(ev[i], f);
                const int64_t st = affField(ev[i + 1], f) - b0;
                d.s.base[f] = b0;
                d.s.step[f] = st;
                d.s.mode[f] = st == 0 ? 0 : 1;
            } else {
                d.s.mode[f] = 2;
                for (size_t k = 0; k < L; ++k)
                    d.lit.push_back(uint32_t(affField(ev[i + k], f)));
            }
        }
        if (!affineDescValid(ev + i, L, d, verr)) { ++i; continue; }

        // Benefit gate: deflated affine op vs deflated literal op for the
        // same events, plus ~48 B per extra op a chunk split would add.
        litScratch.b.clear();
        affScratch.b.clear();
        writeLiteralAbs(litScratch, ev, L, i);
        writeAffineOp(affScratch, d, 0, uint32_t(L));
        const size_t litStored = storedSizeOf(litScratch.b, opt.compressLevel);
        const size_t affStored = storedSizeOf(affScratch.b, opt.compressLevel);
        const uint64_t splits =
            eventsPerOp ? uint64_t(L) / eventsPerOp : 0;
        if (affStored + splits * 48 < litStored) {
            hits.push_back({i, uint32_t(L), uint32_t(descs.size())});
            descs.push_back(std::move(d));
            i += L;
        } else {
            // A shorter sub-window only amortizes the spec worse, so skip
            // the rest of this time-AP span rather than rescanning it.
            i = end;
        }
    }
    return hits;
}

bool writeRaid(const std::string& path, const std::vector<Event>& events,
               std::string_view metaJson, const EncodeOptions& opt,
               Info* statsOut, std::string& err) {
    err.clear();
    // Options must stay inside what the decoder accepts, or the file would be
    // written but unreadable.
    if (opt.chunkEvents == 0 || opt.chunkEvents > uint32_t(kMaxChunkExpand) ||
        opt.minPattern < 2 || opt.maxPattern < opt.minPattern ||
        opt.maxPattern > uint32_t(kMaxChunkExpand) ||
        opt.compressLevel < 1 || opt.compressLevel > 10 ||
        opt.minAffine < 2) {
        err = "invalid encode options";
        return false;
    }
    for (size_t i = 0; i < events.size(); ++i) {
        const Event& e = events[i];
        // Every field is validated against the decoder's representable range;
        // anything outside it would decode differently or be rejected.
        if (e.timeUs < 0 || (i && e.timeUs < events[i - 1].timeUs)) {
            err = "events are not sorted by non-negative time";
            return false;
        }
        if (e.lane > 255 || e.side > 1 || e.kind > 1 || e.stack > 0xFFFF ||
            e.type > 0xFFFF ||
            (e.pitch != -1 && (e.pitch < 0 || e.pitch > 0x0FFFFFFF))) {
            err = "event field out of range at index " + std::to_string(i);
            return false;
        }
    }
    const size_t n = events.size();

    // ---- pattern detection -------------------------------------------
    std::vector<Plan> plans;
    std::vector<Tmpl> tmpls;
    std::unordered_map<uint64_t, std::vector<uint32_t>> tmplIndex;

    auto tmplEq = [&](const Tmpl& t, size_t i, size_t L, int64_t spanUs) {
        if (t.len != L || t.spanUs != spanUs) return false;
        int pm = pitchMode(events, i, L);
        if (pm < 0 || (pm == 1) != t.hasPitch) return false;
        if (!firstEq(events[t.start], events[i])) return false;
        for (size_t k = 1; k < L; ++k)
            if (!(sigAt(events, t.start + k) == sigAt(events, i + k))) return false;
        // sigs give equal deltas; verify absolute rels for pitch/lane.
        for (size_t k = 0; k < L; ++k) {
            if (pm == 1 &&
                events[t.start + k].pitch - events[t.start].pitch !=
                    events[i + k].pitch - events[i].pitch)
                return false;
            if (int32_t(events[t.start + k].lane) - int32_t(events[t.start].lane) !=
                int32_t(events[i + k].lane) - int32_t(events[i].lane))
                return false;
        }
        return true;
    };

    auto internPattern = [&](size_t i, size_t L, int64_t spanUs) -> uint32_t {
        uint64_t h = hashRun(events, i, L, spanUs);
        auto& vec = tmplIndex[h];
        for (uint32_t id : vec)
            if (tmplEq(tmpls[id], i, L, spanUs)) return id;
        uint32_t id = uint32_t(tmpls.size());
        tmpls.push_back({i, uint32_t(L), spanUs, pitchMode(events, i, L) == 1,
                         events[i + L - 1].timeUs - events[i].timeUs});
        vec.push_back(id);
        return id;
    };

    const bool detect = opt.patterns && n >= opt.minPattern * 2 &&
                        (opt.maxDetectEvents == 0 || n <= opt.maxDetectEvents);
    const uint32_t H = 6;  // signature window for candidate lookup
    std::unordered_map<uint64_t, std::vector<uint32_t>> heads;

    size_t litStart = 0;
    size_t i = 0;
    while (i < n) {
        size_t bestL = 0;
        if (detect && i + opt.minPattern <= n) {
            uint64_t h = hashSigs(events, i, int(H));
            auto it = heads.find(h);
            if (it != heads.end()) {
                const auto& cand = it->second;
                size_t checked = 0;
                for (auto rit = cand.rbegin(); rit != cand.rend() && checked < 24;
                     ++rit, ++checked) {
                    size_t j = *rit;
                    if (j >= i) continue;
                    size_t maxL = std::min<size_t>({opt.maxPattern, n - i, n - j});
                    if (maxL < opt.minPattern) continue;
                    size_t L = matchLen(events, i, j, maxL);
                    if (L >= opt.minPattern && pitchMode(events, i, L) >= 0 &&
                        pitchMode(events, j, L) >= 0 && L > bestL)
                        bestL = L;
                }
            }
        }
        if (detect && i + 1 + H < n) {
            uint64_t hh = hashSigs(events, i, int(H));
            auto& vec = heads[hh];
            if (vec.size() < 64 || vec.back() != uint32_t(i)) vec.push_back(uint32_t(i));
        }
        if (bestL >= opt.minPattern) {
            // repeat extension: identical blocks spaced by a constant span
            int64_t span = 0;
            uint32_t reps = 1;
            if (i + bestL < n) span = events[i + bestL].timeUs - events[i].timeUs;
            while (i + (size_t(reps) + 1) * bestL <= n) {
                size_t b = i + size_t(reps) * bestL;
                if (reps == 1) {
                    span = events[b].timeUs - events[i].timeUs;
                } else if (events[b].timeUs - events[b - bestL].timeUs != span) {
                    break;
                }
                if (!firstEq(events[i], events[b])) break;
                int pm = pitchMode(events, i, bestL);
                if (pm < 0 || pitchMode(events, b, bestL) != pm) break;
                bool ok = true;
                for (size_t k = 1; k < bestL; ++k)
                    if (!(sigAt(events, i + k) == sigAt(events, b + k))) { ok = false; break; }
                // Repeats share one pitch/lane origin, so pitch and lane must
                // be identical (not just equally shaped) in every block;
                // transposed copies become separate instantiations instead.
                for (size_t k = 0; ok && k < bestL; ++k)
                    if (events[b + k].pitch != events[i + k].pitch ||
                        events[b + k].lane != events[i + k].lane) { ok = false; break; }
                if (!ok) break;
                ++reps;
            }
            if (litStart < i) plans.push_back({litStart, uint32_t(i - litStart), -1, 0, 0});
            int64_t lastRel = events[i + bestL - 1].timeUs - events[i].timeUs;
            int64_t patSpan = reps > 1 ? span : lastRel;
            uint32_t pid = internPattern(i, bestL, patSpan);
            plans.push_back({i, uint32_t(bestL) * reps, int32_t(pid), reps, uint32_t(bestL)});
            i += bestL * reps;
            litStart = i;
            continue;
        }
        ++i;
    }
    if (litStart < n) plans.push_back({litStart, uint32_t(n - litStart), -1, 0, 0});

    // Unique stored notes: the pattern table holds each template once.
    // Chunk literals are stored once too but are not part of the pattern
    // table, so they are not counted here (literalEvents covers them).
    uint64_t uniqEv = 0, uniqNotes = 0;
    for (const Tmpl& t : tmpls) {
        uniqEv += t.len;
        for (size_t k = t.start; k < t.start + t.len; ++k) {
            const Event& e = events[k];
            uniqNotes += e.stack ? e.stack : 1;
        }
    }

    // ---- pattern table --------------------------------------------------
    std::vector<PatternRec> patterns(tmpls.size());
    std::vector<char> patSection;
    {
        Buf pb;
        pb.u32(uint32_t(tmpls.size()));
        for (size_t id = 0; id < tmpls.size(); ++id) {
            const Tmpl& t = tmpls[id];
            Buf stream;
            stream.u32(1);  // one op: the literal-relative run
            Buf op;
            writeLiteralRel(op, &events[t.start], t.len, events[t.start].timeUs,
                            t.hasPitch ? events[t.start].pitch : 0,
                            events[t.start].lane);
            stream.raw(op.b.data(), op.b.size());
            pb.u64(uint64_t(t.spanUs));
            pb.u8(t.hasPitch ? 1 : 0);
            pb.u32(uint32_t(stream.b.size()));
            patterns[id].spanUs = uint64_t(t.spanUs);
            patterns[id].hasPitch = t.hasPitch;
            patterns[id].off = uint32_t(pb.b.size());
            patterns[id].len = uint32_t(stream.b.size());
            pb.raw(stream.b.data(), stream.b.size());
        }
        uint32_t crc = crcOf(pb.b.data(), pb.b.size());
        pb.u32(crc);
        patSection = std::move(pb.b);
    }

    // ---- affine-run extraction (opt.affine -> op 5) ----------------------
    // Each literal plan is rescanned for runs whose time field is an
    // arithmetic progression; other fields go AP when kink-free and
    // literal-column otherwise. A deflated-size benefit gate keeps
    // affine from ever growing the file.
    std::vector<AffineDesc> affDescs;
    uint64_t affineEvents = 0;
    if (opt.affine && n) {
        std::vector<Plan> merged;
        merged.reserve(plans.size());
        for (const Plan& pl : plans) {
            if (pl.patId >= 0 || pl.evCount < opt.minAffine) {
                merged.push_back(pl);
                continue;
            }
            const size_t base = pl.evStart;
            const auto hits = findAffineRuns(events.data() + base, pl.evCount,
                                             opt, opt.chunkEvents, affDescs);
            size_t cur = 0;
            for (const AffineHit& h : hits) {
                if (h.start > cur)
                    merged.push_back({base + cur, uint32_t(h.start - cur),
                                      -1, 0, 0, 0});
                merged.push_back({base + h.start, h.len, -2, 0, 0, h.desc});
                affineEvents += h.len;
                cur = h.start + h.len;
            }
            if (cur < pl.evCount)
                merged.push_back({base + cur, uint32_t(pl.evCount - cur),
                                  -1, 0, 0, 0});
        }
        plans = std::move(merged);
    }

    // ---- chunk packing --------------------------------------------------
    std::vector<ChunkOut> chunks;
    chunks.push_back(ChunkOut{});
    uint64_t expandedTotal = 0;
    uint64_t literalEvents = 0;

    auto sealChunk = [&]() {
        ChunkOut& c = chunks.back();
        if (c.opCount == 0) return;
        // payload = u32 opCount + ops + u64 expandedCount
        Buf final;
        final.u32(c.opCount);
        final.raw(c.payload.b.data(), c.payload.b.size());
        final.u64(c.expanded);
        c.payload = std::move(final);
        chunks.push_back(ChunkOut{});
    };

    for (const Plan& pl : plans) {
        if (pl.patId == -2) {
            const AffineDesc& d = affDescs[pl.affId];
            size_t pos = pl.evStart;
            size_t left = pl.evCount;
            while (left) {
                ChunkOut& c = chunks.back();
                size_t room = opt.chunkEvents - std::min<uint64_t>(c.expanded, opt.chunkEvents);
                if (room == 0) { sealChunk(); continue; }
                size_t take = std::min<size_t>(room, left);
                if (c.opCount == 0) {
                    c.firstEvent = expandedTotal;
                    c.firstTimeUs = events[pos].timeUs;
                }
                writeAffineOp(c.payload, d, uint32_t(pos - pl.evStart),
                              uint32_t(take));
                c.opCount++;
                c.expanded += uint32_t(take);
                c.lastTimeUs = events[pos + take - 1].timeUs;
                expandedTotal += take;
                pos += take;
                left -= take;
                if (c.expanded >= opt.chunkEvents) sealChunk();
            }
        } else if (pl.patId < 0) {
            size_t pos = pl.evStart;
            size_t left = pl.evCount;
            while (left) {
                ChunkOut& c = chunks.back();
                size_t room = opt.chunkEvents - std::min<uint64_t>(c.expanded, opt.chunkEvents);
                if (room == 0) { sealChunk(); continue; }
                size_t take = std::min<size_t>(room, left);
                if (c.opCount == 0) {
                    c.firstEvent = expandedTotal;
                    c.firstTimeUs = events[pos].timeUs;
                }
                writeLiteralAbs(c.payload, events.data(), take, pos);
                c.opCount++;
                c.expanded += uint32_t(take);
                c.lastTimeUs = events[pos + take - 1].timeUs;
                expandedTotal += take;
                literalEvents += take;
                pos += take;
                left -= take;
                if (c.expanded >= opt.chunkEvents) sealChunk();
            }
        } else {
            const Tmpl& t = tmpls[size_t(pl.patId)];
            uint32_t perInst = pl.patLen;
            uint32_t repsLeft = pl.repCount;
            int64_t anchor = events[pl.evStart].timeUs;
            while (repsLeft) {
                ChunkOut& c = chunks.back();
                size_t room = opt.chunkEvents - std::min<uint64_t>(c.expanded, opt.chunkEvents);
                uint32_t fit = uint32_t(room / perInst);
                uint32_t use = std::min(fit, repsLeft);
                if (use == 0) {
                    if (c.expanded != 0) { sealChunk(); continue; }
                    use = 1;  // a single instance may exceed the target size
                }
                if (c.opCount == 0) {
                    c.firstEvent = expandedTotal;
                    c.firstTimeUs = anchor;
                }
                // Origins come from THIS run (pl.evStart), not the deduped
                // template: pitch/lane rels are equal by construction, the
                // absolute origins differ per instantiation.
                writeInst(c.payload, uint32_t(pl.patId), use, anchor,
                          t.hasPitch ? events[pl.evStart].pitch : 0,
                          events[pl.evStart].lane);
                c.opCount++;
                c.expanded += use * perInst;
                c.lastTimeUs = anchor + int64_t(use - 1) * t.spanUs + t.lastRelUs;
                expandedTotal += uint64_t(use) * perInst;
                anchor += int64_t(use) * t.spanUs;
                repsLeft -= use;
                if (c.expanded >= opt.chunkEvents) sealChunk();
            }
        }
    }
    sealChunk();
    if (!chunks.empty() && chunks.back().opCount == 0) chunks.pop_back();

    if (expandedTotal != n) {
        err = "internal encoder error: expansion mismatch";
        return false;
    }

    const bool ok = writeRaidDone(path, patSection, chunks, n, literalEvents,
                                  patterns.size(), uniqEv, uniqNotes, metaJson,
                                  opt, statsOut, err);
    if (ok && statsOut) statsOut->affineEvents = affineEvents;
    return ok;
}

// ------------------------------------------------------ affine transcode --

namespace {

// Decodes one kOpLiteralAbs op body into events — cur is positioned just
// after the kind byte and is left at the op's end. Mirrors emitLiteral's
// absolute path field-for-field (the transcode re-encodes what the decoder
// would have produced, so the two must agree exactly).
bool decodeLiteralAbsEvents(Cur& cur, std::vector<Event>& out,
                            std::string& err) {
    const uint32_t n = uint32_t(cur.u32());
    if (!cur.ok || n == 0 || n > (1u << 24)) { err = "bad literal count"; return false; }
    out.resize(n);
    int64_t t = cur.zig();
    if (!cur.ok || t < 0) { err = "truncated literal"; return false; }
    out[0].timeUs = t;
    for (uint32_t k = 1; k < n; ++k) {
        const uint64_t d = cur.var();
        if (!cur.ok || !addTime(t, d, err)) { err = "truncated literal"; return false; }
        out[k].timeUs = t;
    }
    for (uint32_t k = 0; k < n; ++k) {
        const uint64_t v = cur.var();
        if (!cur.ok || v > 0xFFFFFFFFull) { err = "truncated literal"; return false; }
        out[k].lengthUs = uint32_t(v);
    }
    for (uint32_t k = 0; k < n; ++k) {
        const int64_t p = cur.zig();
        if (!cur.ok || p < -kFieldBound || p > kFieldBound) { err = "pitch out of range"; return false; }
        const int64_t pv = p - 1;
        if (pv < -1 || pv > 0x0FFFFFFF) { err = "pitch out of range"; return false; }
        out[k].pitch = int32_t(pv);
    }
    for (uint32_t k = 0; k < n; ++k) {
        const int64_t l = int64_t(cur.var());
        if (!cur.ok || l < -kFieldBound || l > kFieldBound || l < 0 || l > 255) {
            err = "lane out of range"; return false;
        }
        out[k].lane = uint8_t(l);
    }
    for (uint32_t k = 0; k < n; ++k) {
        const uint64_t a = cur.var();
        if (!cur.ok || a > 0x3FF) { err = "bad note attr"; return false; }
        out[k].side = uint8_t(a & 1);
        out[k].kind = uint8_t((a >> 1) & 1);
        out[k].flags = uint8_t((a >> 2) & 0xFF);
    }
    for (uint32_t k = 0; k < n; ++k) {
        const uint64_t v = cur.var();
        if (!cur.ok || v > 0xFFFF) { err = "bad note type"; return false; }
        out[k].type = uint16_t(v);
    }
    for (uint32_t k = 0; k < n; ++k) {
        const uint64_t v = cur.var();
        if (!cur.ok || v > 0xFFFF) { err = "bad note stack"; return false; }
        out[k].stack = uint16_t(v);
        if (out[k].stack == 0) out[k].stack = 1;
    }
    return true;
}

// Skips one non-literal op body (cur positioned after the kind byte) so
// the transcode can copy it through byte-identical. Returns false with err
// on malformed input — the file would fail decode anyway.
bool skipChunkOp(Cur& cur, uint8_t kind, std::string& err) {
    switch (kind) {
        case kOpPattern:
            (void)cur.u32(); (void)cur.u32();
            for (int i = 0; i < 3; ++i) (void)cur.zig();
            break;
        case kOpBurst:
            (void)cur.u32(); (void)cur.u32();
            for (int i = 0; i < 4; ++i) (void)cur.zig();
            break;
        case kOpGroup: {
            const uint32_t nEnt = uint32_t(cur.u32());
            if (!cur.ok || nEnt == 0 || nEnt > 4096) { err = "bad group count"; return false; }
            for (uint32_t i = 0; i < nEnt; ++i) {
                (void)cur.u32(); (void)cur.u32();
                for (int j = 0; j < 5; ++j) (void)cur.zig();
            }
            break;
        }
        case kOpAffine: {
            const uint32_t n = uint32_t(cur.u32());
            if (!cur.ok || n == 0 || n > uint32_t(kMaxChunkExpand)) {
                err = "bad affine count"; return false;
            }
            AffineSpec s;
            if (!readAffineSpec(cur, s, n, nullptr, err)) return false;
            break;
        }
        default:
            err = "unexpected op in chunk payload";
            return false;
    }
    if (!cur.ok) { err = "truncated op"; return false; }
    return true;
}

}  // namespace

bool transcodeAffine(const std::string& in, const std::string& out,
                     const EncodeOptions& opt, Info* statsOut,
                     std::string& err) {
    err.clear();
    Reader rd;
    if (!rd.open(in, err)) return false;
    const Info inInfo = rd.info();
    const uint64_t nc = inInfo.chunkCount;
    std::vector<char> patSection;
    if (!rd.patternBlob(patSection, err)) { rd.close(); return false; }
    const std::string meta = rd.metaJson();
    std::vector<EmbeddedAsset> assets;
    const bool assetsOk = rd.embeddedAssets(assets, err);

    std::vector<ChunkOut> chunks;
    std::vector<AffineDesc> affDescs;
    uint64_t literalEvents = 0, affineEvents = 0, expandedTotal = 0;
    bool failed = false;
    for (uint64_t i = 0; i < nc && !failed; ++i) {
        std::vector<char> payload;
        if (!rd.chunkPayloadRaw(size_t(i), payload, err)) { failed = true; break; }
        if (payload.size() < 12) { err = "bad chunk payload"; failed = true; break; }
        const char* const trailer = payload.data() + payload.size() - 8;
        const char* const opsEnd = trailer;
        Cur cur{payload.data(), opsEnd};
        const uint32_t opCount = cur.u32();
        if (!cur.ok || opCount == 0 || opCount > (1u << 22)) {
            err = "bad op count"; failed = true; break;
        }
        Buf body;
        uint32_t newOps = 0;
        bool changed = false;
        std::vector<Event> evs;
        for (uint32_t o = 0; o < opCount; ++o) {
            const char* const opStart = cur.p;
            const uint8_t kind = cur.u8();
            if (!cur.ok) { err = "truncated op"; failed = true; break; }
            if (kind == kOpLiteralAbs) {
                evs.clear();
                if (!decodeLiteralAbsEvents(cur, evs, err)) { failed = true; break; }
                // Each hit becomes one op-5 (no chunk packing here, so no
                // split margin — eventsPerOp = UINT32_MAX).
                const auto hits = findAffineRuns(evs.data(), evs.size(), opt,
                                                 UINT32_MAX, affDescs);
                if (hits.empty()) {
                    body.raw(opStart, size_t(cur.p - opStart));
                    ++newOps;
                    literalEvents += evs.size();
                } else {
                    changed = true;
                    size_t c0 = 0;
                    for (const AffineHit& h : hits) {
                        if (h.start > c0) {
                            writeLiteralAbs(body, evs.data(), h.start - c0, c0);
                            literalEvents += h.start - c0;
                            ++newOps;
                        }
                        writeAffineOp(body, affDescs[h.desc], 0, h.len);
                        affineEvents += h.len;
                        ++newOps;
                        c0 = h.start + h.len;
                    }
                    if (c0 < evs.size()) {
                        writeLiteralAbs(body, evs.data(), evs.size() - c0, c0);
                        literalEvents += evs.size() - c0;
                        ++newOps;
                    }
                }
            } else if (kind == kOpLiteralRel) {
                err = "relative literal outside a pattern"; failed = true; break;
            } else {
                if (!skipChunkOp(cur, kind, err)) {
                    err = "chunk " + std::to_string(i) + " op " +
                          std::to_string(o) + " kind " + std::to_string(kind) +
                          ": " + err;
                    failed = true; break;
                }
                body.raw(opStart, size_t(cur.p - opStart));
                ++newOps;
            }
        }
        if (failed) break;
        if (cur.p != opsEnd || !cur.ok) { err = "chunk payload size mismatch"; failed = true; break; }
        // Re-seal: u32 opCount + ops + u64 expanded trailer (copied — the
        // rewrite preserves every event, so the count is unchanged).
        ChunkOut co;
        if (!changed) {
            // Nothing was rewritten: reuse the original payload bytes.
            co.payload.b.assign(payload.begin(), payload.end());
            co.opCount = opCount;
        } else {
            Buf final;
            final.u32(newOps);
            final.raw(body.b.data(), body.b.size());
            final.raw(trailer, 8);
            // Per-chunk guarantee: keep whichever payload deflates smaller,
            // so the transcode can never grow a chunk (deflate context makes
            // per-op gate estimates slightly optimistic at the margins).
            if (storedSizeOf(final.b, opt.compressLevel) <
                storedSizeOf(payload, opt.compressLevel)) {
                co.payload = std::move(final);
                co.opCount = newOps;
            } else {
                co.payload.b.assign(payload.begin(), payload.end());
                co.opCount = opCount;
            }
        }
        Cur tc{trailer, trailer + 8};
        co.expanded = uint32_t(tc.u64());
        int64_t fUs = 0, lUs = 0;
        if (!rd.chunkTimeRange(size_t(i), fUs, lUs)) {
            err = "chunk time range unavailable"; failed = true; break;
        }
        co.firstEvent = expandedTotal;
        co.firstTimeUs = fUs;
        co.lastTimeUs = lUs;
        expandedTotal += co.expanded;
        chunks.push_back(std::move(co));
    }
    rd.close();
    if (failed) return false;
    if (!assetsOk) { err = "embedded assets unreadable"; return false; }

    const bool ok = writeRaidDone(out, patSection, chunks, inInfo.logicalEvents,
                                  literalEvents, inInfo.patternCount,
                                  inInfo.uniqueEvents, inInfo.uniqueNotes,
                                  meta, opt, statsOut, err);
    if (!ok) return false;
    if (!assets.empty()) {
        std::string aerr;
        if (!embedAssets(out, assets, aerr)) {
            err = "assets trailer: " + aerr;
            return false;
        }
    }
    if (statsOut) statsOut->affineEvents = affineEvents;
    return true;
}

bool writeRaidDoc(const std::string& path, const std::vector<char>& patSection,
                  std::vector<DocChunkOut>& chunks, uint64_t logicalEvents,
                  uint64_t literalEvents, uint64_t uniqueEvents,
                  uint64_t uniqueNotes, std::string_view metaJson,
                  const EncodeOptions& opt, Info* statsOut, std::string& err) {
    err.clear();
    if (opt.chunkEvents == 0 || opt.chunkEvents > uint32_t(kMaxChunkExpand) ||
        opt.compressLevel < 1 || opt.compressLevel > 10) {
        err = "invalid encode options";
        return false;
    }
    if (patSection.size() < 8) { err = "empty pattern section"; return false; }
    std::vector<ChunkOut> outs;
    outs.reserve(chunks.size());
    for (const DocChunkOut& d : chunks) {
        if (d.payload.size() < 12 || d.expanded == 0 ||
            d.expanded > uint32_t(kMaxChunkExpand) || d.opCount == 0) {
            err = "bad editor chunk";
            return false;
        }
        ChunkOut c;
        c.payload.b.assign(d.payload.begin(), d.payload.end());
        c.firstEvent = d.firstEvent;
        c.firstTimeUs = d.firstTimeUs;
        c.lastTimeUs = d.lastTimeUs;
        c.expanded = d.expanded;
        c.opCount = d.opCount;
        outs.push_back(std::move(c));
    }
    // patternCount is encoded in the pattern section itself; parse it back
    // so the header stays consistent with what readers will see.
    Cur pc{patSection.data(), patSection.data() + patSection.size()};
    const uint64_t patternCount = pc.u32();
    if (!pc.ok) { err = "bad pattern section"; return false; }
    return writeRaidDone(path, patSection, outs, logicalEvents, literalEvents,
                         patternCount, uniqueEvents, uniqueNotes, metaJson,
                         opt, statsOut, err);
}

// ------------------------------------------------------- FL Studio ------

// Largest event count one pattern-instance op may expand to. Chunks reject
// expansions beyond kMaxChunkExpand, so FL patterns are cut into blocks well
// under that bound; each block becomes its own pattern-table definition.
constexpr uint32_t kFlpBlockEvents = 3000000;

bool writeRaidFlp(const std::string& path, const FlpProject& project,
                  const EncodeOptions& opt, Info* statsOut, std::string& err,
                  std::string_view opponentName, std::string_view playerName) {
    err.clear();
    if (opt.chunkEvents == 0 || opt.chunkEvents > uint32_t(kMaxChunkExpand) ||
        opt.compressLevel < 1 || opt.compressLevel > 10) {
        err = "invalid encode options";
        return false;
    }
    const double bpm = (project.bpm > 0 ? project.bpm : 120.0) * flpBpmScale(project);
    const double usPerTick = 60000000.0 / (bpm * double(project.ppqn));

    // ---- chart events per FL pattern (pattern-local microseconds) --------
    std::unordered_map<int, std::vector<Event>> patEvents;
    auto eventsFor = [&](int num) -> const std::vector<Event>* {
        auto it = patEvents.find(num);
        if (it != patEvents.end()) return it->second.empty() ? nullptr : &it->second;
        Chart c;
        std::string cerr;
        if (!flpToChart(project, num, c, cerr)) {
            patEvents.emplace(num, std::vector<Event>{});
            return nullptr;
        }
        auto r = patEvents.emplace(num, chartEvents(c));
        return r.first->second.empty() ? nullptr : &r.first->second;
    };

    // ---- clips on the timeline -------------------------------------------
    // A playlist clip shows a WINDOW of its pattern: FL trims clips at
    // record +24 (start offset) so the visible content is pattern-local
    // [offUs, offUs+lenUs), not always [0, len). Clips longer than the
    // pattern's loop period play it cyclically: cycle k is the pattern
    // rotated by (offUs mod period), i.e. pattern note t sounds at clip-local
    // (t - off) mod period + k*period.
    struct Seg {
        int pattern = 0;
        int64_t baseUs = 0;     // absolute time where local loUs maps
        int64_t loUs = 0;       // window start in segment-local pattern time
        int64_t hiUs = 0;       // window end, exclusive
        int track = 0;
        int64_t rotShift = -1;  // >=0: rotated cycle, shift = offUs mod period
    };
    // Loop period per pattern in microseconds: the declared length when
    // the file carries it (event 164), else the content extent rounded up
    // to a whole bar - FL's effective repeat unit for playlist clips.
    const uint64_t barTicks = project.timeSigDen > 0
        ? uint64_t(project.timeSigNum) * uint64_t(project.ppqn) * 4 / uint64_t(project.timeSigDen)
        : 0;
    std::unordered_map<int, uint64_t> patPeriodUs;
    for (const FlpPattern& fp : project.patterns) {
        // Loop length: a declared pattern length wins unless it overhangs
        // the content; otherwise the pattern ends at the bar-cell holding
        // its last note ONSET - trailing empty space after the final note
        // (and duration tails ringing past the loop point) is not part of
        // the duration. Rounding note END+duration up a whole cell used to
        // inflate every loop by up to a full bar of phantom time.
        uint64_t lastStart = 0, maxEnd = 0;
        for (const FlpNote& n : fp.notes) {
            lastStart = std::max<uint64_t>(lastStart, uint64_t(n.time));
            maxEnd = std::max<uint64_t>(maxEnd, uint64_t(n.time) + uint64_t(n.duration));
        }
        uint64_t contentTicks = 0;
        if (barTicks)
            contentTicks = lastStart ? (lastStart + barTicks - 1) / barTicks * barTicks : barTicks;
        else
            contentTicks = maxEnd;
        uint64_t ticks = fp.lengthTicks;
        if (!ticks || (contentTicks && ticks > contentTicks)) ticks = contentTicks;
        if (ticks && !fp.notes.empty())
            patPeriodUs[fp.number] = uint64_t(std::llround(double(ticks) * usPerTick));
    }

    std::vector<Seg> segs;
    for (const FlpPlaylistItem& it : project.playlist) {
        if (it.muted || it.pattern <= 0 || it.startTick < 0) continue;
        const int64_t startUs = int64_t(std::llround(it.startTick * usPerTick));
        const uint64_t lenUs = uint64_t(std::llround(it.lengthTicks * usPerTick));
        const int64_t offUs = int64_t(std::llround(double(it.offsetTicks) * usPerTick));
        // A clip longer than its pattern loops in FL Studio: each cycle is a
        // segment playing the pattern rotated by the clip's offset (defs are
        // shared per rotation+window, so the pattern data is still stored once).
        const auto perIt = patPeriodUs.find(it.pattern);
        const uint64_t periodUs = perIt != patPeriodUs.end() ? perIt->second : 0;
        if (periodUs > 0 && lenUs > periodUs) {
            int64_t sMod = offUs % int64_t(periodUs);
            if (sMod < 0) sMod += int64_t(periodUs);
            const int64_t rot = sMod > 0 ? sMod : -1;
            int64_t t = startUs;
            uint64_t rem = lenUs;
            while (rem > 0) {
                const uint64_t w = std::min(rem, periodUs);
                // rot >= 0: rotated cycle, window [0, w) of the rotated events.
                // rot < 0 with lo=0: the unrotated first period (sMod == 0).
                segs.push_back({it.pattern, t, 0, int64_t(w), it.track, rot});
                t += int64_t(periodUs);
                rem -= w;
            }
        } else {
            segs.push_back({it.pattern, startUs, offUs, offUs + int64_t(lenUs), it.track, -1});
        }
    }
    if (segs.empty() && project.playlist.empty()) {
        // No usable arrangement: lay every pattern that charts notes end to end.
        std::vector<const FlpPattern*> order;
        for (const FlpPattern& p : project.patterns)
            if (eventsFor(p.number)) order.push_back(&p);
        std::sort(order.begin(), order.end(),
                  [](const FlpPattern* a, const FlpPattern* b) { return a->number < b->number; });
        int64_t tUs = 0;
        for (const FlpPattern* p : order) {
            const std::vector<Event>& ev = *eventsFor(p->number);
            const int64_t len = int64_t(ev.back().timeUs) + 1;  // content end
            segs.push_back({p->number, tUs, 0, len, 0, -1});
            tUs += len;
        }
    }
    std::sort(segs.begin(), segs.end(), [](const Seg& a, const Seg& b) {
        if (a.baseUs != b.baseUs) return a.baseUs < b.baseUs;
        if (a.track != b.track) return a.track < b.track;
        return a.pattern < b.pattern;
    });

    // ---- pattern-table definitions ---------------------------------------
    // One def per (pattern, effective window): the pattern's chart events
    // inside the clip's time window, cut into <= kFlpBlockEvents blocks.
    // Clips sharing a pattern and effective length share the same defs.
    struct Def {
        Buf ops;                 // u32 opCount(=1) + one literal-rel op
        uint64_t spanUs = 0;     // last event time - first event time
        int64_t originUs = 0;    // pattern-local time of the first event
        int32_t originLane = 0;  // lane of the first event (instance lane origin)
        uint32_t count = 0;      // expanded events per instance
        uint64_t sideP = 0, sideO = 0;
        const std::vector<Event>* src = nullptr;  // pattern events this block covers
        size_t srcBegin = 0, srcEnd = 0;          // index range inside *src
    };
    std::vector<Def> defs;
    // A DefRef ties one clip window's block to its canonical pattern def.
    // Blocks whose literal payload is byte-identical share the Def (and its
    // pattern-table slot) while keeping their own source range and origin —
    // anchor/lane compensation happens per instance at group-emit time.
    struct DefRef {
        uint32_t def = 0;
        const std::vector<Event>* src = nullptr;
        size_t srcBegin = 0, srcEnd = 0;
        int64_t originUs = 0;
        int32_t originLane = 0;
    };
    // Canonical dedup: hash literal payloads, verify byte equality — a hash
    // hit alone never merges patterns.
    std::unordered_map<uint64_t, std::vector<uint32_t>> canonIdx;
    auto fnv1a = [](const std::vector<char>& b) {
        uint64_t h = 1469598103934665603ull;
        for (char c : b) { h ^= uint8_t(c); h *= 1099511628211ull; }
        return h;
    };
    // Defs are shared per (pattern, rotation, window): clips with the same
    // trim window point at the same table entries.
    std::map<std::tuple<int, int64_t, int64_t, int64_t>, std::vector<DefRef>> winDefs;

    // Rotated views for looping clips: pattern note t -> (t - shift) mod
    // period, re-sorted. std::map nodes keep the vectors' addresses stable
    // for Def::src pointers. shift 0 returns the unrotated events.
    std::map<std::pair<int, int64_t>, std::vector<Event>> rotCache;
    auto rotSrc = [&](int pattern, int64_t shift) -> const std::vector<Event>* {
        const auto perIt = patPeriodUs.find(pattern);
        const int64_t period = perIt != patPeriodUs.end() ? int64_t(perIt->second) : 0;
        if (shift <= 0 || period <= 0) return eventsFor(pattern);
        const auto key = std::make_pair(pattern, shift);
        auto it = rotCache.find(key);
        if (it != rotCache.end()) return it->second.empty() ? nullptr : &it->second;
        const std::vector<Event>* ev = eventsFor(pattern);
        if (!ev) {
            rotCache.emplace(key, std::vector<Event>{});
            return nullptr;
        }
        std::vector<Event> r;
        r.reserve(ev->size());
        for (const Event& e : *ev) {
            Event e2 = e;
            int64_t t = (e.timeUs - shift) % period;
            if (t < 0) t += period;
            e2.timeUs = t;
            r.push_back(e2);
        }
        std::stable_sort(r.begin(), r.end(),
                         [](const Event& a, const Event& b) { return a.timeUs < b.timeUs; });
        auto res = rotCache.emplace(key, std::move(r));
        return res.first->second.empty() ? nullptr : &res.first->second;
    };

    // Index range of events with timeUs in [lo, hi); events are time-sorted.
    auto windowRange = [](const std::vector<Event>& ev, int64_t lo, int64_t hi,
                          size_t& n0, size_t& n1) {
        const auto cmp = [](const Event& e, int64_t t) { return e.timeUs < t; };
        n0 = size_t(std::lower_bound(ev.begin(), ev.end(), lo, cmp) - ev.begin());
        n1 = size_t(std::lower_bound(ev.begin(), ev.end(), hi, cmp) - ev.begin());
    };

    auto defsFor = [&](const Seg& s) -> const std::vector<DefRef>* {
        const std::vector<Event>* ev =
            s.rotShift >= 0 ? rotSrc(s.pattern, s.rotShift) : eventsFor(s.pattern);
        if (!ev) return nullptr;
        size_t n0 = 0, n1 = 0;
        windowRange(*ev, s.loUs, s.hiUs, n0, n1);
        if (n1 <= n0) return nullptr;
        const auto key = std::make_tuple(s.pattern, s.rotShift, s.loUs, s.hiUs);
        auto it = winDefs.find(key);
        if (it != winDefs.end()) return &it->second;
        std::vector<DefRef> ids;
        for (size_t b = n0; b < n1; b += kFlpBlockEvents) {
            const size_t e = std::min(b + size_t(kFlpBlockEvents), n1);
            Def d;
            d.count = uint32_t(e - b);
            d.src = ev;
            d.srcBegin = b;
            d.srcEnd = e;
            d.originUs = ev->at(b).timeUs;
            d.originLane = ev->at(b).lane;
            d.spanUs = uint64_t(ev->at(e - 1).timeUs - ev->at(b).timeUs);
            d.ops.u32(1);
            Buf op;
            writeLiteralRel(op, ev->data() + b, e - b, ev->at(b).timeUs, 0, ev->at(b).lane);
            d.ops.raw(op.b.data(), op.b.size());
            for (size_t k = b; k < e; ++k) {
                // Stack-weighted: one event stands for `stack` chart notes.
                if (ev->at(k).side == 1) d.sideP += ev->at(k).stack; else d.sideO += ev->at(k).stack;
            }
            // Canonical dedup: identical literal payloads decode to identical
            // relative event sequences, so they share one pattern-table slot.
            // Per-instance anchor/lane deltas (computed from srcBegin at emit
            // time) preserve exact placement — payload equality is verified
            // byte-for-byte, never trusted on hash alone.
            const uint64_t h = fnv1a(d.ops.b);
            uint32_t did = UINT32_MAX;
            auto& bucket = canonIdx[h];
            for (uint32_t cand : bucket) {
                const Def& cd = defs[cand];
                if (cd.spanUs == d.spanUs && cd.ops.b == d.ops.b) { did = cand; break; }
            }
            DefRef ref;
            ref.src = ev;
            ref.srcBegin = b;
            ref.srcEnd = e;
            ref.originUs = d.originUs;
            ref.originLane = d.originLane;
            if (did == UINT32_MAX) {
                did = uint32_t(defs.size());
                bucket.push_back(did);
                defs.push_back(std::move(d));
            }
            ref.def = did;
            ids.push_back(ref);
        }
        return &winDefs.emplace(key, std::move(ids)).first->second;
    };

    // Pre-build defs in segment order so pattern ids follow the arrangement.
    for (const Seg& s : segs) defsFor(s);

    // Unique stored notes: every def holds a playlist clip window's events,
    // so this counts exactly the notes that can sound. Pattern-resident
    // notes outside every clip window never reach a def - no ghosts.
    uint64_t uniqEv = 0, uniqNotes = 0, nRefs = 0;
    for (const auto& kv : winDefs)
        for (const DefRef& r : kv.second) {
            ++nRefs;
            uniqEv += defs[r.def].count;
            for (size_t k = r.srcBegin; k < r.srcEnd; ++k) {
                const Event& e = r.src->at(k);
                uniqNotes += e.stack ? e.stack : 1;
            }
        }
    std::fprintf(stderr, "[raidflp] defs prebuilt: %zu canonical, %llu instances\n",
                 defs.size(), (unsigned long long)nRefs);

    // ---- pattern section --------------------------------------------------
    Buf pb;
    pb.u32(uint32_t(defs.size()));
    for (const Def& d : defs) {
        pb.u64(d.spanUs);
        pb.u8(0);  // hasPitch: chart events carry no pitch transforms
        pb.u32(uint32_t(d.ops.b.size()));
        pb.raw(d.ops.b.data(), d.ops.b.size());
    }
    {
        Buf t;
        t.u32(crcOf(pb.b.data(), pb.b.size()));
        pb.raw(t.b.data(), t.b.size());
    }
    std::vector<char> patSection = std::move(pb.b);

    // ---- chunks ------------------------------------------------------------
    // Resolve each clip's defs and last event time; clips with no chart notes
    // drop out. Chunk index entries require non-overlapping, non-decreasing
    // time ranges, so clips are grouped into maximal sets whose event spans
    // overlap: single-clip groups keep pattern-instance ops, overlapping
    // groups merge into one time-sorted literal run (events interleave exactly
    // like the arrangement plays them).
    std::fprintf(stderr, "[raidflp] %zu segs, %zu canonical defs\n", segs.size(), defs.size());
    std::vector<const std::vector<DefRef>*> segIds(segs.size(), nullptr);
    std::vector<int64_t> segEndUs(segs.size(), 0);
    std::vector<size_t> active;
    for (size_t i = 0; i < segs.size(); ++i) {
        const Seg& s = segs[i];
        const std::vector<DefRef>* ids = defsFor(s);
        if (!ids || ids->empty()) continue;
        segIds[i] = ids;
        // Absolute end of the seg's events: base - lo + each block's local
        // [originUs, originUs+spanUs). Used to prune segs past a group's span.
        int64_t end = s.baseUs - s.loUs;
        for (const DefRef& r : *ids) {
            const Def& d = defs[r.def];
            end = std::max(end, s.baseUs - s.loUs + r.originUs + int64_t(d.spanUs));
        }
        segEndUs[i] = end;
        active.push_back(i);
    }

    std::vector<ChunkOut> chunks;
    chunks.push_back(ChunkOut{});
    uint64_t expandedTotal = 0, literalEvents = 0;
    uint64_t playerNotes = 0, opponentNotes = 0;
    int64_t maxEndUs = 0;

    auto sealChunk = [&]() {
        ChunkOut& c = chunks.back();
        if (c.opCount == 0) return;
        Buf final;
        final.u32(c.opCount);
        final.raw(c.payload.b.data(), c.payload.b.size());
        final.u64(c.expanded);
        c.payload = std::move(final);
        chunks.push_back(ChunkOut{});
    };

    auto emitInstance = [&](const Seg& s, const DefRef& r) {
        const Def& d = defs[r.def];
        const int64_t anchor = s.baseUs - s.loUs + r.originUs;
        for (;;) {
            ChunkOut& ch = chunks.back();
            const size_t room = opt.chunkEvents - std::min<uint64_t>(ch.expanded, opt.chunkEvents);
            if (size_t(d.count) <= room || ch.expanded == 0) {
                if (ch.opCount == 0) {
                    ch.firstEvent = expandedTotal;
                    ch.firstTimeUs = anchor;
                }
                writeInst(ch.payload, r.def, 1, anchor, 0, r.originLane);
                ch.opCount++;
                ch.expanded += d.count;
                ch.lastTimeUs = anchor + int64_t(d.spanUs);
                expandedTotal += d.count;
                literalEvents += d.count;
                playerNotes += d.sideP;
                opponentNotes += d.sideO;
                maxEndUs = std::max(maxEndUs, ch.lastTimeUs);
                return;
            }
            sealChunk();
        }
    };

    // One op-4 per def covering `copies` evenly spaced placements of the
    // same segment: copy r anchors strideUs after the previous one. Used
    // for runs of identical non-overlapping clips (pattern stacks).
    auto emitBurst = [&](const Seg& s, const std::vector<DefRef>& ids,
                         uint32_t copies, int64_t strideUs) {
        for (const DefRef& r : ids) {
            const Def& d = defs[r.def];
            int64_t anchor = s.baseUs - s.loUs + r.originUs;
            uint32_t left = copies;
            while (left) {
                ChunkOut& ch = chunks.back();
                const size_t room =
                    opt.chunkEvents - std::min<uint64_t>(ch.expanded, opt.chunkEvents);
                const uint32_t fit = d.count ? uint32_t(room / d.count) : 0;
                uint32_t use = std::min(fit, left);
                if (use == 0) {
                    if (ch.expanded != 0) { sealChunk(); continue; }
                    use = 1;  // a single copy may exceed the target size
                }
                if (ch.opCount == 0) {
                    ch.firstEvent = expandedTotal;
                    ch.firstTimeUs = anchor;
                }
                writeBurst(ch.payload, r.def, use, anchor, 0, r.originLane, strideUs);
                ch.opCount++;
                ch.expanded += uint64_t(use) * d.count;
                ch.lastTimeUs = anchor + int64_t(use - 1) * strideUs + int64_t(d.spanUs);
                expandedTotal += uint64_t(use) * d.count;
                literalEvents += uint64_t(use) * d.count;
                playerNotes += uint64_t(use) * d.sideP;
                opponentNotes += uint64_t(use) * d.sideO;
                maxEndUs = std::max(maxEndUs, ch.lastTimeUs);
                anchor += int64_t(use) * strideUs;
                left -= use;
                if (ch.expanded >= opt.chunkEvents) sealChunk();
            }
        }
    };

    std::fprintf(stderr, "[raidflp] %zu active segs\n", active.size());
    // Maximal overlap-connected groups over the active segment list.
    struct Grp { size_t b = 0, e = 0; };
    std::vector<Grp> groups;
    for (size_t g = 0; g < active.size();) {
        size_t h = g + 1;
        int64_t gEnd = segEndUs[active[g]];
        while (h < active.size() && segs[active[h]].baseUs < gEnd) {
            gEnd = std::max(gEnd, segEndUs[active[h]]);
            ++h;
        }
        groups.push_back({g, h});
        g = h;
    }
    std::fprintf(stderr, "[raidflp] %zu groups\n", groups.size());

    auto sameSeg = [](const Seg& a, const Seg& b) {
        return a.pattern == b.pattern && a.rotShift == b.rotShift &&
               a.loUs == b.loUs && a.hiUs == b.hiUs && a.track == b.track;
    };

    for (size_t gi = 0; gi < groups.size(); ++gi) {
        if ((gi & 0x3FF) == 0)
            std::fprintf(stderr, "[raidflp] group %zu/%zu\n", gi, groups.size());
        const size_t g = groups[gi].b, h = groups[gi].e;
        if (h - g == 1) {
            const size_t ai = active[g];
            // Runs of identical, non-overlapping, evenly spaced placements
            // (FL clip stacks, back-to-back loops) collapse into one op-4
            // burst per def: "play this table N times, stride S".
            size_t cnt = 1, nj = gi + 1;
            int64_t stride = 0;
            if (nj < groups.size() && groups[nj].e - groups[nj].b == 1 &&
                sameSeg(segs[ai], segs[active[groups[nj].b]])) {
                stride = segs[active[groups[nj].b]].baseUs - segs[ai].baseUs;
                ++cnt;
                ++nj;
                while (nj < groups.size() && groups[nj].e - groups[nj].b == 1) {
                    const Seg& sp = segs[active[groups[nj - 1].b]];
                    const Seg& sc = segs[active[groups[nj].b]];
                    if (!sameSeg(segs[ai], sc) || sc.baseUs - sp.baseUs != stride)
                        break;
                    ++cnt;
                    ++nj;
                }
                emitBurst(segs[ai], *segIds[ai], uint32_t(cnt), stride);
                gi = nj - 1;
                continue;
            }
            for (const DefRef& r : *segIds[ai]) emitInstance(segs[ai], r);
        } else {
            // Overlapping segments: merge their in-window events by absolute
            // time and store them as literal runs.
            // Overlapping segments: STREAM-merge their in-window events by
            // absolute time instead of materializing `merged`. A min-heap
            // over per-seg cursors yields exactly the order the old
            // stable_sort produced (timeUs, then segment order, then stream
            // position), feeds chunkEvents-sized windows, and records which
            // (seg, def-block) contributed to each window — memory stays
            // O(chunks + active segs), never O(group events).
            struct SStream {
                const std::vector<Event>* ev = nullptr;
                size_t n0 = 0, n1 = 0;     // window [n0, n1) inside ev
                int64_t shift = 0;        // seg-local -> absolute
                const std::vector<DefRef>* ids = nullptr;  // block refs, in order
                std::vector<GroupEntry> ge;  // per-def templates (no window yet)
            };
            std::vector<SStream> ss;
            ss.reserve(h - g);
            for (size_t x = g; x < h; ++x) {
                const size_t ai = active[x];
                const Seg& s = segs[ai];
                const std::vector<Event>* ev =
                    s.rotShift >= 0 ? rotSrc(s.pattern, s.rotShift) : eventsFor(s.pattern);
                if (!ev) continue;
                size_t n0 = 0, n1 = 0;
                windowRange(*ev, s.loUs, s.hiUs, n0, n1);
                if (n1 <= n0) continue;
                SStream st;
                st.ev = ev;
                st.n0 = n0;
                st.n1 = n1;
                st.shift = s.baseUs - s.loUs;
                st.ids = segIds[ai];
                st.ge.reserve(st.ids->size());
                for (const DefRef& r : *st.ids) {
                    GroupEntry t;
                    t.patternId = r.def;
                    t.anchorUs = st.shift + r.originUs;
                    t.laneDelta = r.originLane;
                    st.ge.push_back(t);
                }
                ss.push_back(std::move(st));
            }
            if (ss.empty()) continue;
            // Min-heap on (timeUs, seg order, stream index) reproduces the
            // old stable_sort order exactly: ties go to the earlier segment,
            // then the earlier event in that segment's window.
            struct HNode { int64_t t; uint32_t s, k; };
            struct HCmp {
                bool operator()(const HNode& a, const HNode& b) const {
                    return a.t > b.t || (a.t == b.t && (a.s > b.s || (a.s == b.s && a.k > b.k)));
                }
            };
            std::priority_queue<HNode, std::vector<HNode>, HCmp> pq;
            for (uint32_t i = 0; i < ss.size(); ++i)
                pq.push({ss[i].ev->at(ss[i].n0).timeUs + ss[i].shift, i, uint32_t(ss[i].n0)});
            // Per-seg "current def block" stamps: blkWin[s] == window counter
            // means blkIdx[s] is the block that last contributed this window.
            // Def blocks are contiguous kFlpBlockEvents slices of [n0, n1) in
            // id order, so a stream position k maps to block (k - n0)/K.
            std::vector<uint64_t> blkWin(ss.size(), 0);
            std::vector<uint32_t> blkIdx(ss.size(), 0);
            std::vector<std::pair<uint32_t, uint32_t>> contrib;
            uint64_t winIdx = 0;
            while (!pq.empty()) {
                ChunkOut& ch = chunks.back();
                const size_t room = opt.chunkEvents - std::min<uint64_t>(ch.expanded, opt.chunkEvents);
                if (room == 0) { sealChunk(); continue; }
                ++winIdx;
                const int64_t winLo = pq.top().t;
                contrib.clear();
                uint64_t take = 0, pNotes = 0, oNotes = 0;
                int64_t lastT = winLo;
                // Emit `room` events, then keep going while the next event
                // shares the last emitted timestamp (same-time run rule —
                // a window may never split events at one instant).
                for (;;) {
                    if (pq.empty()) break;
                    const HNode n = pq.top();
                    pq.pop();
                    SStream& st = ss[n.s];
                    const Event& e = st.ev->at(n.k);
                    lastT = e.timeUs + st.shift;
                    const uint32_t blk = uint32_t((n.k - st.n0) / kFlpBlockEvents);
                    if (blkWin[n.s] != winIdx || blkIdx[n.s] != blk) {
                        blkWin[n.s] = winIdx;
                        blkIdx[n.s] = blk;
                        contrib.emplace_back(n.s, blk);
                    }
                    if (e.side == 1) pNotes += e.stack; else oNotes += e.stack;
                    ++take;
                    const size_t nk = n.k + 1;
                    if (nk < st.n1)
                        pq.push({st.ev->at(nk).timeUs + st.shift, n.s, uint32_t(nk)});
                    if (take >= room && (pq.empty() || pq.top().t != lastT)) break;
                }
                const int64_t winHi = pq.empty() ? INT64_MAX : pq.top().t;
                // Emit group entries in segment-then-def order (same order
                // the old per-window seg scan produced).
                std::sort(contrib.begin(), contrib.end());
                std::vector<GroupEntry> ents;
                ents.reserve(contrib.size());
                for (const auto& [s, blk] : contrib) {
                    GroupEntry ge = ss[s].ge[blk];
                    ge.winLoUs = winLo;
                    ge.winHiUs = winHi;
                    ents.push_back(ge);
                }
                if (ents.empty()) continue;  // cannot happen; matches old skip
                if (ch.opCount == 0) {
                    ch.firstEvent = expandedTotal;
                    ch.firstTimeUs = winLo;
                }
                writeGroupOp(ch.payload, ents.data(), ents.size());
                ch.opCount++;
                ch.expanded += uint32_t(take);
                ch.lastTimeUs = lastT;
                playerNotes += pNotes;
                opponentNotes += oNotes;
                expandedTotal += take;
                literalEvents += take;
                maxEndUs = std::max(maxEndUs, ch.lastTimeUs);
                if (ch.expanded >= opt.chunkEvents) sealChunk();
            }
        }
    }
    sealChunk();

    if (expandedTotal == 0) {
        err = "no chart notes in the project";
        return false;
    }

    // ---- meta -------------------------------------------------------------
    Chart meta;
    meta.title = project.title;
    meta.opponent = std::string(opponentName);
    meta.player = std::string(playerName);
    meta.keys = 4;
    meta.speed = std::min(6.0, std::max(0.5, bpm / 50.0));
    meta.tempo.push_back({0.0, bpm, 0.0});
    meta.focus.push_back({0.0, 1});
    const double songMs = double(maxEndUs) / 1000.0;
    const double sectionMs = 4.0 * 60000.0 / bpm;
    for (double t = 0; t < songMs; t += sectionMs)
        meta.sections.push_back({t, true, false, false, 4.0, bpm});
    meta.lengthMs = songMs;
    meta.playerNotes = playerNotes;
    meta.opponentNotes = opponentNotes;
    meta.rawNoteCount = expandedTotal;
    const std::string mj = chartMetaJson(meta);

    return writeRaidDone(path, patSection, chunks, expandedTotal, literalEvents,
                         defs.size(), uniqEv, uniqNotes, mj, opt, statsOut, err);
}

// ------------------------------------------------------------ reading -----

namespace {

// Counting semaphore with a resizable permit count (decodes in flight).
struct Semaphore {
    std::mutex m;
    std::condition_variable cv;
    int total = 1, inUse = 0;
    explicit Semaphore(int n) : total(n) {}
    void setTotal(int n) {
        std::lock_guard<std::mutex> lk(m);
        total = n;
        if (n > inUse) cv.notify_all();
    }
    void acquire() {
        std::unique_lock<std::mutex> lk(m);
        cv.wait(lk, [&] { return inUse < total; });
        ++inUse;
    }
    void release() {
        {
            std::lock_guard<std::mutex> lk(m);
            --inUse;
        }
        cv.notify_one();
    }
    int inUseCount() {
        std::lock_guard<std::mutex> lk(m);
        return inUse;
    }
};

struct DecodeGuard {
    Semaphore& s;
    explicit DecodeGuard(Semaphore& sem) : s(sem) { s.acquire(); }
    ~DecodeGuard() { s.release(); }
    DecodeGuard(const DecodeGuard&) = delete;
};

}  // namespace

// ------------------------------------------------------ PendFmt2 ---------
// Format-2 pend element emitter — see raid.hpp / RUN_DESCRIPTOR_ABI.md v2.
// Buffers one timestamp span per side, classifies its (data,lengthMs)
// groups, and emits either literal records or one BLOCK element per span.

void PendFmt2::reset() {
    for (int s = 0; s < 2; ++s) {
        Side& S = sides[s];
        S.spanOpen = false;
        S.curTimeUs = 0;
        S.rec.clear();
        S.groups.clear();
        S.ord.clear();
        S.gmap.clear();
        S.callAccepted = 0;
        S.acceptedTotal = 0;
        S.elementsTotal = 0;
        S.callFull = false;
        S.repOpen = false;
        S.repBody.clear();
        S.repBaseUid.clear();
        S.repT0Ms = S.repDtMs = S.repUidStep = S.repLastTMs = 0;
        S.repCount = 0;
        S.repG = 0;
        S.prevSigOk = false;
        S.prevOrd.clear();
        S.prevEncs.clear();
        S.prevEncExc.clear();
        S.prevEncSeg.clear();
        S.prevGrp.clear();
    }
    encs.clear();
    encExc.clear();
    encSeg.clear();
    stackTouched.clear();
    stackCnt.clear();
}

void PendFmt2::beginCall() {
    for (int s = 0; s < 2; ++s) {
        sides[s].callAccepted = 0;
        sides[s].callFull = false;
    }
}

int PendFmt2::add(int sideIdx, int64_t timeUs, double data,
                  double lengthMs, double stack, double uid, size_t room,
                  std::vector<double>& out) {
    Side& S = sides[sideIdx];
    if (S.callFull || S.callAccepted >= room) {
        S.callFull = true;
        return 1;
    }
    if (S.spanOpen && timeUs != S.curTimeUs)
        flushSide(sideIdx, out, false);
    if (!S.spanOpen) {
        S.spanOpen = true;
        S.curTimeUs = timeUs;
        S.rec.clear();
        S.groups.clear();
        S.gmap.clear();
        S.ord.clear();
    }
    const size_t old = S.rec.size();
    S.rec.resize(old + 5);
    double* r = S.rec.data() + old;
    r[0] = double(timeUs) * 0.001;
    r[1] = data;
    r[2] = lengthMs;
    r[3] = stack;
    r[4] = uid;
    ++S.callAccepted;
    ++S.acceptedTotal;
    return 0;
}

void PendFmt2::flushAll(std::vector<double>& out0,
                        std::vector<double>& out1) {
    flushSide(0, out0, false);
    flushSide(1, out1, false);
    flushRepeat(0, out0);
    flushRepeat(1, out1);
}

void PendFmt2::flushAllLiteral(std::vector<double>& out0,
                               std::vector<double>& out1) {
    flushSide(0, out0, true);
    flushSide(1, out1, true);
    flushRepeat(0, out0);
    flushRepeat(1, out1);
}

// Classify one (data,lengthMs) group's stack + uid series into an
// EncGroup. Returns false when the group cannot be encoded — the whole
// span then falls back to literals (spec V7: never partial).
bool PendFmt2::classifyGroup(const Side& S, const Group& g, EncGroup& e) {
    const size_t n = g.pos.size();
    const double* rec = S.rec.data();
    auto st = [&](size_t i) -> double { return rec[g.pos[i] * 5 + 3]; };
    auto uid = [&](size_t i) -> double { return rec[g.pos[i] * 5 + 4]; };

    e.excCount = 0;
    e.excOff = 0;
    e.segCount = 0;
    e.segOff = 0;
    e.stackStep = 0;

    // Stack mode: CONST -> ARITH -> EXC (dominant const + sparse overrides).
    // All comparisons are exact — stacks are integer-valued doubles.
    const long long v0 = std::llround(st(0));
    bool allEqual = true;
    for (size_t i = 1; i < n; ++i) {
        if (std::llround(st(i)) != v0) { allEqual = false; break; }
    }
    if (allEqual) {
        e.stackMode = 1;
        e.stack0 = double(v0);
    } else {
        bool arith = n >= 2;
        const long long s0 = v0;
        long long step = 0;
        if (arith) {
            step = std::llround(st(1)) - s0;
            for (size_t i = 2; i < n; ++i) {
                if (std::llround(st(i)) != s0 + (long long)i * step) {
                    arith = false;
                    break;
                }
            }
        }
        if (arith) {
            e.stackMode = 2;
            e.stack0 = double(s0);
            e.stackStep = double(step);
        } else {
            // EXC: dominant constant base + sparse absolute overrides,
            // excCount <= max(4, count/8) (spec §3.1.1 sparsity bound).
            stackTouched.clear();
            for (size_t i = 0; i < n; ++i) {
                const uint32_t v = uint32_t(std::llround(st(i)));
                if (stackCnt[v] == 0) stackTouched.push_back(v);
                ++stackCnt[v];
            }
            uint32_t best = stackTouched[0];
            uint32_t bestN = 0;
            for (uint32_t v : stackTouched) {
                if (stackCnt[v] > bestN) { bestN = stackCnt[v]; best = v; }
            }
            for (uint32_t v : stackTouched) stackCnt[v] = 0;
            const size_t dev = n - size_t(bestN);
            if (dev > std::max<size_t>(4, n / 8)) return false;
            e.stackMode = 3;
            e.stack0 = double(best);
            const uint32_t excOff = uint32_t(encExc.size());
            for (size_t i = 0; i < n; ++i) {
                const double sv = st(i);
                if (sv != double(best)) {
                    encExc.push_back(double(i));
                    encExc.push_back(sv);
                }
            }
            e.excCount = uint32_t((encExc.size() - excOff) / 2);
            e.excOff = excOff;
        }
    }

    // UID piecewise-arithmetic segments, absolute re-anchor per segment
    // (absorbs global-index jumps). First segment must start at 0.
    const uint32_t segOff = uint32_t(encSeg.size());
    if (n == 1) {
        encSeg.push_back(uid(0));
        encSeg.push_back(uid(0));
        encSeg.push_back(0.0);
        e.segCount = 1;
    } else {
        size_t start = 0;
        double step = uid(1) - uid(0);
        for (size_t i = 2; i < n; ++i) {
            const double expect = uid(start) + double(i - start) * step;
            if (uid(i) != expect) {
                // Close [start, i-1); the new segment re-anchors at i-1 —
                // the last index that satisfied the old expectation — so
                // it has two points defining its own step.
                encSeg.push_back(double(start));
                encSeg.push_back(uid(start));
                encSeg.push_back(step);
                start = i - 1;
                step = uid(i) - uid(i - 1);
            }
        }
        encSeg.push_back(double(start));
        encSeg.push_back(uid(start));
        encSeg.push_back(step);
        e.segCount = uint32_t((encSeg.size() - segOff) / 3);
    }
    e.segOff = segOff;
    return e.segCount <= 8;
}

// Content signature of a pending span: hashes (data,lengthMs,stack) per
// record plus consecutive-uid deltas — everything the BLOCK body depends
// on except absolute uidAtStart values (patched by first-uid delta) and
// the span timestamp. 64-bit: a collision would corrupt one element;
// probability is ~1e-9 over a full dense song — accepted, same class of
// risk as the format's own exact-double assumptions.
static uint64_t spanSig(const std::vector<double>& rec, size_t n) {
    uint64_t h = 0x243F6A8885A308D3ull;
    auto mix = [&h](uint64_t v) {
        h ^= v + 0x9E3779B97F4A7C15ull + (h << 6) + (h >> 2);
    };
    for (size_t i = 0; i < n; ++i) {
        const double* r = rec.data() + i * 5;
        mix(std::bit_cast<uint64_t>(r[1]));
        mix(std::bit_cast<uint64_t>(r[2]));
        mix(std::bit_cast<uint64_t>(r[3]));
        if (i) mix(std::bit_cast<uint64_t>(r[4] - rec[(i - 1) * 5 + 4]));
    }
    return h;
}

void PendFmt2::flushSide(int si, std::vector<double>& out,
                         bool literalOnly) {
    Side& S = sides[si];
    const size_t n = S.rec.size() / 5;
    if (n == 0) {
        S.spanOpen = false;
        S.curTimeUs = 0;
        return;
    }
    if (stackCnt.empty()) stackCnt.assign(65536, 0);

    // Fast path: identical span content to the previous BLOCK span —
    // rebuild the element body from the cached classification with a
    // constant uidAtStart patch, skipping grouping/sort/classify.
    if (!literalOnly && S.prevSigOk && n == S.prevN) {
        if (spanSig(S.rec, n) == S.prevSig) {
            const double uidDelta = S.rec[4] - S.prevFirstUid;
            elemBody.clear();
            uint64_t elemDoubles = 3;
            for (uint32_t oi = 0; oi < S.prevOrd.size(); ++oi) {
                const uint32_t gi = S.prevOrd[oi];
                const Side::PrevGrp& pg = S.prevGrp[gi];
                const EncGroup& e = S.prevEncs[gi];
                elemBody.push_back(pg.data);
                elemBody.push_back(pg.lengthMs);
                elemBody.push_back(double(pg.count));
                elemBody.push_back(double(e.stackMode));
                elemBody.push_back(e.stack0);
                elemBody.push_back(e.stackStep);
                elemBody.push_back(double(e.excCount));
                for (uint32_t k = 0; k < e.excCount; ++k) {
                    elemBody.push_back(S.prevEncExc[e.excOff + 2 * k]);
                    elemBody.push_back(S.prevEncExc[e.excOff + 2 * k + 1]);
                }
                elemBody.push_back(double(e.segCount));
                for (uint32_t k = 0; k < e.segCount; ++k) {
                    const size_t o = e.segOff + 3 * k;
                    elemBody.push_back(S.prevEncSeg[o]);
                    elemBody.push_back(S.prevEncSeg[o + 1] + uidDelta);
                    elemBody.push_back(S.prevEncSeg[o + 2]);
                }
                elemDoubles += 8 + uint64_t(2) * e.excCount +
                               uint64_t(3) * e.segCount;
            }
            if (!(elemDoubles >= 5 * n ||
                  S.rec.back() >= 4503599627370496.0)) {
                ++spanSigHits;
                chainRepeat(si, out, elemBody, double(S.prevGrp.size()),
                            S.rec[0]);
                S.rec.clear();
                S.spanOpen = false;
                S.curTimeUs = 0;
                return;
            }
        }
    }

    ++spanSigSlow;
    // Group records by (data,lengthMs) — exact double equality.
    S.groups.clear();
    S.gmap.clear();
    S.ord.clear();
    encs.clear();
    encExc.clear();
    encSeg.clear();
    for (size_t i = 0; i < n; ++i) {
        const double* r = S.rec.data() + i * 5;
        const Key k{r[1], r[2]};
        auto it = S.gmap.find(k);
        uint32_t gi;
        if (it == S.gmap.end()) {
            gi = uint32_t(S.groups.size());
            S.gmap.emplace(k, gi);
            Group g;
            g.data = k.data;
            g.lengthMs = k.lengthMs;
            S.groups.push_back(std::move(g));
        } else {
            gi = it->second;
        }
        S.groups[gi].pos.push_back(uint32_t(i));
    }
    // Deterministic emission order: ascending (data,lengthMs).
    S.ord.resize(S.groups.size());
    for (uint32_t i = 0; i < S.ord.size(); ++i) S.ord[i] = i;
    std::sort(S.ord.begin(), S.ord.end(), [&](uint32_t a, uint32_t b) {
        const Group& A = S.groups[a];
        const Group& B = S.groups[b];
        return A.data != B.data ? A.data < B.data
                                : A.lengthMs < B.lengthMs;
    });

    // Classify every group; the span is all-or-nothing — one ineligible
    // group means literals for the whole span (spec V7).
    bool ok = !literalOnly;
    uint64_t elemDoubles = 3;  // tag + timeMs + G
    encs.resize(S.groups.size());
    if (ok) {
        for (size_t gi = 0; gi < S.groups.size(); ++gi) {
            if (!classifyGroup(S, S.groups[gi], encs[gi])) {
                ok = false;
                break;
            }
            const EncGroup& e = encs[gi];
            elemDoubles += 8 + uint64_t(2) * e.excCount +
                           uint64_t(3) * e.segCount;
        }
        // Byte invariant: emitted doubles must stay under 5 per logical
        // note (literals are exactly 5), and uid must remain inside f64
        // integer precision — violation falls back to literals.
        if (ok && (elemDoubles >= 5 * n ||
                   S.rec.back() >= 4503599627370496.0)) {
            ok = false;
        }
    }

    if (!ok) {
        // Literals break any pending repeat chain — flush it first so
        // element order stays time-sorted.
        flushRepeat(si, out);
        out.reserve(out.size() + n * 5);
        for (size_t i = 0; i < n; ++i) {
            const double* r = S.rec.data() + i * 5;
            const size_t old = out.size();
            out.resize(old + 5);
            std::memcpy(out.data() + old, r, 5 * sizeof(double));
        }
        S.elementsTotal += n;
    } else {
        // BLOCK-eligible span: hand the group bytes to the repeat
        // chainer — it either extends the pending REPEAT or starts a
        // new candidate (flushed as BLOCK/REPEAT later, in order).
        buildBody(S, elemBody);
        chainRepeat(si, out, elemBody, double(S.groups.size()),
                    S.rec[0]);
        // Cache this span's classification for the signature fast path.
        S.prevSig = spanSig(S.rec, n);
        S.prevN = uint32_t(n);
        S.prevFirstUid = S.rec[4];
        S.prevOrd = S.ord;
        S.prevEncs = encs;
        S.prevEncExc = encExc;
        S.prevEncSeg = encSeg;
        S.prevGrp.clear();
        S.prevGrp.reserve(S.groups.size());
        for (const Group& g : S.groups)
            S.prevGrp.push_back({g.data, g.lengthMs, uint32_t(g.pos.size())});
        S.prevSigOk = true;
    }

    S.rec.clear();
    S.spanOpen = false;
    S.curTimeUs = 0;
}

// Write the classified span's BLOCK group-section bytes — everything
// after the 3-double BLOCK header — in `ord` emission order. The
// encs/encExc/encSeg scratch must still hold this span's classification.
void PendFmt2::buildBody(Side& S, std::vector<double>& body) {
    body.clear();
    for (uint32_t oi = 0; oi < S.ord.size(); ++oi) {
        const uint32_t gi = S.ord[oi];
        const Group& g = S.groups[gi];
        const EncGroup& e = encs[gi];
        body.push_back(g.data);
        body.push_back(g.lengthMs);
        body.push_back(double(g.pos.size()));
        body.push_back(double(e.stackMode));
        body.push_back(e.stack0);
        body.push_back(e.stackStep);
        body.push_back(double(e.excCount));
        for (uint32_t k = 0; k < e.excCount; ++k) {
            body.push_back(encExc[e.excOff + 2 * k]);
            body.push_back(encExc[e.excOff + 2 * k + 1]);
        }
        body.push_back(double(e.segCount));
        for (uint32_t k = 0; k < e.segCount; ++k) {
            body.push_back(encSeg[e.segOff + 3 * k]);
            body.push_back(encSeg[e.segOff + 3 * k + 1]);
            body.push_back(encSeg[e.segOff + 3 * k + 2]);
        }
    }
}

// Collect every uid segment's uidAtStart (repeat-0 basis) from an
// encoded group body, in segment order — used to verify that a
// candidate span's uids are exactly base + k*uidRepStep.
static void collectSegUids(const std::vector<double>& body, int64_t G,
                           std::vector<double>& out) {
    out.clear();
    size_t off = 0;
    for (int64_t g = 0; g < G; ++g) {
        const int64_t exc = int64_t(body[off + 6]);
        const size_t segPos = off + 7 + 2 * size_t(exc);
        const int64_t segs = int64_t(body[segPos]);
        for (int64_t s = 0; s < segs; ++s)
            out.push_back(body[segPos + 1 + 3 * size_t(s) + 1]);
        off = segPos + 1 + 3 * size_t(segs);
    }
}

void PendFmt2::chainRepeat(int si, std::vector<double>& out,
                           const std::vector<double>& body, double G,
                           double timeMs) {
    Side& S = sides[si];
    const int64_t gcount = int64_t(G);

    auto startNew = [&]() {
        S.repOpen = true;
        S.repBody = body;
        S.repT0Ms = timeMs;
        S.repLastTMs = timeMs;
        S.repCount = 1;
        S.repG = G;
        S.repDtMs = 0;
        S.repUidStep = 0;
        collectSegUids(S.repBody, gcount, S.repBaseUid);
    };

    if (!S.repOpen) {
        startNew();
        return;
    }

    // Match: identical body except each segment's uidAtStart shifted by
    // repCount*uidRepStep, and dt == repDtMs (set by the second span).
    // All comparisons are exact — stacks/data are integer-valued and
    // uids are global emit indices.
    const double dt = timeMs - S.repLastTMs;
    bool match = dt > 0 && body.size() == S.repBody.size() &&
                 gcount == int64_t(S.repG);
    double uidDelta = 0;
    size_t segIdx = 0;
    if (match) {
        size_t a = 0, b = 0;
        for (int64_t g = 0; g < gcount && match; ++g) {
            for (int k = 0; k < 7; ++k) {
                if (body[b + k] != S.repBody[a + k]) {
                    match = false;
                    break;
                }
            }
            if (!match) break;
            const int64_t exc = int64_t(body[b + 6]);
            for (int64_t k = 0; k < 2 * exc && match; ++k) {
                if (body[b + 7 + k] != S.repBody[a + 7 + k])
                    match = false;
            }
            if (!match) break;
            const size_t segPosB = b + 7 + 2 * size_t(exc);
            const size_t segPosA = a + 7 + 2 * size_t(exc);
            const int64_t segs = int64_t(body[segPosB]);
            if (segs != int64_t(S.repBody[segPosA])) {
                match = false;
                break;
            }
            for (int64_t s = 0; s < segs && match; ++s) {
                const size_t oB = segPosB + 1 + 3 * size_t(s);
                const size_t oA = segPosA + 1 + 3 * size_t(s);
                if (body[oB] != S.repBody[oA] ||
                    body[oB + 2] != S.repBody[oA + 2]) {
                    match = false;
                    break;
                }
                const double d = body[oB + 1] - S.repBaseUid[segIdx];
                if (segIdx == 0) {
                    uidDelta = d;
                } else if (d != uidDelta) {
                    match = false;
                    break;
                }
                ++segIdx;
            }
            if (!match) break;
            const size_t adv = 8 + 2 * size_t(exc) + 3 * size_t(segs);
            a += adv;
            b += adv;
        }
    }

    if (match) {
        if (S.repCount == 1) {
            // Second span fixes the chain's stride and uid step.
            S.repDtMs = dt;
            S.repUidStep = uidDelta;
        } else if (dt != S.repDtMs ||
                   uidDelta != double(S.repCount) * S.repUidStep) {
            match = false;
        }
    }

    if (!match) {
        flushRepeat(si, out);
        startNew();
        return;
    }
    ++S.repCount;
    S.repLastTMs = timeMs;
}

void PendFmt2::flushRepeat(int si, std::vector<double>& out) {
    Side& S = sides[si];
    if (!S.repOpen) return;
    S.repOpen = false;
    out.reserve(out.size() + S.repBody.size() + 6);
    if (S.repCount <= 1) {
        out.push_back(-1.0);              // BLOCK
        out.push_back(S.repT0Ms);
        out.push_back(S.repG);
    } else {
        out.push_back(-3.0);              // REPEAT
        out.push_back(S.repT0Ms);
        out.push_back(S.repDtMs);
        out.push_back(double(S.repCount));
        out.push_back(S.repUidStep);
        out.push_back(S.repG);
    }
    out.insert(out.end(), S.repBody.begin(), S.repBody.end());
    S.elementsTotal += 1;
    S.repBody.clear();
    S.repBaseUid.clear();
}

// Fused sink for the packed-notes miss path: delivers each decoded event
// straight into the PendFmt2/5-double conversion, skipping the
// Event+index vector round-trip. Replicates rangeWindowPackedNotesChunk's
// emitOne exactly, including room-full stop (stopped flag — the decode
// finishes the slice but later events are dropped; resume uses the last
// ACCEPTED index/time, identical to the early-exit semantics).
struct PackedNotesSink {
    PendFmt2* fmt2 = nullptr;
    std::vector<double>* out0 = nullptr;
    std::vector<double>* out1 = nullptr;
    size_t room0 = 0, room1 = 0;
    size_t emitted0 = 0, emitted1 = 0;
    uint64_t minIndex = 0;
    uint64_t* lastIndex = nullptr;
    int64_t* lastTimeUs = nullptr;
    uint64_t* stackSum = nullptr;
    bool stopped = false;
};

void packedNotesSink(void* vp, const Event& e, uint64_t idx) {
    auto& s = *static_cast<PackedNotesSink*>(vp);
    if (s.stopped || idx < s.minIndex) return;
    const int lane = e.lane;
    const int side = e.side;
    if (lane > 3 || (side != 0 && side != 1)) return;
    std::vector<double>& out = side == 1 ? *s.out1 : *s.out0;
    if (s.fmt2) {
        const size_t room = side == 1 ? s.room1 : s.room0;
        const int rc = s.fmt2->add(
            side, e.timeUs, double((side == 1 ? 0 : 4) + lane),
            double(e.lengthUs) * 0.001,
            double(e.stack > 1 ? e.stack : 1), double(idx), room, out);
        if (rc != 0) { s.stopped = true; return; }
    } else {
        size_t& emitted = side == 1 ? s.emitted1 : s.emitted0;
        const size_t room = side == 1 ? s.room1 : s.room0;
        if (emitted >= room) { s.stopped = true; return; }
        const size_t old = out.size();
        out.resize(old + 5);
        double* r = out.data() + old;
        r[0] = double(e.timeUs) * 0.001;
        r[1] = double((side == 1 ? 0 : 4) + lane);
        r[2] = double(e.lengthUs) * 0.001;
        r[3] = double(e.stack > 1 ? e.stack : 1);
        r[4] = double(idx);
        ++emitted;
    }
    *s.stackSum += e.stack ? e.stack : 1;
    *s.lastIndex = idx;
    *s.lastTimeUs = e.timeUs;
}

struct Reader::Impl {
    FILE* f_ = nullptr;
    std::string path_;
    Info info_;
    uint64_t fileSize_ = 0;   // total file size, cached by readHeader
    std::vector<ChunkEnt> chunks_;
    // meta / pattern section locations (lazy)
    uint64_t metaOff_ = 0, metaStored_ = 0, metaRaw_ = 0;
    uint64_t patOff_ = 0, patStored_ = 0, patRaw_ = 0;

    std::atomic<bool> patternsLoaded_{false};
    std::mutex patMutex_;
    std::vector<char> patternBlob_;
    std::vector<PatternRec> patterns_;
    std::vector<uint8_t> patHasInst_;  // pattern ops contain nested instances
    std::vector<uint8_t> patUniform_;  // expansion shifts rigidly per repeat
    uint64_t patUniqueEvents_ = 0;    // literal events stored in defs
    uint64_t patUniqueNotes_ = 0;     // their stack-weighted note total
    // Phase D compiled op cache: one CPattern per PatternRec, built once in
    // loadPatternsImpl. state==1 entries are used by emitOpsC; state==2 stay
    // on the reference path. Lives as long as patternBlob_/patterns_.
    std::vector<CPattern> cpat_;
    std::atomic<uint64_t> cpatBytes_{0};  // compiled-cache footprint
    // Decoded-leaf cache: transform-free expansions of uniform patterns,
    // built lazily on first emitLeafCachedC use. Entries are immutable
    // shared_ptrs; the map itself is mutex-guarded.
    LeafCache leafCache_;
    bool useCompiled_ = [] {
        const char* s = ::getenv("RAID_REF_OPS");
        return !(s && s[0] == '1');
    }();

    // FILE* has one shared seek position: every seek+read is serialized here.
    // Decompression and pattern expansion run outside this lock.
    std::mutex ioMutex_;
    std::mutex cacheMutex_;
    std::vector<Cached> cache_;
    // chunk index -> cache_ slot: lookups must not scan the whole LRU —
    // at high chunk counts every pump/worker decode was O(cache size)
    // under this mutex. All accesses hold cacheMutex_.
    std::unordered_map<size_t, size_t> cachePos_;
    uint64_t cacheStamp_ = 0;
    uint64_t cacheEvents_ = 0, cacheCapEvents_ = 0;
    // Instrumentation for density benchmarking: chunk queries that hit or
    // missed the LRU, actual chunk decodes, and raw payload bytes decoded.
    std::atomic<uint64_t> cacheHits_{0}, cacheMisses_{0};
    std::atomic<uint64_t> chunkDecodes_{0}, bytesDecoded_{0};
    // Miss-path attribution: which caller paid for the decode.
    std::atomic<uint64_t> missWarm_{0}, missRange_{0}, missSlice_{0};
    std::atomic<uint64_t> missChunk_{0};
    EvalStats evalStats_;   // lazy-decode work counters (see raid.hpp)
    // Decode-phase timers (ns, cumulative): payload read/inflate/crc,
    // op-stream expansion, and LRU eviction scans — separates I/O+decompress
    // from pattern expansion from cache maintenance in pump profiles.
    std::atomic<uint64_t> phReadNs_{0}, phEmitNs_{0}, phStoreNs_{0};

    // In-flight decode registry: chunk index -> shared state. Lets a
    // cache-miss caller wait briefly for a decode a prefetch worker is
    // already running instead of paying for a second synchronous decode.
    // Without it the pump and a worker race on the same chunk: the
    // worker's result is discarded by the post-decode cacheFind, the
    // insert rate doubles, and the LRU window in song-time halves —
    // prefetched chunks get evicted right before use (the E404C
    // double-decode thrash: em≈stream, workers idle, misses≈decodes).
    struct Inflight {
        std::mutex m;
        std::condition_variable cv;
        bool done = false;
        bool ok = false;
    };
    std::mutex inflightMutex_;
    std::unordered_map<uint32_t, std::shared_ptr<Inflight>> inflight_;

    Semaphore decSem_;
    int decTotal_ = 4;
    uint64_t memBudget_ = 512ull << 20;   // default 512 MiB
    uint64_t maxChunkEvents_ = 0;

    Impl() : decSem_(4) { recomputeLimits(); }
    ~Impl() { if (f_) std::fclose(f_); }

    void recomputeLimits() {
        // A single chunk decode may materialize at most this many events; the
        // LRU cache as a whole may hold at most memBudget_ worth of events.
        maxChunkEvents_ = std::max<uint64_t>(1, std::min<uint64_t>(
            kMaxChunkExpand, memBudget_ / sizeof(Event)));
        cacheCapEvents_ = std::max<uint64_t>(1, memBudget_ / sizeof(Event));
        decSem_.setTotal(decTotal_);
    }

    // seek+read under ioMutex_; inflate happens in the caller, unlocked.
    bool readRaw(uint64_t off, uint64_t size, std::vector<char>& out,
                 std::string& err) {
        out.resize(size);
        if (size == 0) return true;
        std::lock_guard<std::mutex> lk(ioMutex_);
#if defined(_WIN32)
        if (_fseeki64(f_, (long long)off, SEEK_SET) != 0) { err = "cannot seek"; return false; }
#else
        if (fseeko(f_, off_t(off), SEEK_SET) != 0) { err = "cannot seek"; return false; }
#endif
        if (std::fread(out.data(), 1, size, f_) != size) {
            err = "cannot read section";
            return false;
        }
        return true;
    }

    bool readSection(uint64_t off, uint64_t storedSize, uint64_t rawSize,
                     bool compressed, std::vector<char>& out, std::string& err) {
        out.clear();
        if (!f_ || rawSize > (512ull << 20) || (compressed && storedSize > (512ull << 20))) {
            err = "section too large";
            return false;
        }
        if (compressed) {
            std::vector<char> src;
            if (!readRaw(off, storedSize, src, err)) return false;
            if (!inflate(src.data(), src.size(), size_t(rawSize), out)) {
                err = "section decompression failed";
                return false;
            }
        } else {
            if (!readRaw(off, rawSize, out, err)) return false;
        }
        return true;
    }

    bool readHeader(std::string& err) {
        unsigned char h[kHeaderSize];
        if (std::fread(h, 1, kHeaderSize, f_) != kHeaderSize) { err = "short raid header"; return false; }
        if (std::memcmp(h, kMagic, 4) != 0) { err = "not a raid file"; return false; }
        Cur c{reinterpret_cast<const char*>(h), reinterpret_cast<const char*>(h) + kHeaderSize};
        c.skip(4);
        info_.version = uint32_t(c.u32());
        info_.flags = uint32_t(c.u32());
        c.u32();  // reserved
        c.u32();  // reserved
        info_.logicalEvents = c.u64();
        info_.chunkCount = c.u64();
        info_.patternCount = c.u64();
        uint64_t indexOff = c.u64(), indexSize = c.u64();
        metaOff_ = c.u64(); metaStored_ = c.u64(); metaRaw_ = c.u64();
        patOff_ = c.u64(); patStored_ = c.u64(); patRaw_ = c.u64();
        uint32_t storedCrc = uint32_t(c.u32());
        c.u32();
        if (!c.ok) { err = "bad raid header"; return false; }
        if (info_.version < kMinVersion || info_.version > kVersion) {
            err = "unsupported raid version " + std::to_string(info_.version);
            return false;
        }
        unsigned char hz[kHeaderSize];
        std::memcpy(hz, h, kHeaderSize);
        hz[108] = hz[109] = hz[110] = hz[111] = 0;
        if (crcOf(hz, kHeaderSize) != storedCrc) { err = "raid header checksum mismatch"; return false; }
        if (info_.chunkCount > (64ull << 20) || info_.patternCount > (1ull << 24)) {
            err = "absurd section count";
            return false;
        }
        if (indexSize != info_.chunkCount * kIndexEntrySize) { err = "bad chunk index size"; return false; }
        // The index must fit inside the file.
#if defined(_WIN32)
        if (_fseeki64(f_, 0, SEEK_END)) { err = "cannot seek"; return false; }
        const uint64_t fileSize = uint64_t(_ftelli64(f_));
#else
        if (fseeko(f_, 0, SEEK_END)) { err = "cannot seek"; return false; }
        const uint64_t fileSize = uint64_t(ftello(f_));
#endif
        fileSize_ = fileSize;
        if (indexOff > fileSize || indexSize > fileSize - indexOff ||
            metaOff_ > fileSize || patOff_ > fileSize) {
            err = "raid sections outside file";
            return false;
        }
        {
            std::lock_guard<std::mutex> lk(ioMutex_);
#if defined(_WIN32)
            if (_fseeki64(f_, (long long)indexOff, SEEK_SET)) { err = "cannot seek"; return false; }
#else
            if (fseeko(f_, off_t(indexOff), SEEK_SET)) { err = "cannot seek"; return false; }
#endif
        }
        // Stream the index through a small block buffer instead of
        // materializing indexSize bytes: open-time peak stays O(block),
        // which matters at E404C scale (~1.4M chunks -> ~78 MiB index).
        chunks_.resize(size_t(info_.chunkCount));
        {
            constexpr size_t kIdxBlock = 1 << 20;
            std::vector<char> blk(kIdxBlock);
            size_t bpos = 0, blen = 0;
            bool idxEof = false;
            auto idxByte = [&]() -> int {
                if (bpos == blen) {
                    bpos = 0;
                    blen = std::fread(blk.data(), 1, blk.size(), f_);
                    if (blen == 0) { idxEof = true; return -1; }
                }
                return uint8_t(blk[bpos++]);
            };
            auto idxU32 = [&]() -> uint32_t {
                uint32_t v = 0;
                for (int s = 0; s < 4; ++s) {
                    const int c = idxByte();
                    if (c < 0) return 0;
                    v |= uint32_t(c) << (8 * s);
                }
                return v;
            };
            auto idxU64 = [&]() -> uint64_t {
                return uint64_t(idxU32()) | (uint64_t(idxU32()) << 32);
            };
            for (auto& e : chunks_) {
                e.firstEvent = idxU64();
                e.firstTimeUs = int64_t(idxU64());
                e.lastTimeUs = int64_t(idxU64());
                e.offset = idxU64();
                e.storedSize = idxU32();
                e.rawSize = idxU32();
                e.expanded = idxU32();
                e.opCount = idxU32();
                e.crc = idxU32();
                e.flags = idxU32();
            }
            if (idxEof) { err = "cannot read chunk index"; return false; }
        }
        // The index must describe a real chunk sequence: every chunk expands to
        // a bounded number of events, times are sane, offsets point inside the
        // file, and chunk time ranges are non-decreasing (range() binary-
        // searches and early-outs on that invariant).
        int64_t prevLast = INT64_MIN;
        for (const ChunkEnt& e : chunks_) {
            if (e.expanded == 0 || e.expanded > uint32_t(kMaxChunkExpand) ||
                e.lastTimeUs < e.firstTimeUs || e.firstTimeUs < prevLast ||
                e.offset > fileSize || e.firstTimeUs < 0) {
                err = "bad chunk index entry";
                return false;
            }
            prevLast = e.lastTimeUs;
        }
        return true;
    }

    // Parses the pattern table. Caller must hold patMutex_. The loaded flag
    // is only published after this returns, so concurrent decodes never see
    // a half-filled patterns_/patHasInst_.
    bool loadPatternsImpl(std::string& err) {
        if (patRaw_ == 0) { patterns_.clear(); patHasInst_.clear(); return true; }
        if (!readSection(patOff_, patStored_, patRaw_, patStored_ != 0, patternBlob_, err))
            return false;
        const size_t n = patternBlob_.size();
        if (n < 8) { err = "bad pattern section"; return false; }
        uint32_t want = getU32(reinterpret_cast<const unsigned char*>(patternBlob_.data() + n - 4));
        if (crcOf(patternBlob_.data(), n - 4) != want) { err = "pattern checksum mismatch"; return false; }
        Cur c{patternBlob_.data(), patternBlob_.data() + n - 4};
        uint32_t count = uint32_t(c.u32());
        if (!c.ok || count != info_.patternCount || count > (1u << 24)) {
            err = "bad pattern count";
            return false;
        }
        patterns_.clear();
        patterns_.reserve(count);
        for (uint32_t i = 0; i < count; ++i) {
            PatternRec p;
            p.spanUs = uint64_t(c.u64());
            p.hasPitch = (c.u8() & 1) != 0;
            uint32_t opsLen = uint32_t(c.u32());
            if (!c.ok || opsLen < 4 || opsLen > n ||
                size_t(c.p - patternBlob_.data()) + opsLen > n - 4) {
                err = "bad pattern record";
                return false;
            }
            p.off = uint32_t(c.p - patternBlob_.data());
            p.len = opsLen;
            c.skip(opsLen);
            patterns_.push_back(p);
        }
        if (!c.ok || c.p != patternBlob_.data() + n - 4) { err = "trailing pattern data"; return false; }
        // Flag patterns whose op stream nests further instances; the op-log
        // walker uses this to emit only leaf segments. A pattern whose ops
        // fail to parse is flagged non-leaf â€” decoding it errors properly.
        // The same pass counts the literal events each def physically stores
        // (uniqueEvents) and their stack-weighted note total (uniqueNotes).
        patHasInst_.assign(patterns_.size(), 0);
        uint64_t pev = 0, pnotes = 0;
        for (size_t i = 0; i < patterns_.size(); ++i) {
            const PatternRec& p = patterns_[i];
            Cur pc{patternBlob_.data() + p.off, patternBlob_.data() + p.off + p.len};
            bool found = false;
            uint64_t ev = 0, nt = 0;
            std::string scanErr;
            if (!scanPatternOps(pc, found, ev, nt, scanErr))
                patHasInst_[i] = 1;
            else {
                patHasInst_[i] = found ? 1 : 0;
                pev += ev;
                pnotes += nt;
            }
        }
        patUniqueEvents_ = pev;
        patUniqueNotes_ = pnotes;

        // patUniform_[i]: pattern i's expansion is invariant under the
        // per-repeat time shift, so emitLeafCached may decode it once and
        // skip repeats arithmetically. Unsafe iff a kOpGroup appears anywhere
        // in its transitive instance closure — group entries clip by absolute
        // time, which does not shift with the repeat stride. Absolute
        // literals need no flag here: EmitOut::sawAbsLiteral rejects them
        // dynamically at decode time. Unparseable defs stay unsafe.
        patUniform_.assign(patterns_.size(), 0);
        {
            const size_t np = patterns_.size();
            std::vector<std::vector<uint32_t>> refs(np);
            std::vector<uint8_t> selfGroup(np, 0);
            bool scanOk = true;
            for (size_t i = 0; i < np && scanOk; ++i) {
                const PatternRec& p = patterns_[i];
                Cur pc{patternBlob_.data() + p.off,
                       patternBlob_.data() + p.off + p.len};
                bool hg = false;
                std::string gerr;
                if (!scanPatternGroupInfo(pc, hg, refs[i], gerr)) {
                    scanOk = false;
                } else {
                    selfGroup[i] = hg ? 1 : 0;
                }
            }
            if (scanOk) {
                // Iterative post-order DFS; state 0 unvisited, 1 on stack,
                // 2 uniform, 3 unsafe. A back-edge (cycle) or a group op
                // anywhere below marks the whole chain unsafe.
                std::vector<uint8_t> state(np, 0);
                struct Frame { uint32_t pid; size_t ri; };
                std::vector<Frame> st;
                for (uint32_t root = 0; root < np; ++root) {
                    if (state[root]) continue;
                    st.push_back({root, 0});
                    state[root] = 1;
                    while (!st.empty()) {
                        Frame& f = st.back();
                        if (selfGroup[f.pid]) {
                            state[f.pid] = 3;
                            st.pop_back();
                            continue;
                        }
                        const auto& ch = refs[f.pid];
                        if (f.ri < ch.size()) {
                            const uint32_t c = ch[f.ri];
                            if (c >= np) { state[f.pid] = 3; st.pop_back(); continue; }
                            if (state[c] == 0) {
                                state[c] = 1;
                                st.push_back({c, 0});
                                continue;  // re-examine f.ri after child resolves
                            }
                            if (state[c] == 1 || state[c] == 3) {
                                state[f.pid] = 3;
                                st.pop_back();
                                continue;
                            }
                            ++f.ri;  // state[c] == 2: clean
                            continue;
                        }
                        state[f.pid] = 2;
                        st.pop_back();
                    }
                }
                for (size_t i = 0; i < np; ++i)
                    patUniform_[i] = state[i] == 2 ? 1 : 0;
            }
        }
        // Phase D: compile every pattern's op stream once. Any failure marks
        // just that pattern uncompilable — it keeps using emitOps.
        if (useCompiled_) {
            cpat_.assign(patterns_.size(), CPattern{});
            cpatBytes_.store(0, std::memory_order_relaxed);
            size_t bad = 0;
            for (size_t i = 0; i < patterns_.size(); ++i) {
                const PatternRec& p = patterns_[i];
                CPattern& cp = cpat_[i];
                Cur pc{patternBlob_.data() + p.off,
                       patternBlob_.data() + p.off + p.len};
                std::string cerr;
                if (compileOps(pc, cp, cerr)) {
                    cp.state = 1;
                } else {
                    cp.state = 2;
                    cp.ops.clear();
                    cp.lit.clear();
                    cp.gents.clear();
                    ++bad;
                }
                cpatBytes_.fetch_add(cp.ops.size() * sizeof(COp) +
                                     cp.lit.size() * sizeof(CLitEvent) +
                                     cp.gents.size() * sizeof(CGroupEnt),
                                     std::memory_order_relaxed);
            }
            (void)bad;
        } else {
            cpat_.clear();
        }
        return true;
    }

    bool loadPatterns(std::string& err) {
        if (patternsLoaded_.load(std::memory_order_acquire)) return true;
        std::lock_guard<std::mutex> lk(patMutex_);
        if (patternsLoaded_.load(std::memory_order_relaxed)) return true;
        // Done once, win or fail: a failed parse stays failed rather than
        // being retried by every later decode.
        const bool ok = loadPatternsImpl(err);
        patternsLoaded_.store(true, std::memory_order_release);
        return ok;
    }

    // Decodes one chunk's expanded events, appending to out. Serialized by
    // decSem_ so at most decTotal_ decodes (and their allocations) are live.
    bool decodeChunk(const ChunkEnt& e, std::vector<Event>& out, std::string& err) {
        if (e.expanded > maxChunkEvents_) {
            err = "chunk expands beyond the memory budget";
            return false;
        }
        DecodeGuard guard(decSem_);
        std::vector<char> payload;
        const bool compressed = (e.flags & 1) != 0;
        const auto tRead0 = std::chrono::steady_clock::now();
        if (!readSection(e.offset, compressed ? e.storedSize : 0, e.rawSize, compressed, payload, err))
            return false;
        if (payload.size() < 12 || crcOf(payload.data(), payload.size()) != e.crc) {
            err = "chunk checksum mismatch";
            return false;
        }
        if (!loadPatterns(err)) return false;
        phReadNs_.fetch_add(uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now() - tRead0).count()), std::memory_order_relaxed);

        const size_t before = out.size();
        Cur cur{payload.data(), payload.data() + payload.size()};
        Env env{&patternBlob_, &patterns_, &patHasInst_, &patUniform_, &leafCache_};
        Ctx ctx{};
        EmitOut eo{&out, 0, e.expanded};
        eo.stats = &evalStats_;
        const auto tEmit0 = std::chrono::steady_clock::now();
        // Phase D: compile the chunk's own op stream once, then expand via
        // the compiled path. On any compile anomaly fall back to the
        // reference parser with the cursor restored.
        bool emitOk;
        {
            Cur saved = cur;
            CPattern cchunk;
            std::string cerr;
            CEnv ce{&env, useCompiled_ ? &cpat_ : nullptr};
            if (useCompiled_ && compileOps(cur, cchunk, cerr)) {
                emitOk = emitOpsC(cchunk, ce, nullptr, ctx, 0, eo, err);
            } else {
                cur = saved;
                emitOk = emitOps(cur, env, nullptr, ctx, 0, eo, err);
            }
        }
        phEmitNs_.fetch_add(uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now() - tEmit0).count()), std::memory_order_relaxed);
        if (!emitOk) {
            out.resize(before);
            return false;
        }
        // trailer: u64 expandedCount
        uint64_t declared = cur.u64();
        if (!cur.ok || cur.p != cur.end || declared != eo.produced || eo.produced != e.expanded) {
            out.resize(before);
            err = "chunk event count mismatch";
            return false;
        }
        return true;
    }

    // Walks a chunk's op stream without materializing events, recording
    // leaf segments (literals and innermost pattern instances) via walkOps.
    // Pattern identity only survives here â€” expanded events lose it.
    bool chunkOps(const ChunkEnt& e, size_t chunkIdx, std::vector<Reader::OpSegment>& out,
                  std::string& err) {
        DecodeGuard guard(decSem_);
        std::vector<char> payload;
        const bool compressed = (e.flags & 1) != 0;
        if (!readSection(e.offset, compressed ? e.storedSize : 0, e.rawSize, compressed, payload, err))
            return false;
        if (payload.size() < 12 || crcOf(payload.data(), payload.size()) != e.crc) {
            err = "chunk checksum mismatch";
            return false;
        }
        if (!loadPatterns(err)) return false;

        Cur cur{payload.data(), payload.data() + payload.size()};
        Env env{&patternBlob_, &patterns_, &patHasInst_};
        Ctx ctx{};
        WalkOut wo{&out, uint32_t(chunkIdx), 0, e.expanded, 0};
        if (!walkOps(cur, env, ctx, 0, wo, true, err)) return false;
        // trailer: u64 expandedCount â€” same validation as decodeChunk.
        uint64_t declared = cur.u64();
        if (!cur.ok || cur.p != cur.end || declared != wo.produced ||
            wo.produced != e.expanded) {
            err = "chunk event count mismatch";
            return false;
        }
        return true;
    }

    // In-flight decode coordination. inflightTryClaim returns the state
    // the caller now owns (publish with inflightFinish), or nullptr when
    // another decode of the same chunk is already running. waitInflight
    // blocks up to `ms` for that decode; callers re-check the cache after
    // a successful wait. inflightMutex_ is never held with cacheMutex_.
    std::shared_ptr<Inflight> inflightTryClaim(size_t i) {
        std::lock_guard<std::mutex> lk(inflightMutex_);
        auto& slot = inflight_[uint32_t(i)];
        if (slot) return nullptr;
        slot = std::make_shared<Inflight>();
        return slot;
    }
    void inflightFinish(size_t i, const std::shared_ptr<Inflight>& f,
                        bool ok) {
        {
            std::lock_guard<std::mutex> lk(f->m);
            f->ok = ok;
            f->done = true;
        }
        f->cv.notify_all();
        std::lock_guard<std::mutex> lk(inflightMutex_);
        auto it = inflight_.find(uint32_t(i));
        if (it != inflight_.end() && it->second == f) inflight_.erase(it);
    }
    bool waitInflight(size_t i, int ms) {
        std::shared_ptr<Inflight> f;
        {
            std::lock_guard<std::mutex> lk(inflightMutex_);
            auto it = inflight_.find(uint32_t(i));
            if (it == inflight_.end()) return false;
            f = it->second;
        }
        std::unique_lock<std::mutex> lk(f->m);
        if (!f->cv.wait_for(lk, std::chrono::milliseconds(ms),
                            [&] { return f->done; }))
            return false;
        return f->ok;
    }

    // cacheMutex_ must be held. cacheFind is O(1); cacheStore keeps the
    // LRU bounded by event count (the entry ceiling is generous — the
    // event budget is the real memory bound; a small entry cap defeats
    // prefetch when chunks are tiny) and maintains cachePos_.
    Cached* cacheFind(size_t i) {
        auto it = cachePos_.find(i);
        return it == cachePos_.end() ? nullptr : &cache_[it->second];
    }
    void cacheRemoveAt(size_t pos) {
        const size_t victim = cache_[pos].index;
        cacheEvents_ -= cache_[pos].events.size();
        const size_t last = cache_.size() - 1;
        if (pos != last) {
            cache_[pos] = std::move(cache_[last]);
            cachePos_[cache_[pos].index] = pos;
        }
        cache_.pop_back();
        cachePos_.erase(victim);
    }
    void cacheStore(Cached&& c) {
        const auto t0 = std::chrono::steady_clock::now();
        while (!cache_.empty() &&
               (cache_.size() >= 8192 || cacheEvents_ + c.events.size() > cacheCapEvents_)) {
            auto oldest = std::min_element(cache_.begin(), cache_.end(),
                                           [](const Cached& a, const Cached& b) { return a.stamp < b.stamp; });
            cacheRemoveAt(size_t(oldest - cache_.begin()));
        }
        phStoreNs_.fetch_add(uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now() - t0).count()), std::memory_order_relaxed);
        cachePos_[c.index] = cache_.size();
        cacheEvents_ += c.events.size();
        cache_.push_back(std::move(c));
    }

    // LRU-cached chunk decode; safe to call from any thread.
    bool chunkEvents(size_t i, std::vector<Event>& out, std::string& err) {
        if (i >= chunks_.size()) { err = "chunk index out of range"; return false; }
        {
            std::lock_guard<std::mutex> lk(cacheMutex_);
            if (Cached* hit = cacheFind(i)) {
                out.insert(out.end(), hit->events.begin(), hit->events.end());
                hit->stamp = ++cacheStamp_;
                cacheHits_.fetch_add(1, std::memory_order_relaxed);
                return true;
            }
        }
        Cached c;
        c.index = i;
        c.stamp = ++cacheStamp_;
        cacheMisses_.fetch_add(1, std::memory_order_relaxed);
        missChunk_.fetch_add(1, std::memory_order_relaxed);
        chunkDecodes_.fetch_add(1, std::memory_order_relaxed);
        bytesDecoded_.fetch_add(chunks_[i].rawSize, std::memory_order_relaxed);
        if (!decodeChunk(chunks_[i], c.events, err)) return false;
        out.insert(out.end(), c.events.begin(), c.events.end());
        {
            std::lock_guard<std::mutex> lk(cacheMutex_);
            // Another thread may have cached this chunk while we decoded.
            if (cacheFind(i)) return true;
            cacheStore(std::move(c));
        }
        return true;
    }

    // Cache-warming decode: identical to chunkEvents but never copies the
    // events out — prefetch only needs the LRU side effect, and the copy
    // used to double every prefetched chunk's memory.
    bool warmChunk(size_t i, std::string& err) {
        if (i >= chunks_.size()) { err = "chunk index out of range"; return false; }
        // A chunk whose expansion can never fit the LRU would evict every
        // other resident chunk and still not be cacheable in practice —
        // skip the wasted decode; rangeWindow slices it on demand instead.
        if (chunks_[i].expanded > cacheCapEvents_) return true;
        std::shared_ptr<Inflight> st;
        for (int attempt = 0; attempt < 3 && !st; ++attempt) {
            {
                std::lock_guard<std::mutex> lk(cacheMutex_);
                if (Cached* hit = cacheFind(i)) {
                    hit->stamp = ++cacheStamp_;
                    cacheHits_.fetch_add(1, std::memory_order_relaxed);
                    return true;
                }
            }
            st = inflightTryClaim(i);
            // Another decode owns this chunk (typically the pump's
            // synchronous fallback): wait for it, then re-check the
            // cache. Prefetch is not latency-critical, so the budget is
            // generous; three attempts bound the total wait.
            if (!st) waitInflight(i, 120);
        }
        if (!st) return true;  // decode owned elsewhere; nothing left to warm
        Cached c;
        c.index = i;
        c.stamp = ++cacheStamp_;
        cacheMisses_.fetch_add(1, std::memory_order_relaxed);
        missWarm_.fetch_add(1, std::memory_order_relaxed);
        chunkDecodes_.fetch_add(1, std::memory_order_relaxed);
        bytesDecoded_.fetch_add(chunks_[i].rawSize, std::memory_order_relaxed);
        const bool ok = decodeChunk(chunks_[i], c.events, err);
        if (ok) {
            std::lock_guard<std::mutex> lk(cacheMutex_);
            if (!cacheFind(i)) cacheStore(std::move(c));
        }
        inflightFinish(i, st, ok);
        return ok;
    }

    // Decodes chunk i and appends only the events inside [startUs, endUs)
    // (with global indices) to out. Cache hits filter the stored vector
    // directly — no intermediate whole-chunk copy like range() used to make.
    bool rangeChunk(size_t i, int64_t startUs, int64_t endUs,
                    std::vector<Event>& out, std::vector<uint64_t>* indices,
                    std::string& err) {
        if (i >= chunks_.size()) { err = "chunk index out of range"; return false; }
        const uint64_t base = chunks_[i].firstEvent;
        auto emitCached = [&](Cached* hit) {
            for (size_t k = 0; k < hit->events.size(); ++k) {
                const Event& e = hit->events[k];
                if (e.timeUs >= endUs) break;
                if (e.timeUs >= startUs) {
                    out.push_back(e);
                    if (indices) indices->push_back(base + k);
                }
            }
            hit->stamp = ++cacheStamp_;
            cacheHits_.fetch_add(1, std::memory_order_relaxed);
        };
        {
            std::lock_guard<std::mutex> lk(cacheMutex_);
            if (Cached* hit = cacheFind(i)) {
                emitCached(hit);
                return true;
            }
        }
        // A prefetch worker may already be decoding this chunk — wait
        // briefly for it instead of decoding a second copy on this
        // thread. This is the pump path: the wait budget is small
        // because frame time is at stake; on timeout we decode
        // synchronously exactly as before.
        if (waitInflight(i, 5)) {
            std::lock_guard<std::mutex> lk(cacheMutex_);
            if (Cached* hit = cacheFind(i)) {
                emitCached(hit);
                return true;
            }
        }
        // Claim the decode so concurrent warmChunk callers wait on us
        // rather than duplicating it. nullptr means another (timed-out)
        // decode still owns the slot — decode anyway, unregistered.
        const std::shared_ptr<Inflight> st = inflightTryClaim(i);
        Cached c;
        c.index = i;
        c.stamp = ++cacheStamp_;
        cacheMisses_.fetch_add(1, std::memory_order_relaxed);
        missRange_.fetch_add(1, std::memory_order_relaxed);
        chunkDecodes_.fetch_add(1, std::memory_order_relaxed);
        bytesDecoded_.fetch_add(chunks_[i].rawSize, std::memory_order_relaxed);
        const bool ok = decodeChunk(chunks_[i], c.events, err);
        if (!ok) {
            if (st) inflightFinish(i, st, false);
            return false;
        }
        for (size_t k = 0; k < c.events.size(); ++k) {
            const Event& e = c.events[k];
            if (e.timeUs >= endUs) break;
            if (e.timeUs >= startUs) {
                out.push_back(e);
                if (indices) indices->push_back(base + k);
            }
        }
        {
            std::lock_guard<std::mutex> lk(cacheMutex_);
            if (!cacheFind(i)) cacheStore(std::move(c));
        }
        if (st) inflightFinish(i, st, true);
        return true;
    }

    // Window-sliced chunk decode: emits only events with timeUs in
    // [qLo,qHi) plus each event's index in the chunk's FULL output sequence
    // (identical to what rangeChunk assigns on a cache miss). `produced`
    // still accounts every format-kept event, so the declared-count trailer
    // validates exactly like decodeChunk. Nothing is cached — the slice is
    // not the whole chunk.
    bool decodeChunkSliced(const ChunkEnt& e, int64_t qLo, int64_t qHi,
                           std::vector<Event>& out, std::vector<uint64_t>& indices,
                           std::string& err,
                           void* sinkCtx = nullptr,
                           void (*sink)(void*, const Event&, uint64_t) = nullptr) {
        if (e.expanded > maxChunkEvents_) {
            err = "chunk expands beyond the memory budget";
            return false;
        }
        DecodeGuard guard(decSem_);
        std::vector<char> payload;
        const bool compressed = (e.flags & 1) != 0;
        const auto tRead0 = std::chrono::steady_clock::now();
        if (!readSection(e.offset, compressed ? e.storedSize : 0, e.rawSize, compressed, payload, err))
            return false;
        if (payload.size() < 12 || crcOf(payload.data(), payload.size()) != e.crc) {
            err = "chunk checksum mismatch";
            return false;
        }
        if (!loadPatterns(err)) return false;
        phReadNs_.fetch_add(uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now() - tRead0).count()), std::memory_order_relaxed);

        const size_t before = out.size(), beforeIdx = indices.size();
        Cur cur{payload.data(), payload.data() + payload.size()};
        Env env{&patternBlob_, &patterns_, &patHasInst_, &patUniform_, &leafCache_};
        Ctx ctx{};
        EmitOut eo{&out, 0, e.expanded, qLo, qHi, &indices, e.firstEvent};
        eo.stats = &evalStats_;
        eo.sinkCtx = sinkCtx;
        eo.sink = sink;
        const auto tEmit0 = std::chrono::steady_clock::now();
        bool emitOk;
        {
            Cur saved = cur;
            CPattern cchunk;
            std::string cerr;
            CEnv ce{&env, useCompiled_ ? &cpat_ : nullptr};
            if (useCompiled_ && compileOps(cur, cchunk, cerr)) {
                emitOk = emitOpsC(cchunk, ce, nullptr, ctx, 0, eo, err);
            } else {
                cur = saved;
                emitOk = emitOps(cur, env, nullptr, ctx, 0, eo, err);
            }
        }
        phEmitNs_.fetch_add(uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now() - tEmit0).count()), std::memory_order_relaxed);
        if (!emitOk) {
            out.resize(before);
            indices.resize(beforeIdx);
            return false;
        }
        uint64_t declared = cur.u64();
        if (!cur.ok || cur.p != cur.end || declared != eo.produced || eo.produced != e.expanded) {
            out.resize(before);
            indices.resize(beforeIdx);
            err = "chunk event count mismatch";
            return false;
        }
        return true;
    }

    // rangeWindowChunk: cache hits filter the resident chunk exactly like
    // rangeChunk; misses decode only the requested window (no cache insert).
    bool rangeWindowChunk(size_t i, int64_t startUs, int64_t endUs,
                          std::vector<Event>& out, std::vector<uint64_t>& indices,
                          std::string& err,
                          void* sinkCtx = nullptr,
                          void (*sink)(void*, const Event&, uint64_t) = nullptr,
                          bool noRangeChunk = false) {
        if (i >= chunks_.size()) { err = "chunk index out of range"; return false; }
        const uint64_t base = chunks_[i].firstEvent;
        {
            std::lock_guard<std::mutex> lk(cacheMutex_);
            if (Cached* hit = cacheFind(i)) {
                for (size_t k = 0; k < hit->events.size(); ++k) {
                    const Event& e = hit->events[k];
                    if (e.timeUs >= endUs) break;
                    if (e.timeUs >= startUs) {
                        out.push_back(e);
                        indices.push_back(base + k);
                    }
                }
                hit->stamp = ++cacheStamp_;
                cacheHits_.fetch_add(1, std::memory_order_relaxed);
                return true;
            }
        }
        // Hybrid: when the query window covers most of the chunk's time
        // span, whole-chunk decode + LRU caching is cheaper than re-slicing
        // on every window (sequential playback). Slice only pays off for
        // windows small relative to the chunk — huge chunks, sparse access.
        {
            const ChunkEnt& ce = chunks_[i];
            const int64_t span = ce.lastTimeUs - ce.firstTimeUs;
            const int64_t ovLo = startUs > ce.firstTimeUs ? startUs : ce.firstTimeUs;
            const int64_t ovHi = endUs < ce.lastTimeUs ? endUs : ce.lastTimeUs;
            const bool mostlyCovered = span > 0 &&
                int64_t(ovHi - ovLo) * 2 >= span;
            // Packed-notes callers pass noRangeChunk: sequential streaming
            // never revisits a chunk, so whole-decode + LRU insert just
            // materializes events twice (c.events, then the window drain).
            if (mostlyCovered && !noRangeChunk)
                return rangeChunk(i, startUs, endUs, out, &indices, err);
        }
        cacheMisses_.fetch_add(1, std::memory_order_relaxed);
        missSlice_.fetch_add(1, std::memory_order_relaxed);
        chunkDecodes_.fetch_add(1, std::memory_order_relaxed);
        bytesDecoded_.fetch_add(chunks_[i].rawSize, std::memory_order_relaxed);
        return decodeChunkSliced(chunks_[i], startUs, endUs, out, indices, err,
                                 sinkCtx, sink);
    }

    // rangeWindowPackedChunk: cache hits pack straight out of the resident
    // event vector; misses decode via rangeWindowChunk into scratch
    // vectors (rare — prefetch keeps the frontier resident) and pack from
    // there. Returns 0 = chunk done, 1 = record limit hit, -1 = error.
    int rangeWindowPackedChunk(size_t i, int64_t startUs, int64_t endUs,
                               std::vector<double>& out, size_t maxRecs,
                               uint64_t minIndex, uint64_t& lastIndex,
                               uint64_t& stackSum, std::string& err) {
        if (i >= chunks_.size()) { err = "chunk index out of range"; return -1; }
        const uint64_t base = chunks_[i].firstEvent;
        size_t emitted = 0;
        auto emitOne = [&](const Event& e, uint64_t idx) {
            const size_t old = out.size();
            out.resize(old + 7);
            double* r = out.data() + old;
            r[0] = double(e.timeUs) * 0.001;
            r[1] = double(e.lane);
            r[2] = double(e.side);
            r[3] = double(e.lengthUs) * 0.001;
            r[4] = double(uint32_t(e.kind) | (uint32_t(e.flags) << 8) |
                          (uint32_t(e.type) << 16));
            r[5] = double(e.stack);
            r[6] = double(idx);
            stackSum += e.stack ? e.stack : 1;
            lastIndex = idx;
            ++emitted;
        };
        const auto over = [&] { return maxRecs != 0 && emitted >= maxRecs; };
        {
            std::lock_guard<std::mutex> lk(cacheMutex_);
            if (Cached* hit = cacheFind(i)) {
                // Events with global index < minIndex form a prefix (index
                // order == time order) — skip straight to it.
                if (hit->events.empty() ||
                    minIndex > base + hit->events.size() - 1) {
                    hit->stamp = ++cacheStamp_;
                    cacheHits_.fetch_add(1, std::memory_order_relaxed);
                    return 0;
                }
                const size_t k =
                    minIndex > base ? size_t(minIndex - base) : 0;
                for (size_t j = k; j < hit->events.size(); ++j) {
                    const Event& e = hit->events[j];
                    if (e.timeUs >= endUs) break;
                    if (e.timeUs < startUs) continue;
                    emitOne(e, base + j);
                    if (over()) {
                        hit->stamp = ++cacheStamp_;
                        cacheHits_.fetch_add(1, std::memory_order_relaxed);
                        return 1;
                    }
                }
                hit->stamp = ++cacheStamp_;
                cacheHits_.fetch_add(1, std::memory_order_relaxed);
                return 0;
            }
        }
        // Miss: reuse the windowed decode path (inflight wait, whole-chunk
        // decode+cache when mostly covered, sliced decode otherwise).
        std::vector<Event> tmpEv;
        std::vector<uint64_t> tmpIdx;
        if (!rangeWindowChunk(i, startUs, endUs, tmpEv, tmpIdx, err))
            return -1;
        for (size_t k = 0; k < tmpEv.size(); ++k) {
            if (tmpIdx[k] < minIndex) continue;
            emitOne(tmpEv[k], tmpIdx[k]);
            if (over()) return 1;
        }
        return 0;
    }

    // rangeWindowPackedNotesChunk: same walk as rangeWindowPackedChunk but
    // emits final 5-double per-side pend records, skipping non-playable
    // events and stopping when either side's room is exhausted.
    // Returns 0 = chunk done, 1 = side room exhausted, -1 = error.
    int rangeWindowPackedNotesChunk(
            size_t i, int64_t startUs, int64_t endUs,
            std::vector<double>& out0, std::vector<double>& out1,
            size_t room0, size_t room1, uint64_t minIndex,
            uint64_t& lastIndex, int64_t& lastTimeUs, uint64_t& stackSum,
            PendFmt2* fmt2, std::string& err) {
        if (i >= chunks_.size()) { err = "chunk index out of range"; return -1; }
        const uint64_t base = chunks_[i].firstEvent;
        size_t emitted0 = 0, emitted1 = 0;
        auto emitOne = [&](const Event& e, uint64_t idx) -> int {
            // 0 = emitted, 1 = side full (stop), 2 = not playable (skip)
            const int lane = e.lane;
            const int side = e.side;
            if (lane > 3 || (side != 0 && side != 1)) return 2;
            std::vector<double>& out = side == 1 ? out1 : out0;
            if (fmt2) {
                // room0/room1 carry the TOTAL per-call logical room;
                // PendFmt2::add enforces it via callAccepted, which
                // accumulates across chunks within this call.
                const size_t room = side == 1 ? room1 : room0;
                const int rc = fmt2->add(
                    side, e.timeUs, double((side == 1 ? 0 : 4) + lane),
                    double(e.lengthUs) * 0.001,
                    double(e.stack > 1 ? e.stack : 1), double(idx),
                    room, out);
                if (rc != 0) return 1;
            } else {
                size_t& emitted = side == 1 ? emitted1 : emitted0;
                const size_t room = side == 1 ? room1 : room0;
                if (emitted >= room) return 1;
                const size_t old = out.size();
                out.resize(old + 5);
                double* r = out.data() + old;
                r[0] = double(e.timeUs) * 0.001;
                r[1] = double((side == 1 ? 0 : 4) + lane);
                r[2] = double(e.lengthUs) * 0.001;
                r[3] = double(e.stack > 1 ? e.stack : 1);
                r[4] = double(idx);
                ++emitted;
            }
            stackSum += e.stack ? e.stack : 1;
            lastIndex = idx;
            lastTimeUs = e.timeUs;
            return 0;
        };
        {
            std::lock_guard<std::mutex> lk(cacheMutex_);
            if (Cached* hit = cacheFind(i)) {
                if (hit->events.empty() ||
                    minIndex > base + hit->events.size() - 1) {
                    hit->stamp = ++cacheStamp_;
                    cacheHits_.fetch_add(1, std::memory_order_relaxed);
                    return 0;
                }
                const size_t k =
                    minIndex > base ? size_t(minIndex - base) : 0;
                for (size_t j = k; j < hit->events.size(); ++j) {
                    const Event& e = hit->events[j];
                    if (e.timeUs >= endUs) break;
                    if (e.timeUs < startUs) continue;
                    const int rc = emitOne(e, base + j);
                    if (rc == 1) {
                        hit->stamp = ++cacheStamp_;
                        cacheHits_.fetch_add(1, std::memory_order_relaxed);
                        return 1;
                    }
                }
                hit->stamp = ++cacheStamp_;
                cacheHits_.fetch_add(1, std::memory_order_relaxed);
                return 0;
            }
        }
        std::vector<Event> tmpEv;
        std::vector<uint64_t> tmpIdx;
        // Slice decodes deliver events straight into the pend conversion
        // via packedNotesSink (no Event-vector round-trip). Cache-hit and
        // whole-chunk paths still materialize vectors — drained below.
        PackedNotesSink sink;
        sink.fmt2 = fmt2;
        sink.out0 = &out0;
        sink.out1 = &out1;
        sink.room0 = room0;
        sink.room1 = room1;
        sink.minIndex = minIndex;
        sink.lastIndex = &lastIndex;
        sink.lastTimeUs = &lastTimeUs;
        sink.stackSum = &stackSum;
        if (!rangeWindowChunk(i, startUs, endUs, tmpEv, tmpIdx, err,
                              &sink, packedNotesSink, true))
            return -1;
        for (size_t k = 0; k < tmpEv.size(); ++k) {
            if (tmpIdx[k] < minIndex) continue;
            if (emitOne(tmpEv[k], tmpIdx[k]) == 1) return 1;
        }
        if (sink.stopped) return 1;
        return 0;
    }
};

// ------------------------------------------------------------ public API ---

bool Reader::open(const std::string& path, std::string& err) {
    close();
    FILE* f = std::fopen(path.c_str(), "rb");
    if (!f) { err = "cannot open " + path; return false; }
    auto p = std::make_shared<Impl>();
    p->decTotal_ = decTotal_;
    p->memBudget_ = memBudget_;
    p->recomputeLimits();
    p->f_ = f;
    p->path_ = path;
    if (!p->readHeader(err)) { std::fclose(f); return false; }
    impl_ = std::move(p);
    return true;
}

void Reader::close() {
    impl_.reset();
}

Reader::~Reader() { close(); }

const Info& Reader::info() const {
    static const Info kEmpty;
    return impl_ ? impl_->info_ : kEmpty;
}

const std::string& Reader::path() const {
    static const std::string kEmpty;
    return impl_ ? impl_->path_ : kEmpty;
}

bool Reader::isOpen() const { return impl_ && impl_->f_ != nullptr; }

void Reader::setMaxConcurrentDecodes(int n) {
    decTotal_ = std::max(1, n);
    if (impl_) { impl_->decTotal_ = decTotal_; impl_->decSem_.setTotal(decTotal_); }
}

void Reader::setMemoryBudgetBytes(uint64_t bytes) {
    memBudget_ = bytes;
    if (impl_) { impl_->memBudget_ = bytes; impl_->recomputeLimits(); }
}

uint64_t Reader::memoryBudgetBytes() const {
    return impl_ ? impl_->memBudget_ : memBudget_;
}

uint64_t Reader::cachedEvents() const {
    return impl_ ? impl_->cacheEvents_ : 0;
}

uint64_t Reader::cachedEventCapacity() const {
    return impl_ ? impl_->cacheCapEvents_ : 0;
}

void Reader::cacheStats(uint64_t& hits, uint64_t& misses,
                        uint64_t& decodes, uint64_t& bytesDecoded) const {
    hits = misses = decodes = bytesDecoded = 0;
    if (!impl_) return;
    hits = impl_->cacheHits_.load(std::memory_order_relaxed);
    misses = impl_->cacheMisses_.load(std::memory_order_relaxed);
    decodes = impl_->chunkDecodes_.load(std::memory_order_relaxed);
    bytesDecoded = impl_->bytesDecoded_.load(std::memory_order_relaxed);
}

void Reader::missPathStats(uint64_t& warm, uint64_t& range,
                           uint64_t& slice, uint64_t& chunk) const {
    warm = range = slice = chunk = 0;
    if (!impl_) return;
    warm = impl_->missWarm_.load(std::memory_order_relaxed);
    range = impl_->missRange_.load(std::memory_order_relaxed);
    slice = impl_->missSlice_.load(std::memory_order_relaxed);
    chunk = impl_->missChunk_.load(std::memory_order_relaxed);
}

void Reader::decodePhaseStats(uint64_t& readNs, uint64_t& emitNs,
                              uint64_t& storeNs) const {
    readNs = emitNs = storeNs = 0;
    if (!impl_) return;
    readNs = impl_->phReadNs_.load(std::memory_order_relaxed);
    emitNs = impl_->phEmitNs_.load(std::memory_order_relaxed);
    storeNs = impl_->phStoreNs_.load(std::memory_order_relaxed);
}

uint64_t Reader::compiledCacheBytes() const {
    return impl_ ? impl_->cpatBytes_.load(std::memory_order_relaxed) : 0;
}

int Reader::decodeSlotsInUse() const {
    return impl_ ? impl_->decSem_.inUseCount() : 0;
}

EvalStats Reader::evalStats() const {
    EvalStats s;
    if (impl_) s.add(impl_->evalStats_);
    return s;
}

bool Reader::uniqueStats(uint64_t& events, uint64_t& notes, std::string& err) {
    events = notes = 0;
    if (!impl_ || !impl_->f_) { err = "reader not open"; return false; }
    if (!impl_->loadPatterns(err)) return false;
    events = impl_->patUniqueEvents_;
    notes = impl_->patUniqueNotes_;
    return true;
}

bool Reader::patternBlob(std::vector<char>& out, std::string& err) {
    if (!impl_ || !impl_->f_) { err = "reader not open"; return false; }
    if (!impl_->loadPatterns(err)) return false;
    out = impl_->patternBlob_;
    return true;
}

bool Reader::patternRecs(std::vector<PatternRec>& out, std::string& err) {
    if (!impl_ || !impl_->f_) { err = "reader not open"; return false; }
    if (!impl_->loadPatterns(err)) return false;
    out = impl_->patterns_;
    return true;
}

bool Reader::chunkPayloadRaw(size_t i, std::vector<char>& out, std::string& err) {
    if (!impl_ || !impl_->f_) { err = "reader not open"; return false; }
    Impl& im = *impl_;
    if (i >= im.chunks_.size()) { err = "chunk index out of range"; return false; }
    const ChunkEnt& e = im.chunks_[i];
    const bool compressed = (e.flags & 1) != 0;
    if (!im.readSection(e.offset, compressed ? e.storedSize : 0, e.rawSize, compressed, out, err))
        return false;
    if (out.size() < 12 || crcOf(out.data(), out.size()) != e.crc) {
        err = "chunk checksum mismatch";
        return false;
    }
    return true;
}

std::string Reader::metaJson() {
    if (!impl_ || impl_->metaRaw_ == 0) return "";
    Impl& im = *impl_;
    std::vector<char> blob;
    std::string err;
    if (!im.readSection(im.metaOff_, im.metaStored_, im.metaRaw_, im.metaStored_ != 0, blob, err))
        return "";
    if (blob.size() < 4) return "";
    uint32_t want = getU32(reinterpret_cast<const unsigned char*>(blob.data() + blob.size() - 4));
    if (crcOf(blob.data(), blob.size() - 4) != want) return "";
    return std::string(blob.data(), blob.size() - 4);
}

bool Reader::embeddedAssets(std::vector<EmbeddedAsset>& out, std::string& err) {
    out.clear();
    if (!impl_ || !impl_->f_) { err = "reader not open"; return false; }
    Impl& im = *impl_;
    const uint64_t footerPos = im.fileSize_ >= kAssetsFooterSize
                                   ? im.fileSize_ - kAssetsFooterSize : 0;
    if (footerPos < kHeaderSize) return true;  // too small to hold a trailer
    std::vector<char> foot;
    if (!im.readRaw(footerPos, kAssetsFooterSize, foot, err)) return false;
    if (std::memcmp(foot.data(), kAssetsMagic, 8) != 0) return true;  // no trailer
    Cur fc{foot.data(), foot.data() + foot.size()};
    fc.skip(8);
    const uint64_t aoff = fc.u64();
    const uint32_t acrc = uint32_t(fc.u32());
    const uint32_t blobVersion = uint32_t(fc.u32());  // footer reserved
    if (!fc.ok || aoff < kHeaderSize || aoff > footerPos || blobVersion > 1) {
        err = "bad assets trailer";
        return false;
    }
    std::vector<char> blob;
    if (!im.readRaw(aoff, footerPos - aoff, blob, err)) return false;
    if (blob.size() < 4 || crcOf(blob.data(), blob.size()) != acrc) {
        err = "assets checksum mismatch";
        return false;
    }
    Cur bc{blob.data(), blob.data() + blob.size()};
    const uint32_t count = bc.u32();
    if (count > kMaxEmbeddedAssets) { err = "absurd asset count"; return false; }
    for (uint32_t i = 0; i < count; ++i) {
        EmbeddedAsset a;
        if (blobVersion) {
            const uint8_t type = bc.u8();
            if (!bc.ok || type > 1) { err = "bad assets trailer"; return false; }
            a.reference = type == 1;
        }
        const uint32_t nameLen = bc.u32();
        if (!bc.ok || nameLen > 4096 || size_t(bc.end - bc.p) < nameLen) {
            err = "bad assets trailer";
            return false;
        }
        a.name.assign(bc.p, bc.p + nameLen);
        bc.p += nameLen;
        const uint64_t dataSize = bc.u64();
        const uint64_t cap = a.reference ? 4096 : kMaxAssetBytes;
        if (!bc.ok || dataSize > cap || uint64_t(bc.end - bc.p) < dataSize) {
            err = "bad assets trailer";
            return false;
        }
        if (a.reference) {
            a.refPath.assign(bc.p, bc.p + dataSize);
        } else {
            a.data.assign(bc.p, bc.p + dataSize);
        }
        bc.p += dataSize;
        out.push_back(std::move(a));
    }
    if (!bc.ok || bc.p != bc.end) { err = "bad assets trailer"; return false; }
    return true;
}

int64_t Reader::chunkAtOrBefore(int64_t timeUs) const {
    if (!impl_ || impl_->chunks_.empty()) return -1;
    const auto& chunks = impl_->chunks_;
    size_t lo = 0, hi = chunks.size();
    while (lo < hi) {
        size_t mid = (lo + hi) / 2;
        if (chunks[mid].firstTimeUs <= timeUs) lo = mid + 1; else hi = mid;
    }
    return int64_t(lo) - 1;
}

bool Reader::chunkEvents(size_t i, std::vector<Event>& out, std::string& err) {
    if (!impl_) { err = "not open"; return false; }
    return impl_->chunkEvents(i, out, err);
}

bool Reader::range(int64_t startUs, int64_t endUs, std::vector<Event>& out,
                   std::string& err, std::vector<uint64_t>* indices) {
    if (!impl_) { err = "not open"; return false; }
    Impl& im = *impl_;
    if (endUs <= startUs || im.chunks_.empty()) return true;
    const auto& chunks = im.chunks_;
    // first chunk whose lastTimeUs >= startUs (lastTimeUs is non-decreasing,
    // enforced by readHeader)
    size_t lo = 0, hi = chunks.size();
    while (lo < hi) {
        size_t mid = (lo + hi) / 2;
        if (chunks[mid].lastTimeUs >= startUs) hi = mid; else lo = mid + 1;
    }
    for (size_t i = lo; i < chunks.size() && chunks[i].firstTimeUs < endUs; ++i)
        if (!im.rangeChunk(i, startUs, endUs, out, indices, err)) return false;
    return true;
}

bool Reader::rangeWindow(int64_t startUs, int64_t endUs, std::vector<Event>& out,
                         std::vector<uint64_t>& indices, std::string& err) {
    // Same chunk walk as range(), but cache misses decode only the requested
    // window instead of materializing the whole chunk. Returned indices are
    // identical to range()'s — positions in each chunk's full output.
    if (!impl_) { err = "not open"; return false; }
    Impl& im = *impl_;
    if (endUs <= startUs || im.chunks_.empty()) return true;
    const auto& chunks = im.chunks_;
    size_t lo = 0, hi = chunks.size();
    while (lo < hi) {
        size_t mid = (lo + hi) / 2;
        if (chunks[mid].lastTimeUs >= startUs) hi = mid; else lo = mid + 1;
    }
    for (size_t i = lo; i < chunks.size() && chunks[i].firstTimeUs < endUs; ++i)
        if (!im.rangeWindowChunk(i, startUs, endUs, out, indices, err)) return false;
    return true;
}

bool Reader::rangeWindowPacked(int64_t startUs, int64_t endUs,
                               std::vector<double>& out, size_t maxRecs,
                               uint64_t minIndex, uint64_t& lastIndex,
                               bool& completed, uint64_t& stackSum,
                               std::string& err) {
    if (!impl_) { err = "not open"; return false; }
    Impl& im = *impl_;
    completed = true;
    if (endUs <= startUs || im.chunks_.empty()) return true;
    const auto& chunks = im.chunks_;
    size_t lo = 0, hi = chunks.size();
    while (lo < hi) {
        size_t mid = (lo + hi) / 2;
        if (chunks[mid].lastTimeUs >= startUs) hi = mid; else lo = mid + 1;
    }
    size_t emitted = 0;
    for (size_t i = lo; i < chunks.size() && chunks[i].firstTimeUs < endUs; ++i) {
        if (maxRecs != 0 && emitted >= maxRecs) {
            completed = false;
            break;
        }
        const size_t outBefore = out.size();
        const size_t rem = maxRecs == 0 ? 0 : maxRecs - emitted;
        const int rc = im.rangeWindowPackedChunk(
            i, startUs, endUs, out, rem, minIndex, lastIndex, stackSum, err);
        emitted += (out.size() - outBefore) / 7;
        if (rc < 0) return false;
        if (rc == 1) { completed = false; break; }
    }
    return true;
}

bool Reader::rangeWindowPackedNotes(int64_t startUs, int64_t endUs,
                                    std::vector<double>& out0,
                                    std::vector<double>& out1,
                                    size_t room0, size_t room1,
                                    uint64_t minIndex, uint64_t& lastIndex,
                                    int64_t& lastTimeUs, bool& completed,
                                    uint64_t& stackSum, PendFmt2* fmt2,
                                    std::string& err) {
    if (!impl_) { err = "not open"; return false; }
    Impl& im = *impl_;
    completed = true;
    if (endUs <= startUs || im.chunks_.empty()) {
        if (fmt2) fmt2->flushAll(out0, out1);
        return true;
    }
    const auto& chunks = im.chunks_;
    size_t lo = 0, hi = chunks.size();
    while (lo < hi) {
        size_t mid = (lo + hi) / 2;
        if (chunks[mid].lastTimeUs >= startUs) hi = mid; else lo = mid + 1;
    }
    if (fmt2) fmt2->beginCall();
    size_t e0 = 0, e1 = 0;
    bool failed = false;
    for (size_t i = lo; i < chunks.size() && chunks[i].firstTimeUs < endUs; ++i) {
        const size_t o0 = out0.size(), o1 = out1.size();
        // Format 2: room0/room1 are the TOTAL per-call logical budget —
        // PendFmt2::add enforces them via callAccepted, so pass them
        // unchanged to every chunk. Format 1 keeps per-chunk remainder.
        const int rc = im.rangeWindowPackedNotesChunk(
            i, startUs, endUs, out0, out1,
            fmt2 ? room0 : (e0 < room0 ? room0 - e0 : 0),
            fmt2 ? room1 : (e1 < room1 ? room1 - e1 : 0),
            minIndex, lastIndex, lastTimeUs, stackSum, fmt2, err);
        if (fmt2) {
            e0 = size_t(fmt2->sides[0].callAccepted);
            e1 = size_t(fmt2->sides[1].callAccepted);
        } else {
            e0 += (out0.size() - o0) / 5;
            e1 += (out1.size() - o1) / 5;
        }
        if (rc < 0) { failed = true; break; }
        if (rc == 1) { completed = false; break; }
        if ((e0 >= room0 && room0 != SIZE_MAX) ||
            (e1 >= room1 && room1 != SIZE_MAX)) { completed = false; break; }
    }
    // Flush trailing timestamp spans on every exit path — buffered
    // records are committed debt (acceptedTotal already counted them),
    // so leaving them unflushed would starve the pend queue.
    if (fmt2) fmt2->flushAll(out0, out1);
    if (failed) return false;
    return true;
}

bool Reader::opLog(int64_t startUs, int64_t endUs, std::vector<OpSegment>& out,
                   std::string& err) {
    if (!impl_) { err = "not open"; return false; }
    Impl& im = *impl_;
    if (endUs <= startUs || im.chunks_.empty()) return true;
    const auto& chunks = im.chunks_;
    size_t lo = 0, hi = chunks.size();
    while (lo < hi) {
        size_t mid = (lo + hi) / 2;
        if (chunks[mid].lastTimeUs >= startUs) hi = mid; else lo = mid + 1;
    }
    for (size_t i = lo; i < chunks.size() && chunks[i].firstTimeUs < endUs; ++i)
        if (!im.chunkOps(chunks[i], i, out, err)) return false;
    return true;
}

bool Reader::chunkTimeRange(size_t i, int64_t& firstUs, int64_t& lastUs) const {
    if (!impl_ || i >= impl_->chunks_.size()) return false;
    firstUs = impl_->chunks_[i].firstTimeUs;
    lastUs = impl_->chunks_[i].lastTimeUs;
    return true;
}

int64_t Reader::durationUs() const {
    if (!impl_ || impl_->chunks_.empty()) return 0;
    return impl_->chunks_.back().lastTimeUs;
}

std::future<bool> Reader::chunkEventsAsync(size_t i, std::vector<Event>* out) {
    // The worker holds its own reference to the Impl, so destroying the
    // Reader cannot free the file state mid-decode.
    std::shared_ptr<Impl> im = impl_;
    if (!im || !out) return std::async(std::launch::deferred, [] { return false; });
    return std::async(std::launch::async, [im, i, out]() {
        std::string err;
        return im->chunkEvents(i, *out, err);
    });
}

std::future<bool> Reader::warmChunkAsync(size_t i) {
    std::shared_ptr<Impl> im = impl_;
    if (!im) return std::async(std::launch::deferred, [] { return false; });
    return std::async(std::launch::async, [im, i]() {
        std::string err;
        return im->warmChunk(i, err);
    });
}

std::future<bool> Reader::warmChunksAsync(size_t first, size_t last) {
    std::shared_ptr<Impl> im = impl_;
    if (!im || last <= first) return std::async(std::launch::deferred, [] { return false; });
    return std::async(std::launch::async, [im, first, last]() {
        bool ok = true;
        std::string err;
        for (size_t i = first; i < last; ++i)
            ok = im->warmChunk(i, err) && ok;
        return ok;
    });
}

// -------------------------------------------------------- pattern log ----

bool PatternLogger::open(Reader& rd, const std::string& path, std::string& err) {
    close();
    FILE* f = std::fopen(path.c_str(), "wb");
    if (!f) { err = "cannot open pattern log file"; return false; }
    rd_ = &rd;
    f_ = f;
    path_ = path;
    winStartUs_ = 0;
    prevHorizonUs_ = -1;
    written_.clear();
    prevPatId_ = -1;
    instances_ = changes_ = 0;
    std::fprintf(f_, "# RAID pattern log\n");
    return true;
}

void PatternLogger::close() {
    if (f_) {
        std::string err;
        (void)tick(INT64_MAX, err);  // flush any tail the playhead never reached
        std::fprintf(f_, "# end: %llu pattern instances, %llu pattern->pattern changes\n",
                     (unsigned long long)instances_, (unsigned long long)changes_);
        std::fclose(f_);
        f_ = nullptr;
    }
    rd_ = nullptr;
    written_.clear();
}

bool PatternLogger::tick(int64_t horizonUs, std::string& err) {
    if (!f_) return true;
    if (horizonUs <= prevHorizonUs_) return true;
    std::vector<Reader::OpSegment> segs;
    // Only chunks overlapping the new stretch are walked; the boundary
    // chunk is re-read but its already-logged segments are skipped by the
    // per-chunk ordinal in written_.
    if (!rd_->opLog(winStartUs_, horizonUs, segs, err)) return false;
    uint32_t lastChunk = UINT32_MAX, pos = 0;
    for (const Reader::OpSegment& s : segs) {
        // Segments are emitted in time order; the first one starting at
        // or past the horizon means the rest of the log is still future.
        if (s.startUs >= horizonUs) break;
        if (s.chunk != lastChunk) { lastChunk = s.chunk; pos = 0; }
        uint32_t& w = written_[s.chunk];
        ++pos;
        if (pos <= w) continue;
        w = pos;
        if (s.kind == 2) {
            ++instances_;
            const bool change = prevPatId_ >= 0 && int64_t(s.count) != prevPatId_;
            if (change) {
                ++changes_;
                std::fprintf(f_, ">>> pattern change #%lld -> #%u\n",
                             (long long)prevPatId_, s.count);
            }
            prevPatId_ = int64_t(s.count);
            std::fprintf(f_,
                         "pat#%-6u x%-4u chunk %-3u [%10.1f - %10.1f ms]  pitch%+d lane%+d\n",
                         s.count, s.aux, s.chunk, double(s.startUs) / 1000.0,
                         double(s.endUs) / 1000.0, s.pitchDelta, s.laneDelta);
        } else {
            prevPatId_ = -1;  // literals break pattern-to-pattern adjacency
            std::fprintf(f_, "lit      chunk %-3u [%10.1f - %10.1f ms]  %u events\n",
                         s.chunk, double(s.startUs) / 1000.0,
                         double(s.endUs) / 1000.0, s.count);
        }
    }
    winStartUs_ = horizonUs;
    prevHorizonUs_ = horizonUs;
    return true;
}

}  // namespace gh::raid
