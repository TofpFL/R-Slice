// RAID Engine: the .raid binary chart format and its streaming decoder.
//
// Format layout (all integers little-endian, version 1):
//
//   [0..127]   fixed header: magic "RAID", version, flags, keyCount,
//              logicalEventCount (u64: the expanded event count, which may
//              exceed what fits in memory), chunkCount, patternCount,
//              offsets/sizes of the chunk index, meta and pattern sections,
//              and a CRC32 of the header.
//   [index]    chunkCount fixed-size entries (see kIndexEntrySize). Each
//              entry locates one independently compressed chunk and records
//              the expanded event range it covers, so playback can binary
//              search by time without decoding anything.
//   [meta]     deflate-compressed JSON chart metadata (title, tempo,
//              sections, note types, encoder stats). No events. The
//              decompressed payload ends with a CRC32 of the JSON bytes.
//   [patterns] deflate-compressed pattern table: reusable event sequences
//              with pitch/lane transforms (see raid.cpp for the op encoding).
//              The decompressed payload ends with a CRC32.
//   [chunks]   independently compressed event payloads. Each chunk is a
//              sequence of ops: literal columnar event runs (delta + varint
//              encoded, properties split into separate streams) and pattern
//              instantiations (pattern id, repeat count, time/pitch/lane
//              origins). Chunks decode independently and expand in place,
//              so a trillions-of-events chart never has to be materialized.
//              Each chunk index entry carries the CRC32 of the decompressed
//              payload.
//
// Forward compatibility: readers must accept version == kVersion and ignore
// unknown flag bits; writers set only defined flag bits.
#pragma once

#include <atomic>
#include <bit>
#include <cstdint>
#include <cstdio>
#include <future>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

#include "chart.hpp"

namespace gh { struct FlpProject; }

