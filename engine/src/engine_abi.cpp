// engine_abi.cpp — C ABI implementation over the native ChartStream.
// See docs/ICHART_SOURCE.md §6 for the boundary contract.
//
// The pump/convert policy mirrors PlaybackFeed::advance (raid_chart.cpp)
// slice-for-slice — same lookahead, slice size, emergency floor, prefetch
// horizon — minus the Session: events are emitted to the caller instead of
// appended to lanes.

#include "engine_abi.h"
#include "raid.hpp"
#include "raid_chart.hpp"
#include "chart.hpp"
#include "chart_stream.hpp"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <limits>
#include <memory>
#include <string>
#include <vector>

namespace gh::raid {

// Same bounds as PlaybackFeed — keep in sync with raid_chart.hpp.
namespace {

constexpr int64_t kSliceUs = 50000;
constexpr int kMaxFetchSlices = 3;
constexpr int64_t kEmergencyAheadUs = 500000;
constexpr int kMaxEmergencySlices = 16;
constexpr double kLookaheadMs = 4000.0;
constexpr double kPrefetchMs = 16000.0;
// Undrained pending-record backlog cap, counted against the total
// in-flight budget below. pendingNotes costs ~56 B/record; 2M records
// ≈ 112 MiB worst case. Past this the pump stalls (fedUs/fedIndex
// preserved) instead of growing without bound — a lagging song beats
// an OOM freeze. (Previously only part of the pipeline was counted, so
// `pending` could grow without limit while the consumer fell behind —
// the E404C memory-exhaustion path.)
constexpr size_t kMaxBufferedEvents = size_t(2) << 20;
// Pending records awaiting the caller's drain are capped at half the
// total budget so a stalled consumer cannot starve the fetch side
// entirely; the pump simply pauses until drainPending catches up.
constexpr size_t kMaxPendingEvents = size_t(1) << 20;
// Reclaim a consumed vector prefix once this many entries sit before the
// cursor. Each compaction copies only the live tail, so the amortized
// cost is O(1) per event; the prefix's capacity is actually released
// (a plain clear() cannot free memory until the tail is also gone).
constexpr size_t kCompactThreshold = size_t(1) << 18;

}  // namespace

// ABI handle — owned by gh_engine_open/close, opaque to callers.
// stream != null → RAID engine; stream == null → JSON engine with
// materialized notes in jsonChart (emitted in time order by poll).
struct AbiEngine {
    std::unique_ptr<ChartStream> stream;
    Chart meta;
    Chart jsonChart;
    size_t jsonCursor = 0;

    // Scratch targets for prefix compaction: vectors can only release
    // memory from the back, so a consumed prefix would otherwise stay
    // resident until the buffer fully drains — during a sustained
    // dense-chart burst the backlog grew past 170M events (~5 GiB) even
    // though the unconsumed backlog was capped. compactPrefix() moves
    // the live tail into scratch and swaps, bounding total size.
    // Resume cursor for the packed pump: global expanded-event index of
    // the last record appended to pendingNotes (+1). Global indices are
    // monotonic with event time, so (fedUs, fedIndex) resumes a
    // record-limit stop without duplicating or dropping events.
    uint64_t fedIndex = 0;
    int64_t fedUs = std::numeric_limits<int64_t>::min() / 4;
    int64_t prefetchUs = 0;
    uint64_t fedEvents = 0;
    // Instantaneous-rate trackers for the prefetch lead computation:
    // fedEvents/fedUs averaged over the whole song underestimates dense-
    // section rates (sparse intro drags the mean down ~2.5x), which used
    // to leave the prefetch horizon beyond what the LRU can hold.
    uint64_t lastPrefFedEvents = 0;
    int64_t lastPrefFedUs = 0;
    double lastPrefLeadMs = kPrefetchMs;
    bool prefetchEnabled = true;
    // Stack-weighted counterpart of fedEvents: each Event carries `stack`
    // merged notes, so the logical note count is sum(stack), not the
    // physical event count (e.g. 173M events -> 11T notes on e404c).
    uint64_t fedStack = 0;

    // Converted-but-undrained events awaiting the caller's buffer, stored
    // as packed 7-double records (fully lossless vs GhGameplayEvent):
    //   [timeMs, lane, side, lengthMs, packedKFT, stack, id]
    // packedKFT = noteKind | noteFlags<<8 | noteType<<16 — exact in a
    // double. kind is always GH_EVENT_NOTE and aux always 0 for engine
    // events. The hot poll_notes path packs straight from these records;
    // the C API drain reconstructs GhGameplayEvent on demand (cold path).
    std::vector<double> pendingNotes;
    std::vector<double> pendingNotesScratch;
    size_t pendingPos = 0;  // element cursor into pendingNotes (x7 per rec)

    // Post-delivery per-side note pend — the strumline's pending queue,
    // kept native so the hot path never copies records into Haxe arrays.
    // 5 doubles per record: [timeMs, data, lengthMs, stack, id] where
    // data = sideIndex*4 + lane (0 opponent -> 4+lane, 1 player -> lane).
    // Appended by gh_engine_poll_notes, consumed by gh_engine_pend_consume.
    std::vector<double> notePend[2];
    std::vector<double> notePendScratch[2];
    size_t notePendPos[2] = {0, 0};
    size_t maxBuffered = kMaxBufferedEvents;

    // Format-2 pend element stream (RUN_DESCRIPTOR_ABI.md v2). Active
    // when pendFormat == 2 — raid engines default to 2 unless
    // RAID_JUDGE_STRICT is set or the consumer pinned 1 via
    // gh_engine_set_pend_format. JSON engines always stay on 1.
    PendFmt2 fmt2;
    int pendFormat = 1;
    // Live format-2 queue accounting: logical notes / elements currently
    // in notePend (unconsumed). Maintained incrementally — emitter
    // accepts fold in after each pumpPackedNotes call, literal appends
    // (drainPendingNotes) count directly, consume/expire subtract.
    uint64_t pendLiveLogical[2] = {0, 0};
    uint64_t pendLiveElements[2] = {0, 0};
    uint64_t fmt2SeenAccepted[2] = {0, 0};
    uint64_t fmt2SeenElements[2] = {0, 0};

    double lastPumpMs = 0, lastConvertMs = 0;
    std::string lastErr;

    // True when the .raid meta section carried stack-weighted
    // playerNotes/opponentNotes — note_total() can then answer from meta
    // in O(1) instead of expanding every chunk in the file (which is
    // impossible for trillion-event charts and used to stall song start
    // for tens of seconds on dense ones).
    bool metaHasTotals = false;

