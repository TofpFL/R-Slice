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
        if (notesOnly)
            return notePendCount(eng, 0) + notePendCount(eng, 1);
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
                const size_t live0 = notePendCount(eng, 0);
                const size_t live1 = notePendCount(eng, 1);
                const size_t pcap = notePendCap();
                const size_t room0 =
                    pcap > live0 ? pcap - live0 : 0;
                const size_t room1 =
                    pcap > live1 ? pcap - live1 : 0;
                if (room0 == 0 && room1 == 0) break;
                const size_t b0 = eng.notePend[0].size();
                const size_t b1 = eng.notePend[1].size();
                eng.notePend[0].reserve(b0 + std::min<size_t>(room0, size_t(1) << 16) * 5);
                eng.notePend[1].reserve(b1 + std::min<size_t>(room1, size_t(1) << 16) * 5);
                uint64_t lastIdx = eng.fedIndex;
                int64_t lastTimeUs = eng.fedUs;
                bool completed = true;
                uint64_t stackSum = 0;
                if (!eng.stream->pumpPackedNotes(
                        eng.fedUs, sliceEnd, eng.notePend[0],
                        eng.notePend[1], room0, room1,
                        eng.fedIndex, lastIdx, lastTimeUs, completed,
                        stackSum, err)) {
                    eng.lastPumpMs = std::chrono::duration<double, std::milli>(
                        std::chrono::steady_clock::now() - p0).count();
                    return false;
                }
                const size_t emitted =
                    (eng.notePend[0].size() - b0 +
                     eng.notePend[1].size() - b1) / 5;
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

// Drains pending records into the per-side notePend queues, preserving
// per-side time order. Stops at the first playable note whose side pend
// is full — everything before it is consumed (dropped events included),
// everything from it on stays pending for the next call.
void drainPendingNotes(AbiEngine& eng) {
    const size_t avail = (eng.pendingNotes.size() - eng.pendingPos) / 7;
    const double* src = eng.pendingNotes.data() + eng.pendingPos;
    const size_t cap = notePendCap();
    size_t i = 0;
    for (; i < avail; ++i) {
        const double* r = src + i * 7;
        const int lane = int32_t(r[1]);
        const int side = int32_t(r[2]);
        if (lane < 0 || lane > 3 || (side != 0 && side != 1)) continue;
        if (notePendCount(eng, side) >= cap) break;
        std::vector<double>& pend = eng.notePend[side];
        const size_t old = pend.size();
        pend.resize(old + 5);
        double* f = pend.data() + old;
        f[0] = r[0];
        f[1] = double((side == 1 ? 0 : 4) + lane);
        f[2] = r[3];
        f[3] = r[5] > 1.0 ? r[5] : 1.0;
        f[4] = r[6];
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
    //   RAID_CACHE_MB=<MiB>      chunk-LRU memory budget (default 128)
    //   RAID_DECODES=<n>         concurrent chunk decodes (default 2)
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
    return int32_t((eng.notePend[0].size() + eng.notePend[1].size() -
                    before) / 5);
}

const double* gh_engine_pend_data(void* engine, int32_t side) {
    if (!engine || side < 0 || side > 1) return nullptr;
    auto& eng = *static_cast<gh::raid::AbiEngine*>(engine);
    // notePendPos is an element cursor (5 doubles per record) — no *5 here.
    if (gh::raid::notePendCount(eng, side) == 0) return nullptr;
    return eng.notePend[side].data() + eng.notePendPos[side];
}

int32_t gh_engine_pend_count(void* engine, int32_t side) {
    if (!engine || side < 0 || side > 1) return 0;
    auto& eng = *static_cast<gh::raid::AbiEngine*>(engine);
    return int32_t(gh::raid::notePendCount(eng, side));
}

void gh_engine_pend_consume(void* engine, int32_t side, int32_t count) {
    if (!engine || side < 0 || side > 1 || count <= 0) return;
    auto& eng = *static_cast<gh::raid::AbiEngine*>(engine);
    const size_t avail = gh::raid::notePendCount(eng, side);
    const size_t n = std::min<size_t>(avail, size_t(count));
    eng.notePendPos[side] += n * 5;
    gh::raid::compactPrefix(eng.notePend[side], eng.notePendScratch[side],
                            eng.notePendPos[side],
                            gh::raid::kCompactThreshold * 5);
}

int32_t gh_engine_pend_expire(void* engine, int32_t side,
                              double songStartMs, double hitWindowStartMs,
                              GhPendExpire* out) {
    if (!engine || side < 0 || side > 1) return 0;
    if (out) *out = GhPendExpire{};
    auto& eng = *static_cast<gh::raid::AbiEngine*>(engine);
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
    }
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
    }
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
        " fedstk=%llu bufcap=%zu pcap=%zu cpat=%llu dec=%d pf=%zu lead=%.0fms",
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
        eng.lastPrefLeadMs);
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