namespace gh::raid {

// v2: chunk ops extended with op-3 (pattern groups) and op-4 (bursts).
// v3: chunk op-5 (affine runs) — literal events whose wire fields are each
//     a constant or arithmetic progression, stored as base+step per field.
// v4: op-5 field mode 2 (literal column) — non-time fields may instead be
//     stored as n varints, so runs only need their time field to be an
//     arithmetic progression (real note streams: AP time + literal lanes).
// v1 files only contain ops 0-2, which decode identically, so the reader
// accepts all versions; writers stamp the lowest version that expresses
// the file so older builds reject new files up front instead of failing
// mid-decode with "unknown op kind".
constexpr uint32_t kVersion = 4;
constexpr uint32_t kMinVersion = 1;
// Tooling release version (raid_engine CLI, raidtool GUI, tests, libs) —
// versioned independently of the game build in project.hxp.
constexpr const char* kToolsVersion = "0.9.0";
constexpr char kMagic[4] = {'R', 'A', 'I', 'D'};
constexpr size_t kHeaderSize = 128;
constexpr size_t kIndexEntrySize = 56;
// Safety bound on how many events one chunk may expand to. The encoder never
// exceeds EncodeOptions::chunkEvents; this only stops corrupt/hostile files
// from allocating unbounded memory. Encoders must keep chunkEvents and
// maxPattern at or below this or the file cannot be decoded.
constexpr uint64_t kMaxChunkExpand = 1ull << 22;

// One decoded note event. Times are microseconds (Chart stores ms doubles;
// the bridge converts with llround(ms * 1000), lossless for ms-precision
// charts). pitch is a MIDI note number or -1 when the source has none.
struct Event {
    int64_t timeUs = 0;
    uint32_t lengthUs = 0;
    int32_t pitch = -1;
    uint8_t lane = 0;
    uint8_t side = 0;    // 0 opponent, 1 player (Chart::Note::side)
    uint8_t kind = 0;    // 0 normal, 1 mine (NoteKind)
    uint8_t flags = 0;   // NoteFlag bits
    uint16_t type = 0;   // index into Chart::noteTypes
    uint16_t stack = 1;  // merged notes this event counts for
};

// Decode-work counters for lazy-evaluation benchmarking. Atomics because
// chunk decodes can run on prefetch worker threads.
struct EvalStats {
    std::atomic<uint64_t> leafInstances{0};   // emitLeafCached calls
    std::atomic<uint64_t> leafFallbacks{0};   // declined to reference loop
    std::atomic<uint64_t> repeatsIterated{0}; // per-repeat bodies executed
    std::atomic<uint64_t> repeatsSkipped{0};  // repeats bypassed arithmetically
    std::atomic<uint64_t> opsDecoded{0};      // op headers walked
    std::atomic<uint64_t> leafFbAbs{0};       // fallback: absolute literals
    std::atomic<uint64_t> leafFbUnsorted{0};  // fallback: unsorted pattern
    std::atomic<uint64_t> leafFbDecode{0};    // fallback: sub-decode error
    std::atomic<uint64_t> uniformSkip{0};     // instance skipped: not uniform
    std::atomic<uint64_t> leafCacheHits{0};   // decoded-leaf cache hits
    std::atomic<uint64_t> leafCacheMisses{0}; // decoded-leaf cache builds
    std::atomic<uint64_t> leafCacheFb{0};     // cache entries marked fallback
    EvalStats() = default;
    EvalStats(const EvalStats& o)
        : leafInstances(o.leafInstances.load()),
          leafFallbacks(o.leafFallbacks.load()),
          repeatsIterated(o.repeatsIterated.load()),
          repeatsSkipped(o.repeatsSkipped.load()),
          opsDecoded(o.opsDecoded.load()),
          leafFbAbs(o.leafFbAbs.load()),
          leafFbUnsorted(o.leafFbUnsorted.load()),
          leafFbDecode(o.leafFbDecode.load()),
          uniformSkip(o.uniformSkip.load()),
          leafCacheHits(o.leafCacheHits.load()),
          leafCacheMisses(o.leafCacheMisses.load()),
          leafCacheFb(o.leafCacheFb.load()) {}
    EvalStats& operator=(const EvalStats& o) {
        if (this != &o) {
            leafInstances = o.leafInstances.load();
            leafFallbacks = o.leafFallbacks.load();
            repeatsIterated = o.repeatsIterated.load();
            repeatsSkipped = o.repeatsSkipped.load();
            opsDecoded = o.opsDecoded.load();
            leafFbAbs = o.leafFbAbs.load();
            leafFbUnsorted = o.leafFbUnsorted.load();
            leafFbDecode = o.leafFbDecode.load();
            uniformSkip = o.uniformSkip.load();
            leafCacheHits = o.leafCacheHits.load();
            leafCacheMisses = o.leafCacheMisses.load();
            leafCacheFb = o.leafCacheFb.load();
        }
        return *this;
    }
    void add(const EvalStats& o) {
        leafInstances += o.leafInstances.load();
        leafFallbacks += o.leafFallbacks.load();
        repeatsIterated += o.repeatsIterated.load();
        repeatsSkipped += o.repeatsSkipped.load();
        opsDecoded += o.opsDecoded.load();
        leafFbAbs += o.leafFbAbs.load();
        leafFbUnsorted += o.leafFbUnsorted.load();
        leafFbDecode += o.leafFbDecode.load();
        uniformSkip += o.uniformSkip.load();
        leafCacheHits += o.leafCacheHits.load();
        leafCacheMisses += o.leafCacheMisses.load();
        leafCacheFb += o.leafCacheFb.load();
    }
};

struct Info {
    uint32_t version = 0;
    uint32_t flags = 0;
    uint32_t keyCount = 4;
    uint64_t logicalEvents = 0;   // expanded events in the whole file
    uint64_t chunkCount = 0;
    uint64_t patternCount = 0;
    uint64_t literalEvents = 0;   // events stored as literals (after dedup)
    uint64_t affineEvents = 0;    // events stored as affine runs (op 5, v3+)
    uint64_t uniqueEvents = 0;    // events stored in pattern defs (each once)
    uint64_t uniqueNotes = 0;     // stack-weighted notes in pattern defs
    uint64_t storedBytes = 0;     // chunk payload bytes after deflate
    uint64_t rawBytes = 0;        // chunk payload bytes before deflate
    std::string title, difficulty, opponent, player, gf, stage;
    double lengthMs = 0;
};

// An asset pack recorded in a .raid trailer (see the "embedded packs"
// section at the bottom of this file for the layout).
struct EmbeddedAsset {
    std::string name;           // logical pack name (usually the .rchr name)
    std::vector<char> data;     // raw file bytes, e.g. a complete .rchr
    bool reference = false;     // true: external .rchr reference, not bytes
    std::string refPath;        // reference target when reference == true
};

struct EncodeOptions {
    uint32_t chunkEvents = 8192;    // expanded events per chunk (decode granularity)
                                     // must be <= kMaxChunkExpand
    uint32_t minPattern = 8;        // shortest run worth storing as a pattern (>= 2)
    uint32_t maxPattern = 512;      // longest run the matcher tries (<= kMaxChunkExpand)
    int compressLevel = 6;          // miniz level 1..10
    bool patterns = true;           // false: store every event literally
    bool affine = false;            // true: extract affine runs from literal
                                    // plans into op-5 ops (format v3/v4)
    uint32_t minAffine = 12;        // shortest affine run worth an op-5
                                    // (>= 2; only used when affine = true)
    uint32_t laneBound = 0;         // reserved for lane-range validation (0 = 256)
    uint64_t maxDetectEvents = 0;   // 0 = no limit; pattern matching is skipped
                                     // above this many input events (memory)
};

// ---------------------------------------------------------------- writer --

// Encodes already time-sorted events. `metaJson` is stored (deflated) in the
// meta section; pass the chart-metadata JSON from raid_chart.cpp or any JSON
// object. Fails honestly: returns false with err set when the input cannot be
// represented (unsorted times, corrupt state...).
bool writeRaid(const std::string& path, const std::vector<Event>& events,
               std::string_view metaJson, const EncodeOptions& opt,
               Info* statsOut, std::string& err);

// Encodes an FL Studio project directly: every pattern's chart notes become
// pattern-table definitions (stored once, split into blocks that fit the
// decoder's per-chunk expansion bound) and each playlist clip becomes a
// pattern-instance op on the timeline — the file decodes as one contiguous
// chart, exactly like a materialized JSON chart, without ever building it.
// Projects without a playlist arrangement lay their chart patterns end to
// end. `song.flp#N` single-pattern mode stays on the Chart path instead.
// `opponentName`/`playerName` optionally stamp the meta character names
// (e.g. from embedded .rchr packs); empty keeps the defaults.
bool writeRaidFlp(const std::string& path, const FlpProject& project,
                  const EncodeOptions& opt, Info* statsOut, std::string& err,
                  std::string_view opponentName = {},
                  std::string_view playerName = {});

// ---------------------------------------------------------------- reader --

// A pattern-table record. `off`/`len` locate the pattern's op stream (a u32
// opCount followed by ops) inside Reader::patternBlob_.
struct PatternRec {
    uint64_t spanUs = 0;        // repeat period in microseconds
    bool hasPitch = false;      // false: every decoded pitch is -1
    uint32_t off = 0, len = 0;
};

// ------------------------------------------- format-2 pend emitter ------
// RUN_DESCRIPTOR_ABI.md v2: buffers the playable-note stream one
// timestamp span per side and emits either literal 5-double records
// ([timeMs, data, lengthMs, stack, uid], tag = timeMs >= 0), a single
// BLOCK element (tag -1) per span when every (data,lengthMs) group
// satisfies the stack/uid encoding preconditions, or a REPEAT element
// (tag -3) when consecutive spans are identical modulo a constant
// time stride and uid delta. RUN (tag -2) is reserved and never
// emitted.
//
// Owned by the ABI engine (AbiEngine::fmt2) and threaded through
// ChartStream::pumpPackedNotes -> Reader::rangeWindowPackedNotes ->
// Impl::rangeWindowPackedNotesChunk as an optional pointer; nullptr
// keeps the format-1 literal path bit-identical. Spans never straddle
// pump calls: rangeWindowPackedNotes flushes both sides' pending spans
// before returning, so the buffer only ever holds the current call's
// trailing timestamp group.
//
// Cap accounting (see RUN_DESCRIPTOR_ABI.md §7): acceptedTotal counts
// logical notes committed to the pend stream (buffered or emitted);
// the engine folds the delta into its live-debt counters after each
// call. callAccepted bounds accepts within one call against the
// caller-supplied logical room. elementsTotal counts emitted elements
// (literal record = 1, BLOCK = 1) for the element budget.
class PendFmt2 {
public:
    struct Group {
        double data = 0, lengthMs = 0;
        std::vector<uint32_t> pos;   // record indices within the span
    };
    // (data,lengthMs) group key — exact double equality, like the spec.
    struct Key {
        double data, lengthMs;
        bool operator==(const Key& o) const {
            return data == o.data && lengthMs == o.lengthMs;
        }
    };
    struct KeyHash {
        size_t operator()(const Key& k) const {
            const uint64_t a = std::bit_cast<uint64_t>(k.data);
            const uint64_t b = std::bit_cast<uint64_t>(k.lengthMs);
            return std::hash<uint64_t>{}(
                a * 0x9E3779B97F4A7C15ull +
                (b ^ 0x517CC1B727220A95ull) * 0xBF58476D1CE4E5B9ull);
        }
    };
    // Per-group classification result, parallel to Side::groups.
    struct EncGroup {
        int stackMode = 0;          // 1 CONST, 2 ARITH, 3 EXC
        double stack0 = 0, stackStep = 0;
        uint32_t excCount = 0, excOff = 0;   // excOff into encExc (pairs)
        uint32_t segCount = 0, segOff = 0;   // segOff into encSeg (triples)
    };
    struct Side {
        bool spanOpen = false;      // a timestamp span is being buffered
        int64_t curTimeUs = 0;      // active span's timestamp
        std::vector<double> rec;    // flat 5-stride span records
        std::vector<Group> groups;  // scratch, rebuilt per flush
        std::vector<uint32_t> ord;  // group emission order (by data,len)
        std::unordered_map<Key, uint32_t, KeyHash> gmap;
        // per-call / cumulative accept accounting (logical-note units)
        uint64_t callAccepted = 0;
        uint64_t acceptedTotal = 0;
        uint64_t elementsTotal = 0; // elements appended since reset
        bool callFull = false;
        // Pending REPEAT (tag -3) candidate: repBody holds the encoded
        // group doubles shared verbatim by every repeat (BLOCK group
        // section, repeat-0 uid segments); repCount repeats at stride
        // repDtMs starting at repT0Ms, with per-repeat uid delta
        // repUidStep. repBaseUid caches each segment's repeat-0
        // uidAtStart for delta verification. repCount==1 flushes as a
        // plain BLOCK — REPEAT is only emitted for chains of 2+.
        bool repOpen = false;
        std::vector<double> repBody;
        std::vector<double> repBaseUid;
        double repT0Ms = 0, repDtMs = 0, repUidStep = 0;
        double repLastTMs = 0;
        uint64_t repCount = 0;
        double repG = 0;
        // Span-signature cache: the last BLOCK-classified span's content
        // signature plus its full classification (groups/order/encodings).
        // A later span with the same signature rebuilds its element body
        // from this cache with a constant uidAtStart patch — identical to
        // re-running grouping+classify, minus the per-record passes.
        bool prevSigOk = false;
        uint64_t prevSig = 0;
        uint32_t prevN = 0;
        double prevFirstUid = 0;
        std::vector<uint32_t> prevOrd;
        std::vector<EncGroup> prevEncs;
        std::vector<double> prevEncExc;
        std::vector<double> prevEncSeg;
        struct PrevGrp { double data, lengthMs; uint32_t count; };
        std::vector<PrevGrp> prevGrp;
    };
    Side sides[2];
    // Profiling: span-signature fast-path hits vs full classifications.
    uint64_t spanSigHits = 0, spanSigSlow = 0;