    // Cached stack-weighted note totals per side (-1 = all); <0 = not
    // computed yet. Index by side+1 so -1..2 map to 0..3.
    double noteTotals[4] = {-1, -1, -1, -1};
};

namespace {

void setErr(char* err, size_t len, const std::string& msg) {
    if (err && len) std::snprintf(err, len, "%s", msg.c_str());
}

// Reclaim the consumed prefix of a vector+cursor pair by moving the live
// tail into scratch and swapping — O(tail) copy, amortized over the
// consumed prefix, and it actually releases the prefix's memory (unlike
// waiting for a full drain, which may never come during saturation).
template <typename T, typename U>
void compactPrefix(std::vector<T>& buf, std::vector<U>& scratch, size_t& pos,
                   size_t threshold) {
    if (pos >= buf.size()) {
        buf.clear();
        scratch.clear();
        pos = 0;
        return;
    }
    if (pos < threshold) return;
    scratch.assign(buf.begin() + pos, buf.end());
    buf.swap(scratch);
    pos = 0;
}

// Top up pendingNotes toward (nowMs + lookahead) in bounded slices via
// the packed pump (7-double records appended directly — no Event or
// index-vector staging). Mirrors PlaybackFeed::advance's fetch phases
// including the emergency catch-up floor.
GhGameplayEvent convertNote(const gh::Note& n, uint64_t idx) {
    GhGameplayEvent g{};
    g.timeMs = n.time;
    g.kind = GH_EVENT_NOTE;
    g.lane = n.lane;
    g.side = n.side;
    g.lengthMs = float(n.length);
    g.noteKind = n.kind;
    g.noteFlags = n.flags;
    g.noteType = n.type;
    g.stack = n.stack;
    g.id = idx;
    return g;
}

// V-Slice convention: "<song>-metadata.json" sits beside the chart files.
// Given a chart path, find the best-matching metadata file in its dir.
std::string findMetadataJson(const std::string& chartPath) {
    namespace fs = std::filesystem;
    std::error_code ec;
    const fs::path p(chartPath);
    const fs::path dir = p.parent_path();
    if (dir.empty()) return "";
    std::string stem = p.stem().string();
    // "bopeebo-Normal" -> "bopeebo" (strip trailing -<word>)
    const size_t dash = stem.find_last_of('-');
    if (dash != std::string::npos) stem = stem.substr(0, dash);
    std::string best, first;
    for (fs::directory_iterator it(dir, ec), end; !ec && it != end; ++it) {
        if (!it->is_regular_file(ec)) continue;
        std::string fn = it->path().filename().string();
        if (fn.size() < 14) continue;
        std::string low = fn;
        for (char& c : low) c = char(std::tolower((unsigned char)c));
        if (low.substr(low.size() - 14) != "-metadata.json") continue;
        const std::string full = it->path().string();
        if (first.empty()) first = full;
        const std::string prefix = fn.substr(0, fn.size() - 14);
        std::string pl = prefix, sl = stem;
        for (char& c : pl) c = char(std::tolower((unsigned char)c));
        for (char& c : sl) c = char(std::tolower((unsigned char)c));
        if (pl == sl && (best.empty() || prefix.size() > best.size()))
            best = full;
    }
    return best.empty() ? first : best;
}

size_t notePendCap();
size_t notePendCount(const AbiEngine& eng, int side);

// Format-2 pend element stream helpers (RUN_DESCRIPTOR_ABI.md v2) —
// defined below with the rest of the pend machinery.
bool fmt2Active(const AbiEngine& eng);
size_t pendElementCap();
size_t pendByteCap();
void foldFmt2(AbiEngine& eng);
size_t pendLiveLogicalCount(const AbiEngine& eng, int side);
void consumeElements(AbiEngine& eng, int side, size_t count);
int32_t pendExpireFmt2(AbiEngine& eng, int side, double songStartMs,
                       double hitWindowStartMs, GhPendExpire* out);

bool pumpAndConvert(AbiEngine& eng, double nowMs, double horizonMs,
                    std::string& err, bool notesOnly = false) {
    // horizonMs <= 0 keeps the historical fixed lookahead; callers that
    // know their consumption window (e.g. strumline render distance) pass
    // a tighter horizon so resident event counts stay proportional to
    // what can actually be used, not to a fixed seconds-of-chart span.
    const double lookMs = horizonMs > 0 ? horizonMs : kLookaheadMs;
    const int64_t endUs =
        int64_t(std::max(0.0, nowMs + lookMs) * 1000.0);
    eng.lastPumpMs = eng.lastConvertMs = 0;
    // Two feed modes share this loop:
    //  - notesOnly (the game's hot path): the packed pump appends final
    //    5-double per-side pend records straight into notePend — no
    //    pendingNotes staging and no drainPendingNotes pass at all.
    //  - default (C API / tests): 7-double pending records into
    //    pendingNotes, later split into notePend by drainPendingNotes.
    const auto backlog = [&eng, notesOnly]() -> size_t {
        if (notesOnly) {
            if (fmt2Active(eng))
                return size_t(eng.pendLiveLogical[0] +
                              eng.pendLiveLogical[1]);
            return notePendCount(eng, 0) + notePendCount(eng, 1);
        }
        return (eng.pendingNotes.size() - eng.pendingPos) / 7;
    };
    {
        const auto p0 = std::chrono::steady_clock::now();
        const int64_t emergencyUs =
            int64_t(std::max(0.0, nowMs) * 1000.0) + kEmergencyAheadUs;
        int slices = 0;
        while (eng.fedUs < endUs &&
               backlog() < eng.maxBuffered &&
               (eng.fedUs < emergencyUs ? slices < kMaxEmergencySlices
                                        : slices < kMaxFetchSlices)) {
            const int64_t sliceEnd = eng.fedUs < 0
                ? std::min(endUs, kSliceUs)
                : std::min(endUs, eng.fedUs + kSliceUs);
            if (notesOnly) {
                // Hot path: emit final 5-double per-side pend records
                // straight into notePend. Per-side room = cap minus live
                // (unconsumed) records; the pump stops at the first
                // playable event whose side queue is full — the same
                // backpressure drainPendingNotes used to apply.
                // Format 2: room is in LOGICAL notes; the element and
                // byte budgets additionally throttle emission (spec §7).
                const bool f2 = fmt2Active(eng);
                const size_t live0 = f2 ? size_t(eng.pendLiveLogical[0])
                                        : notePendCount(eng, 0);
                const size_t live1 = f2 ? size_t(eng.pendLiveLogical[1])
                                        : notePendCount(eng, 1);
                const size_t pcap = notePendCap();
                size_t room0 = pcap > live0 ? pcap - live0 : 0;
                size_t room1 = pcap > live1 ? pcap - live1 : 0;
                if (f2) {
                    const size_t ecap = pendElementCap();
                    const size_t bcap = pendByteCap();
                    // Unflushed emitter spans are committed debt already
                    // counted in pendLiveLogical; reserve their worst-case
                    // literal footprint (5 doubles/record, 1 element each)
                    // so the byte/element budgets can't be overrun by the
                    // end-of-call flush.
                    const size_t pendRec0 = eng.fmt2.sides[0].rec.size() / 5;
                    const size_t pendRec1 = eng.fmt2.sides[1].rec.size() / 5;
                    const size_t d0 =
                        eng.notePend[0].size() - eng.notePendPos[0];
                    const size_t d1 =
                        eng.notePend[1].size() - eng.notePendPos[1];
                    const uint64_t effE0 =
                        eng.pendLiveElements[0] + pendRec0;
                    const uint64_t effE1 =
                        eng.pendLiveElements[1] + pendRec1;
                    const size_t used0 = d0 + 5 * pendRec0;
                    const size_t used1 = d1 + 5 * pendRec1;
                    const size_t byteRoom0 =
                        bcap > used0 ? (bcap - used0) / 5 : 0;
                    const size_t byteRoom1 =
                        bcap > used1 ? (bcap - used1) / 5 : 0;
                    room0 = std::min(room0, byteRoom0);
                    room1 = std::min(room1, byteRoom1);
                    if (effE0 >= ecap) room0 = 0;
                    if (effE1 >= ecap) room1 = 0;
                }
                if (room0 == 0 && room1 == 0) break;
                const size_t b0 = eng.notePend[0].size();
                const size_t b1 = eng.notePend[1].size();
                eng.notePend[0].reserve(b0 + std::min<size_t>(room0, size_t(1) << 16) * 5);
                eng.notePend[1].reserve(b1 + std::min<size_t>(room1, size_t(1) << 16) * 5);
                uint64_t lastIdx = eng.fedIndex;
                int64_t lastTimeUs = eng.fedUs;
                bool completed = true;
                uint64_t stackSum = 0;
                const uint64_t accB0 = eng.fmt2.sides[0].acceptedTotal;
                const uint64_t accB1 = eng.fmt2.sides[1].acceptedTotal;
                if (!eng.stream->pumpPackedNotes(
                        eng.fedUs, sliceEnd, eng.notePend[0],
                        eng.notePend[1], room0, room1,
                        eng.fedIndex, lastIdx, lastTimeUs, completed,
                        stackSum, f2 ? &eng.fmt2 : nullptr, err)) {
                    if (f2) foldFmt2(eng);  // accepts may have landed
                    eng.lastPumpMs = std::chrono::duration<double, std::milli>(
                        std::chrono::steady_clock::now() - p0).count();
                    return false;
                }
                // fedEvents counts playable records accepted — format 2
                // tracks them as logical notes (acceptedTotal deltas).
                const size_t emitted = f2
                    ? size_t((eng.fmt2.sides[0].acceptedTotal - accB0) +
                             (eng.fmt2.sides[1].acceptedTotal - accB1))
                    : (eng.notePend[0].size() - b0 +
                       eng.notePend[1].size() - b1) / 5;
                if (f2) foldFmt2(eng);
                eng.fedEvents += emitted;
                eng.fedStack += stackSum;
                if (emitted > 0) {
                    eng.fedIndex = lastIdx + 1;
                    if (!completed) {
                        // Resume after the last emitted record; fedIndex
                        // dedups same-timestamp runs exactly.
                        eng.fedUs = lastTimeUs;
                        break;
                    }
                } else if (!completed) {
                    // No room anywhere — backpressure; wait for the
                    // consumer to drain before retrying this window.
                    break;
                }
                eng.fedUs = sliceEnd;
                ++slices;
                continue;
            }
            // Records this slice may append: bounded by the pending cap
            // and the backlog budget so a dense burst can't overshoot
            // either queue (a 50 ms slice at ~5M ev/s is ~250k records).
            const size_t unconv = backlog();
            size_t room = kMaxPendingEvents > unconv
                ? kMaxPendingEvents - unconv : 0;
            const size_t budRoom = eng.maxBuffered > unconv
                ? eng.maxBuffered - unconv : 0;
            room = std::min(room, budRoom);
            if (room == 0) break;
            eng.pendingNotes.reserve(eng.pendingNotes.size() +
                std::min<size_t>(room, size_t(1) << 18) * 7);
            const size_t before = eng.pendingNotes.size();
            uint64_t lastIdx = eng.fedIndex;
            bool completed = true;
            uint64_t stackSum = 0;
            if (!eng.stream->pumpPacked(eng.fedUs, sliceEnd,
                                        eng.pendingNotes, room,
                                        eng.fedIndex, lastIdx, completed,
                                        stackSum, err)) {
                eng.lastPumpMs = std::chrono::duration<double, std::milli>(
                    std::chrono::steady_clock::now() - p0).count();
                return false;
            }
            const size_t emitted = (eng.pendingNotes.size() - before) / 7;
            eng.fedEvents += emitted;
            eng.fedStack += stackSum;
            if (emitted > 0) eng.fedIndex = lastIdx + 1;
            if (!completed) {
                // Record cap hit mid-window: resume exactly after the
                // last emitted record — fedUs = its event time (the
                // fedIndex cursor dedups the same-timestamp run).
                // Records are 7 doubles; r[0] sits 7 elements from the end.
                eng.fedUs = int64_t(
                    eng.pendingNotes[eng.pendingNotes.size() - 7] * 1000.0);
                break;
            }
            eng.fedUs = sliceEnd;
            ++slices;
        }
        eng.lastPumpMs = std::chrono::duration<double, std::milli>(
            std::chrono::steady_clock::now() - p0).count();
    }
    // Prefetch — anchored at fedUs_ (the real consumption frontier) and
    // bounded by what the chunk LRU can retain. Workers may decode ahead,
    // but the LRU evicts by event count: requesting more than ~half the
    // event budget ahead means tail chunks are evicted before the pump
    // reaches them — the decode is wasted AND the pump still pays a
    // synchronous miss (the E404C thrash: em≈stream, ~every chunk decoded
    // ~twice). Lead = capacity / instantaneous feed rate.
    if (eng.prefetchEnabled && endUs >= eng.prefetchUs) {
        double leadMs = kPrefetchMs;
        const uint64_t cap = eng.stream->cachedEventCapacity();
        if (eng.fedUs > 0 && eng.fedEvents > eng.lastPrefFedEvents &&
            eng.fedUs > eng.lastPrefFedUs && cap > 0) {
            const double evPerSec =
                double(eng.fedEvents - eng.lastPrefFedEvents) * 1e6 /
                double(eng.fedUs - eng.lastPrefFedUs);
            // cap/4, not cap/2: every chunk can be inserted twice (once
            // by a doomed prefetch, once by the pump miss that follows
            // its eviction), so the effective window in song-time is
            // cap/(2*rate). A lead at cap/2 sits exactly on the eviction
            // boundary -> frontier chunks die just before the pump reads
            // them -> hits≈0 miss cascade. cap/4 keeps ~2x margin.
            const double fitSec = double(cap / 4) / std::max(1.0, evPerSec);
            // Floor 250ms: below that workers cannot stay ahead of even a
            // modest decode burst; the LRU still bounds the real window.
            leadMs = std::min(kPrefetchMs, std::max(250.0, fitSec * 1000.0));
        }
        const int64_t targetUs = std::max<int64_t>(eng.fedUs, 0) +
                                 int64_t(leadMs * 1000.0);
        // Anchor at fedUs (not 0): prefetch re-requests the whole
        // [fedUs, fedUs+lead] window each call so chunks evicted during
        // stalls get re-warmed; chunks behind fedUs are already consumed.
        eng.stream->prefetch(std::max<int64_t>(eng.fedUs, 0), targetUs,
                             int64_t(leadMs * 1000.0));
        eng.lastPrefFedEvents = eng.fedEvents;
        eng.lastPrefFedUs = eng.fedUs;
        eng.lastPrefLeadMs = leadMs;
        eng.prefetchUs = endUs + int64_t(leadMs * 500.0);
    }
    return true;
}

// Rebuild a GhGameplayEvent from a packed pending record. kind is always
// GH_EVENT_NOTE and aux always 0 — both were constants in convert().
GhGameplayEvent reconstructNoteRec(const double* r) {
    GhGameplayEvent g;
    g.timeMs = r[0];
    g.kind = GH_EVENT_NOTE;
    g.lane = int32_t(r[1]);
    g.side = int32_t(r[2]);
    g.lengthMs = float(r[3]);
    const uint32_t kft = uint32_t(r[4]);
    g.noteKind = uint8_t(kft & 0xFF);
    g.noteFlags = uint8_t((kft >> 8) & 0xFF);
    g.noteType = uint16_t((kft >> 16) & 0xFFFF);
    g.stack = uint16_t(r[5]);
    g.aux = 0;
    g.id = uint64_t(r[6]);
    return g;
}

size_t drainPending(AbiEngine& eng, GhGameplayEvent* buf, size_t capacity) {
    const size_t avail = (eng.pendingNotes.size() - eng.pendingPos) / 7;
    const size_t n = std::min(avail, capacity);
    const double* src = eng.pendingNotes.data() + eng.pendingPos;
    for (size_t i = 0; i < n; ++i)
        buf[i] = reconstructNoteRec(src + i * 7);
    eng.pendingPos += n * 7;
    compactPrefix(eng.pendingNotes, eng.pendingNotesScratch, eng.pendingPos,
                  kCompactThreshold * 7);
    return n;
}

// Per-side pend record cap (records, not bytes). Matches the strumline's
// noteCap (RAID_NOTE_CAP, default 131072) so native backpressure engages
// at the same boundary the Haxe `capped` check uses — a larger native
// cap just lets the queue overshoot into bursty drain spikes.
size_t notePendCap() {
    static const size_t cap = [] {
        const char* e = std::getenv("RAID_NOTE_CAP");
        const long v = e ? std::strtol(e, nullptr, 10) : 0;
        return size_t(v > 0 ? std::min<long>(v, 1 << 20) : 131072);
    }();
    return cap;
}

size_t notePendCount(const AbiEngine& eng, int side) {
    return (eng.notePend[side].size() - eng.notePendPos[side]) / 5;
}

// ---- format-2 element stream (RUN_DESCRIPTOR_ABI.md v2) --------------
// Element walk helpers shared by the C API and pend_expire. Layout:
//   literal: [timeMs>=0, data, lengthMs, stack, uid]          (5 doubles)
//   BLOCK :  [-1, timeMs, G, per-group {data, lengthMs, count,
//             stackMode, stack0, stackStep, excCount,
//             exc(2*excCount), uidSegCount, uidSegs(3*uidSegCount)}]
//   BLOCK :  [-1, tMs, G, per-group {data, lengthMs, count, stackMode,
//             stack0, stackStep, excCount, exc pairs, segCount,
//             seg triples}]                                       (3+)
//   RUN   :  [-2, t0, dt, count, data, lengthMs, stack0,
//             stackStep, uid0, uidStep]                       (10 doubles)
//   REPEAT:  [-3, t0, dt, R, uidRepStep, G, BLOCK group bytes
//             verbatim with repeat-0 uid segments]           (6+)
//             Repeat r sits at t0 + r*dt; every uid is shifted by
//             r*uidRepStep. Stack encodings are identical per repeat.
// Field counts are validated so a corrupt stream can't send the walk
// out of bounds; 0 means "not a valid element".

// Walk the per-group section shared by BLOCK (off 3, G at [2]) and
// REPEAT (off 6, G at [5]). Returns the offset just past the last
// group, or 0 on a corrupt field.
size_t pendElemBodySize(const double* p, size_t off, int64_t G) {
    for (int64_t g = 0; g < G; ++g) {
        const double excD = p[off + 6];
        const int64_t exc = int64_t(excD);
        if (excD != double(exc) || exc < 0 || exc > 65536) return 0;
        const size_t segPos = off + 7 + 2 * size_t(exc);
        const double segsD = p[segPos];
        const int64_t segs = int64_t(segsD);
        if (segsD != double(segs) || segs < 1 || segs > 64) return 0;
        off = segPos + 1 + 3 * size_t(segs);
    }
    return off;
}

size_t pendElemSize(const double* p) {
    if (p[0] >= 0.0) return 5;
    if (p[0] == -2.0) return 10;
    size_t off;
    int64_t G;
    if (p[0] == -1.0) {
        G = int64_t(p[2]);
        off = 3;
    } else if (p[0] == -3.0) {
        if (p[3] < 1.0) return 0;
        G = int64_t(p[5]);
        off = 6;
    } else {
        return 0;
    }
    if (G < 1 || G > 4096) return 0;
    return pendElemBodySize(p, off, G);
}

// First-note timeMs of the element (literal: tag; BLOCK/RUN: [1]).
double pendElemTime(const double* p) {
    return p[0] >= 0.0 ? p[0] : p[1];
}

// Logical notes in the shared BLOCK/REPEAT group section (physical
// count — stack multiplicity NOT applied).
double pendElemBodyLogical(const double* p, size_t off, int64_t G) {
    double n = 0;
    for (int64_t g = 0; g < G; ++g) {
        n += p[off + 2];
        const int64_t exc = int64_t(p[off + 6]);
        const int64_t segs = int64_t(p[off + 7 + 2 * size_t(exc)]);
        off += 8 + 2 * size_t(exc) + 3 * size_t(segs);
    }
    return n;
}

// Logical notes (physical count — stack multiplicity NOT applied).
double pendElemLogical(const double* p) {
    if (p[0] >= 0.0) return 1.0;
    if (p[0] == -2.0) return p[3];
    if (p[0] == -1.0) return pendElemBodyLogical(p, 3, int64_t(p[2]));
    if (p[0] == -3.0)
        return p[3] * pendElemBodyLogical(p, 6, int64_t(p[5]));
    return 0.0;
}

bool fmt2Active(const AbiEngine& eng) {
    return eng.stream != nullptr && eng.pendFormat == 2;
}

// Format-2 budgets (spec §7): pendLogicalCap = RAID_NOTE_CAP (shared
// with format 1 via notePendCap), pendElementCap = RAID_PEND_ELEMS
// (default 1<<20 elements/side), pendByteCap = RAID_PEND_BYTES
// (default 1<<24 doubles/side).
size_t pendElementCap() {
    static const size_t cap = [] {
        const char* e = std::getenv("RAID_PEND_ELEMS");
        const long v = e ? std::strtol(e, nullptr, 10) : 0;
        return size_t(v > 0 ? std::min<long>(v, 1 << 24) : 1 << 20);
    }();
    return cap;
}

size_t pendByteCap() {
    static const size_t cap = [] {
        const char* e = std::getenv("RAID_PEND_BYTES");
        const long long v = e ? std::strtoll(e, nullptr, 10) : 0;
        return size_t(v > 0 ? v : (1ll << 24));
    }();
    return cap;
}

// Fold emitter accept/element deltas into the live queue counters.
// Call after every pumpPackedNotes (and after a format-downgrade
// flushAllLiteral) so pendLive* mirrors notePend contents.
void foldFmt2(AbiEngine& eng) {
    for (int s = 0; s < 2; ++s) {
        eng.pendLiveLogical[s] +=
            eng.fmt2.sides[s].acceptedTotal - eng.fmt2SeenAccepted[s];
        eng.pendLiveElements[s] +=
            eng.fmt2.sides[s].elementsTotal - eng.fmt2SeenElements[s];
        eng.fmt2SeenAccepted[s] = eng.fmt2.sides[s].acceptedTotal;
        eng.fmt2SeenElements[s] = eng.fmt2.sides[s].elementsTotal;
    }
}

size_t pendLiveLogicalCount(const AbiEngine& eng, int side) {
    return fmt2Active(eng) ? size_t(eng.pendLiveLogical[side])
                           : notePendCount(eng, side);
}

// Format-2 consume: drop `count` ELEMENTS (not records) from the front
// of side's queue and update the live counters.
void consumeElements(AbiEngine& eng, int side, size_t count) {
    std::vector<double>& v = eng.notePend[side];
    const double* base = v.data();
    size_t pos = eng.notePendPos[side];
    size_t i = 0;
    double logical = 0;
    for (; i < count; ++i) {
        const double* p = base + pos;
        const size_t sz = pendElemSize(p);
        if (sz == 0) break;  // corrupt — stop rather than overrun
        logical += pendElemLogical(p);
        pos += sz;
    }
    eng.notePendPos[side] = pos;
    eng.pendLiveElements[side] =
        i < eng.pendLiveElements[side] ? eng.pendLiveElements[side] - i : 0;
    const uint64_t l = uint64_t(logical);
    eng.pendLiveLogical[side] =
        l < eng.pendLiveLogical[side] ? eng.pendLiveLogical[side] - l : 0;
    compactPrefix(v, eng.notePendScratch[side], eng.notePendPos[side],
                  kCompactThreshold * 5);
}

// Stats for the shared BLOCK/REPEAT group section starting at `off`
// with `G` groups: logical note count, series-evaluated stack sum
// (spec §3.1.1 — no per-note expansion), and representative
// (first-record) data/uid fields of group 0.
void pendElemBodyStats(const double* e, size_t off, int64_t G,
                       double& logical, double& stackSum,
                       double& firstData, double& firstUid) {
    logical = 0;
    stackSum = 0;
    bool first = true;
    for (int64_t g = 0; g < G; ++g) {
        const double cnt = e[off + 2];
        const int64_t mode = int64_t(e[off + 3]);
        const double s0 = e[off + 4];
        const double step = e[off + 5];
        const int64_t exc = int64_t(e[off + 6]);
        const size_t segPos = off + 7 + 2 * size_t(exc);
        const int64_t segs = int64_t(e[segPos]);
        if (first) {
            first = false;
            firstData = e[off];
            firstUid = e[segPos + 2];  // seg0 uidAtStart (startIdx==0)
        }
        // Stack series sum: count*s0 + step*count*(count-1)/2, plus
        // absolute exception overrides (EXC mode only).
        double sum = cnt * s0 + step * cnt * (cnt - 1.0) / 2.0;
        if (mode == 3) {
            for (int64_t k = 0; k < exc; ++k) {
                const double idx = e[off + 7 + 2 * size_t(k)];
                const double val = e[off + 7 + 2 * size_t(k) + 1];
                sum += val - (s0 + idx * step);
            }
        }
        stackSum += sum;
        logical += cnt;
        off = segPos + 1 + 3 * size_t(segs);
    }
}

// Stats for one judged literal/BLOCK element: logical note count,
// series-evaluated stack sum (spec §3.1.1 — no per-note expansion),
// and representative (first-record) data/uid fields.
void pendElemJudgedStats(const double* e, double& logical,
                         double& stackSum, double& firstData,
                         double& firstUid) {
    if (e[0] >= 0.0) {  // literal
        logical = 1.0;
        const double s = e[3];
        stackSum = s > 0 ? s : 1.0;
        firstData = e[1];
        firstUid = e[4];
        return;
    }
    pendElemBodyStats(e, 3, int64_t(e[2]), logical, stackSum,
                      firstData, firstUid);
}

// Format-2 pend_expire (spec §4): walk elements from the cursor and
// drop the prefix whose first-note time < bound =
// max(songStart, hitWindowStart). Literal/BLOCK are atomic; RUN splits
// at the bound (defensive — the emitter never produces RUN yet).
// Judged band [songStart, hitWindowStart) accumulates logical counts
// and series-evaluated stack sums — O(elements), not O(notes).
int32_t pendExpireFmt2(AbiEngine& eng, int side, double songStartMs,
                       double hitWindowStartMs, GhPendExpire* out) {
    std::vector<double>& v = eng.notePend[side];
    const size_t pos = eng.notePendPos[side];
    const size_t live = v.size() - pos;
    if (live == 0) return 0;
    const double* base = v.data() + pos;
    const double bound = std::max(songStartMs, hitWindowStartMs);

    double judgedN = 0, judgedStack = 0, silentN = 0;
    double droppedLogical = 0;    // literal-equivalent notes removed
    uint64_t droppedElements = 0; // elements fully removed
    bool haveJudged = false;
    double jFirstT = 0, jLastT = 0, jFirstData = 0, jFirstUid = 0;
    size_t off = 0;               // doubles consumed from live region

    while (off < live) {
        const double* e = base + off;
        const size_t sz = pendElemSize(e);
        if (sz == 0) break;  // corrupt — leave the rest untouched
        if (e[0] == -2.0) {
            // RUN: monotone t_i = t0 + i*dt; expired prefix length
            // k = clamp(floor((bound - t0)/dt) + 1, 0, count).
            const double t0 = e[1], dt = e[2], cnt = e[3];
            const double s0 = e[6], sStep = e[7];
            const double u0 = e[8], uStep = e[9];
            int64_t k = 0;
            if (dt > 0)
                k = int64_t(std::floor((bound - t0) / dt)) + 1;
            else if (t0 < bound)
                k = int64_t(cnt);
            if (k < 0) k = 0;
            if (k > int64_t(cnt)) k = int64_t(cnt);
            if (k == 0) break;  // first note already >= bound
            // Judged sub-band within the head: notes i in [0,k) with
            // songStart <= t_i < hitWindowStart.
            int64_t iLo = 0, iHi = k;
            if (dt > 0) {
                iLo = int64_t(std::ceil((songStartMs - t0) / dt));
                iHi = int64_t(std::ceil((hitWindowStartMs - t0) / dt));
                if (iLo < 0) iLo = 0;
                if (iHi > k) iHi = k;
                if (iLo > iHi) iLo = iHi;
            } else {
                // dt <= 0: all head notes share t0 — judged iff t0 is
                // inside the band, else all silent.
                iLo = 0;
                iHi = (t0 >= songStartMs && t0 < hitWindowStartMs) ? k : 0;
            }
            const int64_t nj = iHi - iLo;
            if (nj > 0) {
                if (!haveJudged) {
                    haveJudged = true;
                    jFirstT = t0 + double(iLo) * dt;
                    jFirstData = e[4];
                    jFirstUid = u0 + double(iLo) * uStep;
                }
                jLastT = t0 + double(iHi - 1) * dt;
                judgedN += double(nj);
                // stack_i = s0 + i*sStep over [iLo, iHi)
                judgedStack += double(nj) * (s0 + double(iLo) * sStep) +
                    sStep * double(nj) * double(nj - 1) / 2.0;
            }
            silentN += double(k) - double(nj);
            droppedLogical += double(k);
            if (k == int64_t(cnt)) {
                ++droppedElements;
                off += sz;
                continue;
            }
            // Split: rewrite the tail in place — element count stays 1,
            // head notes are gone. Stop the walk (tail t0 >= bound).
            double* w = const_cast<double*>(e);
            w[1] = t0 + double(k) * dt;
            w[3] = cnt - double(k);
            w[6] = s0 + double(k) * sStep;
            w[8] = u0 + double(k) * uStep;
            break;
        }
        if (e[0] == -3.0) {
            // REPEAT: R identical BLOCK bodies; repeat r sits at
            // t0 + r*dt with every uid shifted by r*uStep. Expiry is
            // repeat-granular like RUN; a partial split re-anchors the
            // uid segments by k*uStep.
            const double t0 = e[1], dt = e[2], cnt = e[3], uStep = e[4];
            const int64_t G = int64_t(e[5]);
            double repLogical = 0, repStack = 0, fd = 0, fu = 0;
            pendElemBodyStats(e, 6, G, repLogical, repStack, fd, fu);
            int64_t k = 0;
            if (dt > 0)
                k = int64_t(std::floor((bound - t0) / dt)) + 1;
            else if (t0 < bound)
                k = int64_t(cnt);
            if (k < 0) k = 0;
            if (k > int64_t(cnt)) k = int64_t(cnt);
            if (k == 0) break;  // first repeat already >= bound
            // Judged sub-band: repeats i in [0,k) with
            // songStart <= t_i < hitWindowStart.
            int64_t iLo = 0, iHi = k;
            if (dt > 0) {
                iLo = int64_t(std::ceil((songStartMs - t0) / dt));
                iHi = int64_t(std::ceil((hitWindowStartMs - t0) / dt));
                if (iLo < 0) iLo = 0;
                if (iHi > k) iHi = k;
                if (iLo > iHi) iLo = iHi;
            } else {
                iLo = 0;
                iHi = (t0 >= songStartMs && t0 < hitWindowStartMs) ? k : 0;
            }
            const int64_t nj = iHi - iLo;
            if (nj > 0) {
                if (!haveJudged) {
                    haveJudged = true;
                    jFirstT = t0 + double(iLo) * dt;
                    jFirstData = fd;
                    jFirstUid = fu + double(iLo) * uStep;
                }
                jLastT = t0 + double(iHi - 1) * dt;
                judgedN += double(nj) * repLogical;
                judgedStack += double(nj) * repStack;
            }
            silentN += (double(k) - double(nj)) * repLogical;
            droppedLogical += double(k) * repLogical;
            if (k == int64_t(cnt)) {
                ++droppedElements;
                off += sz;
                continue;
            }
            // Split: advance t0/R and shift every segment's uidAtStart
            // by k*uStep so the surviving repeats decode correctly.
            double* w = const_cast<double*>(e);
            w[1] = t0 + double(k) * dt;
            w[3] = cnt - double(k);
            const double uidShift = double(k) * uStep;
            size_t goff = 6;
            for (int64_t g = 0; g < G; ++g) {
                const int64_t exc = int64_t(w[goff + 6]);
                const size_t segPos = goff + 7 + 2 * size_t(exc);
                const int64_t segs = int64_t(w[segPos]);
                for (int64_t s = 0; s < segs; ++s)
                    w[segPos + 1 + 3 * size_t(s) + 1] += uidShift;
                goff = segPos + 1 + 3 * size_t(segs);
            }
            break;
        }
        // Literal / BLOCK: atomic — first-note time decides.
        const double t0 = pendElemTime(e);
        if (t0 >= bound) break;
        double logical = 0, stackSum = 0, firstData = 0, firstUid = 0;
        pendElemJudgedStats(e, logical, stackSum, firstData, firstUid);
        if (t0 >= songStartMs && t0 < hitWindowStartMs) {
            if (!haveJudged) {
                haveJudged = true;
                jFirstT = t0;
                jFirstData = firstData;
                jFirstUid = firstUid;
            }
            jLastT = t0;
            judgedN += logical;
            judgedStack += stackSum;
        } else {
            silentN += logical;
        }
        droppedLogical += logical;
        ++droppedElements;
        off += sz;
    }

    if (off == 0 && droppedElements == 0) return 0;
    eng.notePendPos[side] += off;
    eng.pendLiveElements[side] -= droppedElements;
    const uint64_t dl = uint64_t(droppedLogical);
    eng.pendLiveLogical[side] =
        dl < eng.pendLiveLogical[side] ? eng.pendLiveLogical[side] - dl : 0;
    compactPrefix(v, eng.notePendScratch[side], eng.notePendPos[side],
                  kCompactThreshold * 5);
    if (out) {
        out->judgedCount = judgedN;
        out->stackSum = judgedStack;
        out->silentCount = silentN;
        if (haveJudged) {
            out->firstTimeMs = jFirstT;
            out->lastTimeMs = jLastT;
            out->firstData = jFirstData;
            out->firstUid = jFirstUid;
        }
        out->physicalRecords = droppedLogical;
        out->elementCount = double(droppedElements);
    }
    return int32_t(judgedN);
}

// Drains pending records into the per-side notePend queues, preserving
// per-side time order. Stops at the first playable note whose side pend
// is full — everything before it is consumed (dropped events included),
// everything from it on stays pending for the next call.
void drainPendingNotes(AbiEngine& eng) {
    const size_t avail = (eng.pendingNotes.size() - eng.pendingPos) / 7;
    const double* src = eng.pendingNotes.data() + eng.pendingPos;
    const size_t cap = notePendCap();
    const bool f2 = fmt2Active(eng);
    size_t i = 0;
    for (; i < avail; ++i) {
        const double* r = src + i * 7;
        const int lane = int32_t(r[1]);
        const int side = int32_t(r[2]);
        if (lane < 0 || lane > 3 || (side != 0 && side != 1)) continue;
        // Format 2 caps against LOGICAL notes; literals appended here
        // are valid elements, so the live counters track them too.
        if (f2 ? size_t(eng.pendLiveLogical[side]) >= cap
               : notePendCount(eng, side) >= cap) break;
        std::vector<double>& pend = eng.notePend[side];
        const size_t old = pend.size();
        pend.resize(old + 5);
        double* f = pend.data() + old;
        f[0] = r[0];
        f[1] = double((side == 1 ? 0 : 4) + lane);
        f[2] = r[3];
        f[3] = r[5] > 1.0 ? r[5] : 1.0;
        f[4] = r[6];
        if (f2) {
            ++eng.pendLiveLogical[side];
            ++eng.pendLiveElements[side];
        }
    }
    eng.pendingPos += i * 7;
    compactPrefix(eng.pendingNotes, eng.pendingNotesScratch, eng.pendingPos,
                  kCompactThreshold * 7);
}

}  // namespace

}  // namespace gh::raid