    // Seek/clear: drop buffered spans and zero all counters. Buffered
    // records are committed debt — callers must clear the pend queues
    // at the same time (gh_engine_seek/pend_clear do).
    void reset();
    // Start a new rangeWindowPackedNotes call: callAccepted = 0.
    void beginCall();
    // Buffer one playable record. Returns 0 accepted, 1 room-full
    // (record NOT consumed — caller stops the walk and resumes at
    // lastIndex+1). On a timestamp change the previous span is
    // classified and flushed into `out` first, preserving order.
    int add(int sideIdx, int64_t timeUs, double data, double lengthMs,
            double stack, double uid, size_t room,
            std::vector<double>& out);
    // Flush both sides' pending spans (end of a pump call). BLOCK when
    // eligible, literals otherwise — never partial descriptors (V7).
    void flushAll(std::vector<double>& out0, std::vector<double>& out1);
    // flushAll variant forcing literals (pend-format downgrade).
    void flushAllLiteral(std::vector<double>& out0,
                         std::vector<double>& out1);

private:
    void flushSide(int s, std::vector<double>& out, bool literalOnly);
    bool classifyGroup(const Side& S, const Group& g, EncGroup& e);
    // Write the classified span's BLOCK group-section bytes (everything
    // after the 3-double BLOCK header) into `body`, in emission order.
    void buildBody(Side& S, std::vector<double>& body);
    // Extend the pending REPEAT with this span's body, or flush the
    // pending repeat and start a new candidate. `G` is the group count,
    // `timeMs` the span's shared timestamp.
    void chainRepeat(int si, std::vector<double>& out,
                     const std::vector<double>& body, double G,
                     double timeMs);
    // Emit the pending repeat as BLOCK (count 1) or REPEAT (count 2+).
    void flushRepeat(int si, std::vector<double>& out);

    // Classification scratch (reused across flushes; cleared per span).
    std::vector<EncGroup> encs;
    std::vector<double> encExc;    // (indexDelta, stackValue) pairs
    std::vector<double> encSeg;    // (startIdx, uidAtStart, step) triples
    std::vector<double> elemBody;  // last classified span's group bytes
    std::vector<uint32_t> stackTouched;
    std::vector<uint32_t> stackCnt;  // 65536-entry dominant-value counter
};

// Random-access reader over a .raid file. Only the header and chunk index
// are resident after open(); meta, patterns and chunks are read on demand.
// Decoded chunks are kept in a small LRU so sequential playback decodes each
// chunk once.
//
// Thread safety: range(), chunkEvents(), metaJson() and chunkEventsAsync()
// may be called concurrently from multiple threads, and the Reader (or the
// process) may be destroyed while async decodes are in flight — workers hold
// their own reference to the file state. File reads are serialized internally;
// decompression and pattern expansion run in parallel. chunkEventsAsync
// decodes at most setMaxConcurrentDecodes() chunks at once and every decode
// is bounded by setMemoryBudgetBytes().
class Reader {
public:
    Reader() = default;
    ~Reader();
    Reader(const Reader&) = delete;
    Reader& operator=(const Reader&) = delete;

    bool open(const std::string& path, std::string& err);
    void close();
    bool isOpen() const;
    const Info& info() const;
    const std::string& path() const;