extern "C" {

void* gh_engine_open(const char* path, char* err, size_t errLen) {
    if (!path) { gh::raid::setErr(err, errLen, "null path"); return nullptr; }
    using namespace gh::raid;
    auto eng = std::make_unique<AbiEngine>();
    std::string e;
    if (isRaidFile(path)) {
        eng->stream = std::make_unique<ChartStream>();
        if (!eng->stream->open(path, eng->meta, e)) {
            gh::raid::setErr(err, errLen, e);
            return nullptr;
        }
    } else {
        // JSON-family chart (legacy/Psych/V-Slice/FL Studio project):
        // materialized engine — notes live in jsonChart, emitted in
        // time order. V-Slice charts pick up a sibling *-metadata.json.
        std::string metaText;
        const std::string metaPath = findMetadataJson(path);
        if (!metaPath.empty()) gh::readTextFile(metaPath, metaText);
        if (!gh::loadChartFile(path, "", eng->jsonChart, e, metaText, 0, true)) {
            gh::raid::setErr(err, errLen, e);
            return nullptr;
        }
    }
    eng->pendingNotes.reserve(8192 * 7);
    // Optional tuning knobs (all off by default):
    //   RAID_EVENT_CAP=<events>  total backlog cap (default 2M)
    //   RAID_CACHE_MB=<MiB>      chunk-LRU memory budget (default 512)
    //   RAID_DECODES=<n>         concurrent chunk decodes (default 4)
    if (const char* s = std::getenv("RAID_EVENT_CAP")) {
        const unsigned long long v = std::strtoull(s, nullptr, 10);
        if (v) eng->maxBuffered = size_t(v);
    }
    if (eng->stream) {
        // The encoder stamps stack-weighted per-side totals into the meta
        // section; when present, note_total() answers from meta instead of
        // expanding every chunk (O(chart) -> O(1), and no LRU pollution).
        const std::string mj = eng->stream->reader().metaJson();
        eng->metaHasTotals =
            mj.find("\"playerNotes\"") != std::string::npos &&
            mj.find("\"opponentNotes\"") != std::string::npos;
        if (const char* s = std::getenv("RAID_CACHE_MB")) {
            const unsigned long long v = std::strtoull(s, nullptr, 10);
            if (v) eng->stream->reader().setMemoryBudgetBytes(v << 20);
        }
        if (const char* s = std::getenv("RAID_DECODES")) {
            const int v = std::atoi(s);
            if (v > 0) eng->stream->reader().setMaxConcurrentDecodes(v);
        }
        //   RAID_PREFETCH=0        disable async chunk prefetch (A/B)
        if (const char* s = std::getenv("RAID_PREFETCH")) {
            eng->prefetchEnabled = std::atoi(s) != 0;
        }
        // Pend format (RUN_DESCRIPTOR_ABI.md v2): raid engines emit
        // format-2 elements by default; RAID_JUDGE_STRICT (presence,
        // matching the Haxe flag) pins format 1 — the bit-identical
        // literal reference path. Consumers may re-negotiate via
        // gh_engine_set_pend_format before feeding.
        eng->pendFormat = std::getenv("RAID_JUDGE_STRICT") ? 1 : 2;
    }
    return eng.release();
}

void gh_engine_close(void* engine) {
    delete static_cast<gh::raid::AbiEngine*>(engine);
}

int32_t gh_engine_info(void* engine, GhEngineInfo* out) {
    if (!engine || !out) return -1;
    auto& eng = *static_cast<gh::raid::AbiEngine*>(engine);
    std::memset(out, 0, sizeof(*out));
    if (eng.stream) {
        out->engine = 1;  // raid
        std::snprintf(out->format, sizeof(out->format), "raid");
        out->logicalEvents = eng.stream->logicalEvents();
        out->rawBytes = eng.stream->reader().info().rawBytes;
    } else {
        out->engine = 0;  // json
        std::snprintf(out->format, sizeof(out->format), "json");
        out->logicalEvents = eng.jsonChart.notes.size();
        out->rawBytes = 0;
    }
    out->seekable = 1;
    out->bpm = eng.stream ? eng.meta.bpmAt(0.0) : eng.jsonChart.bpmAt(0.0);
    return 0;
}

double gh_engine_note_total(void* engine, int32_t side) {
    if (!engine) return 0;
    auto& eng = *static_cast<gh::raid::AbiEngine*>(engine);
    // side: 0 opponent, 1 player, 2 gf, -1 all. Cache slot = side + 1.
    int idx = (int)side + 1;
    if (idx < 0 || idx > 3) return 0;
    // .raid meta fast path: the encoder's stack-weighted totals are exact
    // (every expanded event carries its stack; gf notes do not exist in
    // the format — side is masked to 0/1 on decode). Falls back to the
    // full decode below for files whose meta lacks the fields.
    if (eng.stream && eng.metaHasTotals) {
        if (side == 1) return double(eng.meta.playerNotes);
        if (side == 0) return double(eng.meta.opponentNotes);
        if (side == -1)
            return double(eng.meta.playerNotes + eng.meta.opponentNotes);
        return 0;  // side 2 (gf): no such events in .raid
    }
    // First call decodes every chunk once and fills all side caches.
    if (eng.noteTotals[0] < 0) {
        uint64_t perSide[3] = {0, 0, 0};
        uint64_t all = 0;
        if (eng.stream) {
            // Expanded stack-weighted total: decode every chunk once and
            // sum event.stack. logicalEvents counts events, not the notes
            // they stand for — stacked notes are what score/combo see.
            auto& rd = eng.stream->reader();
            const auto& info = rd.info();
            std::vector<gh::raid::Event> buf;
            std::string err;
            for (size_t i = 0; i < info.chunkCount; ++i) {
                buf.clear();
                if (!rd.chunkEvents(i, buf, err)) {
                    eng.noteTotals[0] = eng.noteTotals[1] =
                        eng.noteTotals[2] = eng.noteTotals[3] = 0;
                    return 0;
                }
                for (const gh::raid::Event& e : buf) {
                    uint64_t s = e.stack ? e.stack : 1;
                    all += s;
                    int32_t es = (int32_t)e.side;
                    if (es >= 0 && es <= 2) perSide[es] += s;
                }
            }
        } else {
            for (const gh::Note& n : eng.jsonChart.notes) {
                uint64_t s = n.stack ? n.stack : 1;
                all += s;
                int32_t ns = (int32_t)n.side;
                if (ns >= 0 && ns <= 2) perSide[ns] += s;
            }
        }
        eng.noteTotals[0] = double(all);
        eng.noteTotals[1] = double(perSide[0]);
        eng.noteTotals[2] = double(perSide[1]);
        eng.noteTotals[3] = double(perSide[2]);
    }
    return eng.noteTotals[idx];
}

static size_t enginePollImpl(gh::raid::AbiEngine& eng, GhGameplayEvent* buf,
                             size_t capacity, double nowMs,
                             double horizonMs) {
    size_t written = gh::raid::drainPending(eng, buf, capacity);
    if (written == capacity) return written;

    if (!eng.stream) {
        // JSON engine: materialized notes, emitted in time order up to
        // the same lookahead horizon the RAID feed uses.
        const double horizon =
            std::max(0.0, nowMs + (horizonMs > 0 ? horizonMs
                                                 : gh::raid::kLookaheadMs));
        const auto& notes = eng.jsonChart.notes;
        while (written < capacity && eng.jsonCursor < notes.size() &&
               notes[eng.jsonCursor].time <= horizon) {
            buf[written++] = gh::raid::convertNote(
                notes[eng.jsonCursor], eng.jsonCursor);
            eng.fedStack += notes[eng.jsonCursor].stack
                ? notes[eng.jsonCursor].stack : 1;
            ++eng.jsonCursor;
        }
        return written;
    }

    std::string err;
    eng.lastErr.clear();
    if (!gh::raid::pumpAndConvert(eng, nowMs, horizonMs, err)) {
        eng.lastErr = err;
        return written;
    }
    written += gh::raid::drainPending(eng, buf + written, capacity - written);
    return written;
}

size_t gh_engine_poll(void* engine, GhGameplayEvent* buf, size_t capacity,
                      double nowMs) {
    if (!engine || !buf || capacity == 0) return 0;
    return enginePollImpl(*static_cast<gh::raid::AbiEngine*>(engine), buf,
                          capacity, nowMs, 0.0);
}

size_t gh_engine_poll_h(void* engine, GhGameplayEvent* buf, size_t capacity,
                        double nowMs, double horizonMs) {
    if (!engine || !buf || capacity == 0) return 0;
    return enginePollImpl(*static_cast<gh::raid::AbiEngine*>(engine), buf,
                          capacity, nowMs, horizonMs);
}

int32_t gh_engine_poll_notes(void* engine, double nowMs, double horizonMs) {
    if (!engine) return 0;
    auto& eng = *static_cast<gh::raid::AbiEngine*>(engine);
    const size_t before =
        eng.notePend[0].size() + eng.notePend[1].size();
    const uint64_t elBefore =
        eng.pendLiveElements[0] + eng.pendLiveElements[1];
    gh::raid::drainPendingNotes(eng);

    if (!eng.stream) {
        // JSON engine: materialized notes in time order, packed directly.
        const double horizon =
            std::max(0.0, nowMs + (horizonMs > 0 ? horizonMs
                                                 : gh::raid::kLookaheadMs));
        const auto& notes = eng.jsonChart.notes;
        const size_t pcap = gh::raid::notePendCap();
        while (eng.jsonCursor < notes.size() &&
               notes[eng.jsonCursor].time <= horizon) {
            const gh::Note& n = notes[eng.jsonCursor];
            if (n.lane <= 3 && (n.side == 0 || n.side == 1) &&
                gh::raid::notePendCount(eng, n.side) < pcap) {
                std::vector<double>& pend = eng.notePend[n.side];
                const size_t old = pend.size();
                pend.resize(old + 5);
                double* f = pend.data() + old;
                f[0] = n.time;
                f[1] = double((n.side == 1 ? 0 : 4) + n.lane);
                f[2] = n.length;
                f[3] = double(n.stack > 0 ? n.stack : 1);
                f[4] = double(eng.jsonCursor);
            } else if (n.lane <= 3 && (n.side == 0 || n.side == 1)) {
                break;  // pend full — leave cursor for next call
            }
            eng.fedStack += n.stack ? n.stack : 1;
            ++eng.jsonCursor;
        }
        return int32_t((eng.notePend[0].size() + eng.notePend[1].size() -
                        before) / 5);
    }

    std::string err;
    eng.lastErr.clear();
    // notesOnly: pump emits final 5-double pend records straight into
    // notePend — pendingNotes stays empty so the drainPendingNotes calls
    // above/below are no-ops on this path.
    if (!gh::raid::pumpAndConvert(eng, nowMs, horizonMs, err, true)) {
        eng.lastErr = err;
    } else {
        gh::raid::drainPendingNotes(eng);
    }
    if (eng.pendFormat == 2) {
        // Element count appended this call (BLOCK covers many notes).
        return int32_t((eng.pendLiveElements[0] + eng.pendLiveElements[1]) -
                       elBefore);
    }
    return int32_t((eng.notePend[0].size() + eng.notePend[1].size() -
                    before) / 5);
}

const double* gh_engine_pend_data(void* engine, int32_t side) {
    if (!engine || side < 0 || side > 1) return nullptr;
    auto& eng = *static_cast<gh::raid::AbiEngine*>(engine);
    // notePendPos is an element cursor (5 doubles per record on format
    // 1, variable-length elements on format 2) — no *5 here. Every
    // element is >= 5 doubles, so (size-pos)/5 == 0 iff the queue is
    // empty on either format.
    if (gh::raid::notePendCount(eng, side) == 0) return nullptr;
    return eng.notePend[side].data() + eng.notePendPos[side];
}

int32_t gh_engine_pend_count(void* engine, int32_t side) {
    if (!engine || side < 0 || side > 1) return 0;
    auto& eng = *static_cast<gh::raid::AbiEngine*>(engine);
    // ELEMENT count, not logical notes: on format 2 a BLOCK element can
    // carry thousands of notes. Format 1: every record is one element.
    if (eng.pendFormat == 2)
        return int32_t(eng.pendLiveElements[side]);
    return int32_t(gh::raid::notePendCount(eng, side));
}

void gh_engine_pend_consume(void* engine, int32_t side, int32_t count) {
    if (!engine || side < 0 || side > 1 || count <= 0) return;
    auto& eng = *static_cast<gh::raid::AbiEngine*>(engine);
    if (eng.pendFormat == 2) {
        gh::raid::consumeElements(eng, side, size_t(count));
        return;
    }
    const size_t avail = gh::raid::notePendCount(eng, side);
    const size_t n = std::min<size_t>(avail, size_t(count));
    eng.notePendPos[side] += n * 5;
    gh::raid::compactPrefix(eng.notePend[side], eng.notePendScratch[side],
                            eng.notePendPos[side],
                            gh::raid::kCompactThreshold * 5);
}

int32_t gh_engine_pend_format(void* engine) {
    if (!engine) return 1;
    return static_cast<gh::raid::AbiEngine*>(engine)->pendFormat;
}

int32_t gh_engine_set_pend_format(void* engine, int32_t fmt) {
    if (!engine || (fmt != 1 && fmt != 2)) return -1;
    auto& eng = *static_cast<gh::raid::AbiEngine*>(engine);
    if (!eng.stream || eng.pendFormat == fmt) return eng.stream ? 0 : -1;
    if (fmt == 2) {
        // Upgrade: the queue holds only literals so far (format 1 never
        // emits elements) — valid format-2 elements. Initialize the
        // live counters by walking it once.
        for (int s = 0; s < 2; ++s) {
            const double* base = eng.notePend[s].data();
            size_t pos = eng.notePendPos[s];
            const size_t end = eng.notePend[s].size();
            uint64_t elems = 0, logical = 0;
            while (pos < end) {
                const size_t sz = gh::raid::pendElemSize(base + pos);
                if (sz == 0) break;
                logical += uint64_t(gh::raid::pendElemLogical(base + pos));
                ++elems;
                pos += sz;
            }
            eng.pendLiveElements[s] = elems;
            eng.pendLiveLogical[s] = logical;
            eng.fmt2SeenAccepted[s] = 0;
            eng.fmt2SeenElements[s] = 0;
        }
        eng.pendFormat = 2;
        eng.fmt2.reset();
    } else {
        // Downgrade: flush any buffered span as literals first (there is
        // normally none between pump calls), then pin format 1. Elements
        // already emitted stay in the queue — callers must negotiate at
        // open, before feeding (spec §8).
        eng.fmt2.flushAllLiteral(eng.notePend[0], eng.notePend[1]);
        gh::raid::foldFmt2(eng);
        eng.fmt2.reset();
        for (int s = 0; s < 2; ++s) {
            eng.pendLiveLogical[s] = 0;
            eng.pendLiveElements[s] = 0;
            eng.fmt2SeenAccepted[s] = 0;
            eng.fmt2SeenElements[s] = 0;
        }
        eng.pendFormat = 1;
    }
    return 0;
}

const double* gh_engine_pend_ptr2(void* engine, int32_t side) {
    return gh_engine_pend_data(engine, side);
}

int32_t gh_engine_pend_elems(void* engine, int32_t side) {
    return gh_engine_pend_count(engine, side);
}

double gh_engine_pend_elem_time(const double* p) {
    if (!p) return 0;
    return gh::raid::pendElemTime(p);
}

double gh_engine_pend_elem_size(const double* p) {
    if (!p) return 0;
    return double(gh::raid::pendElemSize(p));
}

void gh_engine_pend_consume_elems(void* engine, int32_t side,
                                  int32_t elemCount) {
    // On format 2 this is identical to gh_engine_pend_consume (which
    // already counts elements); on format 1 elements == records.
    gh_engine_pend_consume(engine, side, elemCount);
}

double gh_engine_pend_logical_count(void* engine, int32_t side) {
    if (!engine || side < 0 || side > 1) return 0;
    auto& eng = *static_cast<gh::raid::AbiEngine*>(engine);
    if (eng.pendFormat == 2)
        return double(eng.pendLiveLogical[side]);
    return double(gh::raid::notePendCount(eng, side));
}

int32_t gh_engine_pend_expire(void* engine, int32_t side,
                              double songStartMs, double hitWindowStartMs,
                              GhPendExpire* out) {
    if (!engine || side < 0 || side > 1) return 0;
    if (out) *out = GhPendExpire{};
    auto& eng = *static_cast<gh::raid::AbiEngine*>(engine);
    if (eng.pendFormat == 2)
        return gh::raid::pendExpireFmt2(eng, side, songStartMs,
                                        hitWindowStartMs, out);
    std::vector<double>& v = eng.notePend[side];
    const size_t pos = eng.notePendPos[side];
    const size_t n = (v.size() - pos) / 5;
    if (n == 0) return 0;
    const double* rec = v.data() + pos;
    // Pend records are emitted in event order, so timeMs is non-decreasing
    // per side and the expired set is always a prefix. The drain skips
    // `t < songStart || t < hitWindowStart` — a union of two lower bounds,
    // i.e. everything below max(songStart, hitWindowStart). The judged
    // band is [songStart, hitWindowStart): nonempty only while
    // hitWindowStart > songStart.
    auto bound = [&](double t) {
        size_t lo = 0, hi = n;
        while (lo < hi) {
            const size_t mid = (lo + hi) >> 1;
            if (rec[mid * 5] < t) lo = mid + 1; else hi = mid;
        }
        return lo;
    };
    const size_t iSong = bound(songStartMs);
    const size_t iHit = bound(hitWindowStartMs);
    const size_t drop = std::max(iSong, iHit);
    if (drop == 0) return 0;
    const size_t judged = (iHit > iSong) ? iHit - iSong : 0;
    if (out) {
        out->silentCount = double(iSong);
        if (judged > 0) {
            out->judgedCount = double(judged);
            out->firstTimeMs = rec[iSong * 5];
            out->lastTimeMs = rec[(iHit - 1) * 5];
            out->firstData = rec[iSong * 5 + 1];
            out->firstUid = rec[iSong * 5 + 4];
            // stackSum stays double: per-call max is ~cap*65535 < 2^53,
            // exact for integer stacks, and Haxe consumes it as Float.
            double sum = 0;
            for (size_t i = iSong; i < iHit; ++i) {
                const double s = rec[i * 5 + 3];
                sum += s > 0 ? s : 1.0;
            }
            out->stackSum = sum;
        }
    }
    eng.notePendPos[side] += drop * 5;
    gh::raid::compactPrefix(v, eng.notePendScratch[side], eng.notePendPos[side],
                            gh::raid::kCompactThreshold * 5);
    return int32_t(judged);
}

void gh_engine_pend_clear(void* engine) {
    if (!engine) return;
    auto& eng = *static_cast<gh::raid::AbiEngine*>(engine);
    for (int s = 0; s < 2; ++s) {
        eng.notePend[s].clear();
        eng.notePendScratch[s].clear();
        eng.notePendPos[s] = 0;
        eng.pendLiveLogical[s] = 0;
        eng.pendLiveElements[s] = 0;
        eng.fmt2SeenAccepted[s] = 0;
        eng.fmt2SeenElements[s] = 0;
    }
    eng.fmt2.reset();
}

int32_t gh_engine_seek(void* engine, double tMs) {
    if (!engine) return -1;
    auto& eng = *static_cast<gh::raid::AbiEngine*>(engine);
    if (!eng.stream) {
        const auto& notes = eng.jsonChart.notes;
        size_t lo = 0, hi = notes.size();
        while (lo < hi) {
            const size_t mid = (lo + hi) / 2;
            if (notes[mid].time < tMs) lo = mid + 1; else hi = mid;
        }
        eng.jsonCursor = lo;
        return 0;
    }
    eng.fedUs = static_cast<int64_t>(tMs * 1000.0);
    eng.fedIndex = 0;
    eng.prefetchUs = 0;
    eng.pendingNotes.clear();
    eng.pendingNotesScratch.clear();
    eng.pendingPos = 0;
    for (int s = 0; s < 2; ++s) {
        eng.notePend[s].clear();
        eng.notePendScratch[s].clear();
        eng.notePendPos[s] = 0;
        eng.pendLiveLogical[s] = 0;
        eng.pendLiveElements[s] = 0;
        eng.fmt2SeenAccepted[s] = 0;
        eng.fmt2SeenElements[s] = 0;
    }
    eng.fmt2.reset();
    eng.stream->resetPrefetch();
    return 0;
}

void gh_engine_prefetch(void* engine, double tMs, double horizonMs) {
    if (!engine) return;
    auto& eng = *static_cast<gh::raid::AbiEngine*>(engine);
    if (!eng.stream) return;  // JSON engine has no decode cache
    // Anchor at fedUs when it is ahead of the playhead: chunks between
    // nowMs and fedUs are already consumed into evsBuf/pending, so
    // re-warming them is wasted decode work. The refill scan inside
    // prefetch() covers [fedUs, fedUs+6s) — the window the pump actually
    // reads next.
    const int64_t playheadUs = static_cast<int64_t>(tMs * 1000.0);
    const int64_t startUs = eng.fedUs > 0 ? std::max(playheadUs, eng.fedUs)
                                          : playheadUs;
    eng.stream->prefetch(startUs,
                         static_cast<int64_t>((tMs + horizonMs) * 1000.0),
                         int64_t(eng.lastPrefLeadMs * 1000.0));
}

int32_t gh_engine_cache_stats(void* engine, char* buf, size_t len) {
    if (!engine || !buf || len == 0) return -1;
    auto& eng = *static_cast<gh::raid::AbiEngine*>(engine);
    if (!eng.stream) {
        std::snprintf(buf, len, "json");
        return 0;
    }
    auto& rd = eng.stream->reader();
    uint64_t hits = 0, misses = 0, decodes = 0, bytes = 0;
    rd.cacheStats(hits, misses, decodes, bytes);
    uint64_t rdNs = 0, emNs = 0, stNs = 0;
    rd.decodePhaseStats(rdNs, emNs, stNs);
    const gh::raid::EvalStats es = rd.evalStats();
    const int n = std::snprintf(buf, len,
        "hits=%llu misses=%llu decodes=%llu bytes=%llu cached=%llu cap=%llu"
        " fed=%lld pend=%zu buf=%zu pos=%zu pump=%.2fms conv=%.2fms"
        " rd=%.1fms em=%.1fms st=%.1fms"
        " leaf=%llu fbA=%llu fbU=%llu fbD=%llu lskip=%llu"
        " fedstk=%llu bufcap=%zu pcap=%zu cpat=%llu dec=%d pf=%zu lead=%.0fms"
        " lc=%llu/%llu/%llu sig=%llu/%llu",
        (unsigned long long)hits, (unsigned long long)misses,
        (unsigned long long)decodes, (unsigned long long)bytes,
        (unsigned long long)rd.cachedEvents(),
        (unsigned long long)rd.cachedEventCapacity(),
        (long long)eng.fedUs,
        (eng.pendingNotes.size() - eng.pendingPos) / 7,
        (eng.notePend[0].size() - eng.notePendPos[0] +
         eng.notePend[1].size() - eng.notePendPos[1]) / 5,
        eng.pendingPos / 7, eng.lastPumpMs, eng.lastConvertMs,
        rdNs / 1e6, emNs / 1e6, stNs / 1e6,
        (unsigned long long)es.leafInstances.load(),
        (unsigned long long)es.leafFbAbs.load(),
        (unsigned long long)es.leafFbUnsorted.load(),
        (unsigned long long)es.leafFbDecode.load(),
        (unsigned long long)es.uniformSkip.load(),
        (unsigned long long)eng.fedStack,
        eng.maxBuffered, eng.pendingNotes.capacity() / 7,
        (unsigned long long)rd.compiledCacheBytes(),
        rd.decodeSlotsInUse(), eng.stream->prefetchDepth(),
        eng.lastPrefLeadMs,
        (unsigned long long)es.leafCacheHits.load(),
        (unsigned long long)es.leafCacheMisses.load(),
        (unsigned long long)es.leafCacheFb.load(),
        (unsigned long long)eng.fmt2.spanSigHits,
        (unsigned long long)eng.fmt2.spanSigSlow);
    return n < 0 || size_t(n) >= len ? -1 : 0;
}

int32_t gh_engine_last_error(void* engine, char* buf, size_t len) {
    if (!engine || !buf || len == 0) return -1;
    auto& eng = *static_cast<gh::raid::AbiEngine*>(engine);
    if (eng.lastErr.empty()) { buf[0] = 0; return 0; }
    const int n = std::snprintf(buf, len, "%s", eng.lastErr.c_str());
    return n < 0 || size_t(n) >= len ? -1 : 0;
}

size_t gh_engine_oplog(void* engine, double startMs, double endMs,
                       GhOpSegment* buf, size_t capacity) {
    if (!engine || !buf || capacity == 0 || endMs <= startMs) return 0;
    auto& eng = *static_cast<gh::raid::AbiEngine*>(engine);
    if (!eng.stream) return 0;  // JSON engine has no op stream
    std::vector<gh::raid::Reader::OpSegment> segs;
    std::string err;
    if (!eng.stream->reader().opLog(int64_t(startMs * 1000.0),
                                    int64_t(endMs * 1000.0), segs, err))
        return 0;
    const size_t n = std::min(segs.size(), capacity);
    for (size_t i = 0; i < n; ++i) {
        const auto& s = segs[i];
        buf[i].startMs = double(s.startUs) / 1000.0;
        buf[i].endMs = double(s.endUs) / 1000.0;
        buf[i].chunk = s.chunk;
        buf[i].kind = s.kind;
        buf[i].count = s.count;
        buf[i].aux = s.aux;
        buf[i].pitchDelta = s.pitchDelta;
        buf[i].laneDelta = s.laneDelta;
    }
    return n;
}

}  // extern "C"