    // The meta JSON (without its crc trailer), or "" when absent/corrupt.
    std::string metaJson();

    // Embedded asset packs from the file's trailer (empty when absent).
    // The trailer CRC is verified; a corrupt trailer is an error, not
    // silently ignored data.
    bool embeddedAssets(std::vector<EmbeddedAsset>& out, std::string& err);

    // Index of the last chunk whose firstTimeUs <= timeUs (-1 before the
    // first chunk).
    int64_t chunkAtOrBefore(int64_t timeUs) const;

    // Decodes chunk i, appending its expanded events to out (LRU cached).
    // Verifies payload size and CRC32 and the expanded-event count.
    bool chunkEvents(size_t i, std::vector<Event>& out, std::string& err);

    // All expanded events with timeUs in [startUs, endUs), in time order.
    // Decodes only the chunks that can contain the range; memory stays
    // proportional to the window, never to the chart's logical size.
    // When `indices` is non-null it receives each event's global expanded
    // index (the value LaneNote::id / script note ids are based on), so
    // streaming consumers keep stable ids without materializing the chart.
    bool range(int64_t startUs, int64_t endUs, std::vector<Event>& out,
               std::string& err, std::vector<uint64_t>* indices = nullptr);

    // Window-sliced variant of range(): identical events and global indices,
    // but cache misses decode only the requested window instead of the
    // whole chunk (repeat arithmetic + window clipping inside the op
    // interpreter). Slices are not inserted into the chunk LRU, so repeated
    // windows over the same chunk re-slice; use for benchmarking and for
    // access patterns where whole-chunk decode is wasteful. range() remains
    // the reference implementation.
    bool rangeWindow(int64_t startUs, int64_t endUs, std::vector<Event>& out,
                     std::vector<uint64_t>& indices, std::string& err);

    // rangeWindow() variant that appends packed 7-double records directly,
    // skipping the Event + index vectors entirely (the hot streaming path):
    //   [timeMs, lane, side, lengthMs, kind|flags<<8|type<<16, stack, index]
    // `minIndex` is a resume cursor — events with global index < minIndex
    // are skipped (already emitted before a record-limit stop). Global
    // indices are strictly monotonic with event time, so resuming at
    // startUs = last emitted event's time with minIndex = lastIndex + 1
    // neither duplicates nor drops events, including same-timestamp runs.
    // `maxRecs` bounds records appended this call (0 = unlimited);
    // `completed` returns false when the limit stopped the walk mid-window.
    // `lastIndex` receives the global index of the last emitted record
    // (unchanged when none were emitted); `stackSum` accumulates
    // sum(stack>0?stack:1) for feed-rate telemetry.
    bool rangeWindowPacked(int64_t startUs, int64_t endUs,
                           std::vector<double>& out, size_t maxRecs,
                           uint64_t minIndex, uint64_t& lastIndex,
                           bool& completed, uint64_t& stackSum,
                           std::string& err);

    // rangeWindowPacked() variant emitting the final per-side pend
    // records directly — 5 doubles each:
    //   [timeMs, data, lengthMs, stack, index]
    //   data = (side==1 ? 0 : 4) + lane   (0 opponent -> 4+lane,
    //                                     1 player  -> lane)
    // Events that are not playable notes (lane > 3 or side not in
    // {0,1}) are skipped, matching the engine's pending->pend filter.
    // `room0`/`room1` bound how many records each side queue may still
    // accept; emission stops at the first playable event whose side is
    // full — `completed` returns false and callers resume at
    // (lastTimeUs, lastIndex + 1) exactly like rangeWindowPacked().
    // `lastTimeUs` receives the last emitted event's timeUs.
    // `fmt2` (optional): when non-null, records are grouped into
    // format-2 pend elements (see PendFmt2) instead of literal records;
    // room0/room1 then bound LOGICAL notes per side per call, enforced
    // inside PendFmt2::add via callAccepted. Spans are flushed before
    // return on every path.
    bool rangeWindowPackedNotes(int64_t startUs, int64_t endUs,
                                std::vector<double>& out0,
                                std::vector<double>& out1,
                                size_t room0, size_t room1,
                                uint64_t minIndex, uint64_t& lastIndex,
                                int64_t& lastTimeUs, bool& completed,
                                uint64_t& stackSum, PendFmt2* fmt2,
                                std::string& err);

    // Cumulative decode-work counters (leaf instances, repeats iterated vs
    // arithmetically skipped, ops walked). Snapshot for benchmarking.
    EvalStats evalStats() const;

    // One stretch of a chunk's op stream, in playback order. Only LEAF
    // ops produce segments: literal runs always, and pattern instances
    // whose definitions contain no further pattern ops — patterns that
    // merely wrap other patterns are traversed but not logged. Pattern
    // identity only exists here — expanded events lose it — so this is
    // the API for "which pattern is playing when" logging and analysis.
    struct OpSegment {
        int64_t startUs = 0, endUs = 0;  // covered time range
        uint32_t chunk = 0;              // chunk index
        uint8_t kind = 0;                // 0 = literal run, 2 = pattern instance
        uint32_t count = 0;              // literal: event count; pattern: patternId
        uint32_t aux = 0;                // pattern: repeatCount (0 for literals)
        int32_t pitchDelta = 0, laneDelta = 0;  // pattern transforms
    };

    // Walks the op streams of chunks overlapping [startUs, endUs) and appends
    // their segments in order — literals AND pattern instances, so callers
    // can see exactly where one pattern ends and another begins. Decodes the
    // chunk payloads but does not materialize events; memory stays bounded
    // by one chunk payload at a time.
    bool opLog(int64_t startUs, int64_t endUs, std::vector<OpSegment>& out,
               std::string& err);

    // First/last event time of chunk i (for prefetch planning).
    bool chunkTimeRange(size_t i, int64_t& firstUs, int64_t& lastUs) const;
    // Time of the last event in the file (0 when empty).
    int64_t durationUs() const;

    // Decodes chunk i on a worker thread. Safe to call concurrently with
    // range()/chunkEvents() and to destroy the Reader while the future is
    // outstanding (the worker keeps the file state alive until it finishes).
    std::future<bool> chunkEventsAsync(size_t i, std::vector<Event>* out);
    // Prefetch variant: decodes chunk i into the LRU cache only, with no
    // event copy out. Cheaper and half the memory of chunkEventsAsync for
    // callers that only need the cache warm.
    std::future<bool> warmChunkAsync(size_t i);
    // Batch variant: warms chunks [first, last) inside ONE worker thread.
    // Spawning a std::async per chunk costs ~0.1 ms of thread creation
    // each — a dense prefetch window is hundreds of chunks, which used to
    // monopolize a frame. Batches keep worker parallelism without the
    // thread-storm.
    std::future<bool> warmChunksAsync(size_t first, size_t last);

    // Bounds for concurrent/async decoding. At most `n` chunk decodes run at
    // once across all threads (default 2); `bytes` caps the events a single
    // chunk decode may materialize — a chunk whose expanded count exceeds
    // bytes/sizeof(Event) is rejected with an error instead of allocating
    // beyond the budget (default 512 MiB, still bounded by kMaxChunkExpand).
    // Call before opening or while idle; changing it does not affect decodes
    // already running.
    void setMaxConcurrentDecodes(int n);
    void setMemoryBudgetBytes(uint64_t bytes);
    uint64_t memoryBudgetBytes() const;
    // Resident decoded events in the chunk LRU cache and its capacity
    // (memory-budget derived). For playback memory statistics.
    uint64_t cachedEvents() const;
    uint64_t cachedEventCapacity() const;
    // Chunk-cache instrumentation for density benchmarking: cumulative
    // chunk queries that hit/missed the LRU, actual chunk decodes, and
    // raw payload bytes read for decode. Hit rate exposes when chunk size
    // or access pattern works against the cache.
    void cacheStats(uint64_t& hits, uint64_t& misses,
                    uint64_t& decodes, uint64_t& bytesDecoded) const;
    // Miss-path attribution: decodes paid by the prefetch warmer, the
    // whole-chunk range path, and the sliced (uncached) window path.
    void missPathStats(uint64_t& warm, uint64_t& range,
                       uint64_t& slice, uint64_t& chunk) const;
    // Decode-phase timers (nanoseconds, cumulative): payload read+inflate+crc,
    // op-stream expansion (emitOps), and LRU eviction scans inside cacheStore.
    void decodePhaseStats(uint64_t& readNs, uint64_t& emitNs,
                          uint64_t& storeNs) const;
    // Phase D compiled op-cache footprint in bytes (ops + literal events +
    // group entries across all compiled patterns). 0 when disabled.
    uint64_t compiledCacheBytes() const;
    // Decode semaphore slots currently held (worker + synchronous decodes).
    // For worker-utilization telemetry.
    int decodeSlotsInUse() const;

    // Unique notes stored in the pattern table: events physically present in
    // pattern defs (each stored once, never expanded), stack-weighted for
    // `notes`. This is the ghost-note-free count — FL pattern defs only hold
    // events inside playlist clip windows, so notes that live in a pattern
    // but never play are not counted. Decodes the (deflated) pattern section
    // only; chunk payloads are not touched.
    bool uniqueStats(uint64_t& events, uint64_t& notes, std::string& err);

    // ---- editor access -------------------------------------------------
    // Raw structural access for the .raid document editor (raid_doc.cpp).
    // patternBlob() returns the decompressed pattern section INCLUDING its
    // trailing u32 crc; patternRecs() the per-pattern table records.
    // chunkPayloadRaw() returns chunk i's decompressed payload:
    // u32 opCount + ops + u64 expandedCount trailer (crc verified).
    bool patternBlob(std::vector<char>& out, std::string& err);
    bool patternRecs(std::vector<PatternRec>& out, std::string& err);
    bool chunkPayloadRaw(size_t i, std::vector<char>& out, std::string& err);

    uint64_t logicalEvents() const { return info().logicalEvents; }

private:
    struct ChunkEnt {
        uint64_t firstEvent = 0;
        int64_t firstTimeUs = 0, lastTimeUs = 0;
        uint64_t offset = 0;
        uint32_t storedSize = 0, rawSize = 0;
        uint32_t expanded = 0, opCount = 0;
        uint32_t crc = 0, flags = 0;   // flags bit0: payload is deflated
    };
    struct Cached {
        size_t index = 0;
        uint64_t stamp = 0;
        std::vector<Event> events;
    };

    struct Impl;
    std::shared_ptr<Impl> impl_;
    int decTotal_ = 4;
    uint64_t memBudget_ = 512ull << 20;
};

// Incremental op-stream logger. Call tick(horizonUs) as playback advances;
// it walks only the chunks covering newly-played time and appends each
// literal run / pattern instance to `path` in playback order, marking every
// pattern->pattern change. Pattern identity exists only in the op stream
// (expanded events lose it), so this is the tool for "which pattern is
// playing when". Memory stays bounded: it never materializes events, and
// already-logged chunks are skipped by a per-chunk ordinal.
class PatternLogger {
public:
    PatternLogger() = default;
    ~PatternLogger() { close(); }
    PatternLogger(const PatternLogger&) = delete;
    PatternLogger& operator=(const PatternLogger&) = delete;

    // Opens `path` for writing (truncates any previous log). `rd` must
    // outlive the logger.
    bool open(Reader& rd, const std::string& path, std::string& err);
    // Flushes the tail and closes the file.
    void close();

    // Logs every op segment starting before horizonUs that has not been
    // logged yet. horizonUs must be non-decreasing (song time in us);
    // close() flushes the remainder.
    bool tick(int64_t horizonUs, std::string& err);

    uint64_t patternInstances() const { return instances_; }
    uint64_t patternChanges() const { return changes_; }
    bool isOpen() const { return f_ != nullptr; }
    const std::string& path() const { return path_; }

private:
    Reader* rd_ = nullptr;
    FILE* f_ = nullptr;
    std::string path_;
    int64_t winStartUs_ = 0;
    int64_t prevHorizonUs_ = -1;
    std::unordered_map<uint32_t, uint32_t> written_;  // chunk -> segments logged
    int64_t prevPatId_ = -1;  // last pattern id; -1 right after a literal
    uint64_t instances_ = 0, changes_ = 0;
};

// One chunk as prepared by an editor: `payload` is the complete sealed
// chunk payload (u32 opCount + ops + u64 expandedCount). firstEvent is the
// chunk's global expanded-event index; firstTimeUs/lastTimeUs its event
// time range (index entries require non-decreasing, non-overlapping ranges).
struct DocChunkOut {
    std::vector<char> payload;
    uint64_t firstEvent = 0;
    int64_t firstTimeUs = 0, lastTimeUs = 0;
    uint32_t expanded = 0, opCount = 0;
};

// Writes a .raid file from editor-prepared sections: `patSection` is the
// raw (uncompressed) pattern table (u32 count + records + u32 crc), chunks
// carry their sealed payloads. Same layout/validation as writeRaid.
bool writeRaidDoc(const std::string& path, const std::vector<char>& patSection,
                  std::vector<DocChunkOut>& chunks, uint64_t logicalEvents,
                  uint64_t literalEvents, uint64_t uniqueEvents,
                  uint64_t uniqueNotes, std::string_view metaJson,
                  const EncodeOptions& opt, Info* statsOut, std::string& err);

// Minimum format version a sealed chunk payload requires (1-4).
// See raid.cpp payloadMinVersion.
uint32_t chunkPayloadVersion(const std::vector<char>& payload);

// Lossless affine transcode: rewrites a .raid's chunk-level literal ops
// into affine (op-5) runs where they pay off, leaving the pattern table,
// meta and every non-literal op byte-identical. Unlike a decode/re-encode
// this preserves the original pattern segmentation exactly, so the output
// can never be larger than the input (the encoder only emits an affine op
// when its deflated size beats the literal alternative). Embedded asset
// trailers are carried over. `opt.affine`/`opt.minAffine` tune extraction.
bool transcodeAffine(const std::string& in, const std::string& out,
                     const EncodeOptions& opt, Info* statsOut,
                     std::string& err);

// Quick magic check without parsing the index.
bool isRaidFile(const std::string& path);

// ------------------------------------------------------- embedded packs --
//
// A .raid file may carry embedded asset packs — typically .rchr character
// archives — in an optional trailer appended after the last chunk:
//
//   [assets]  v1 (footer reserved = 0): u32 packCount, then per pack:
//             u32 nameLen + name bytes + u64 dataSize + raw data bytes
//   [assets]  v2 (footer reserved = 1): u32 packCount, then per pack:
//             u8 type (0 = embedded, 1 = reference) + u32 nameLen + name +
//             u64 size + payload. Embedded payload = raw file bytes;
//             reference payload = UTF-8 path to an external .rchr.
//   [footer]  24 bytes at EOF: magic "RAIDASST" (8), u64 assetsOffset,
//             u32 crc32 of the assets blob, u32 reserved (= blob version)
//
// The trailer sits past every section the header/index describe, so readers
// that predate it simply never look there — no version bump is needed and
// old builds still play the chart (with default sprites). New readers find
// the footer by reading the last 24 bytes. v2 records are not understood by
// pre-v2 readers: they fail the trailer parse and skip the packs, which
// degrades to default sprites rather than breaking the chart.

// Appends the assets trailer to an existing .raid file, replacing any
// trailer already present. `assets` may be empty to strip a trailer.
// Fails when `path` is not a raid file.
bool embedAssets(const std::string& path,
                 const std::vector<EmbeddedAsset>& assets, std::string& err);

}  // namespace gh::raid
