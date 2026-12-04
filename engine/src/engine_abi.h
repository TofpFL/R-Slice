// C ABI for the playback-engine boundary — see docs/ICHART_SOURCE.md §6.
//
// Flat, POD-only interface so Haxe (hxcpp) and other hosts can drive a
// streaming chart without C++ classes, virtuals, or pointers into
// GC-managed objects. Pull model: the caller passes song time (`nowMs`)
// and drains due events each frame.
//
// This header is plain C — safe to include from C and C++.
#pragma once

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// Event kinds emitted through GhGameplayEvent. Note is the only kind the
// RAID backend produces today; the field exists so JSON/side-channel
// events can share the shape later.
enum GhEventKind {
    GH_EVENT_NOTE = 0,
    GH_EVENT_CAMERA = 1,
    GH_EVENT_CHARACTER = 2,
    GH_EVENT_STAGE = 3,
    GH_EVENT_HEALTH = 4,
    GH_EVENT_MARKER = 5,
    GH_EVENT_TEMPO = 6
};

typedef struct GhGameplayEvent {
    double timeMs;          // event time, song milliseconds
    int32_t kind;           // GhEventKind
    int32_t lane;           // 0..keys-1, -1 for non-lane events
    int32_t side;           // 0 opponent, 1 player, 2 gf
    float lengthMs;         // sustain length, 0 = tap
    uint8_t noteKind;       // 0 normal, 1 mine
    uint8_t noteFlags;
    uint16_t noteType;      // index into chart meta noteTypes
    uint16_t stack;         // stacked-note multiplicity (>= 1)
    int64_t aux;            // kind-specific payload (0 for notes)
    uint64_t id;            // stable per-chart id (raid: global expanded index)
} GhGameplayEvent;

typedef struct GhEngineInfo {
    int32_t engine;         // 0 json, 1 raid
    char format[32];        // "raid", "fnf-json", ...
    uint64_t logicalEvents; // total events if known, else 0
    uint64_t rawBytes;      // file size on disk, 0 if unknown
    int32_t seekable;       // 0 = live/unseekable stream
    double bpm;             // starting tempo (bpmAt(0)); 0 when unknown
} GhEngineInfo;

// Backend selection by file: magic bytes / extension decide the engine.
// Returns NULL on failure; `err`/`errLen` receive a reason when provided.
void* gh_engine_open(const char* path, char* err, size_t errLen);
void gh_engine_close(void* engine);

// Fills `out` with engine/format info. Returns 0 on success.
int32_t gh_engine_info(void* engine, GhEngineInfo* out);

// Stack-weighted total notes the chart can produce — the FNF "note count"
// where one press hits a whole stack. `side` selects the strumline side:
// 0 opponent, 1 player, 2 gf, -1 all sides. Opponent/gf notes never reach
// the results tally, so side=1 is the "totalNotes" denominator. RAID: sum
// of event.stack over every expanded event (computed once, cached per
// side). JSON: sum over materialized notes. Returns 0 when unknown.
double gh_engine_note_total(void* engine, int32_t side);

// Drains up to `capacity` events due in (lastPoll, nowMs + lookahead].
// `nowMs` is song time from the audio clock — passed in, never owned.
// Events are consumed; polling twice with the same nowMs returns nothing
// new. Returns the number of events written to `buf`.
size_t gh_engine_poll(void* engine, GhGameplayEvent* buf, size_t capacity,
                      double nowMs);

// Horizon-parameterized variant of gh_engine_poll: identical drain
// semantics, but the pump fills toward nowMs + horizonMs instead of the
// fixed internal lookahead. Lets hosts bound their materialization window
// to what consumers can actually hold (e.g. a strumline's render
// distance) instead of a fixed seconds-of-chart window that overflows on
// ultra-dense charts. horizonMs <= 0 selects the default lookahead.
size_t gh_engine_poll_h(void* engine, GhGameplayEvent* buf, size_t capacity,
                        double nowMs, double horizonMs);

// Packed-note variant of gh_engine_poll_h for hosts that only need the
// playable-note stream (the FNF strumline path). Drains the same pending
// queue and pumps identically, but appends playable notes directly into
// the engine's internal per-side pend queues as 5-double records:
//   [timeMs, data, lengthMs, stack, id]
// where data = sideIndex * 4 + lane. side 0 = opponent (data 4+lane),
// side 1 = player (data lane). Non-note events and gf/invalid-lane notes
// are dropped. Appending stops when a side's pend reaches the internal
// cap; the remainder stays pending for the next call (backpressure).
// Returns the total records appended this call.
int32_t gh_engine_poll_notes(void* engine, double nowMs, double horizonMs);

// Strumline-facing accessors for the pend queues filled by
// gh_engine_poll_notes. gh_engine_pend_info returns a pointer to the
// first unconsumed record of `side` (0 opponent, 1 player) and the number
// of unconsumed records; the pointer is valid until the next poll or
// consume on this engine. gh_engine_pend_consume drops `count` records
// from the front of that side's queue. gh_engine_pend_clear empties both
// sides (seek/reset). All are no-ops on null/bad handles.
const double* gh_engine_pend_data(void* engine, int32_t side);
int32_t gh_engine_pend_count(void* engine, int32_t side);
void gh_engine_pend_consume(void* engine, int32_t side, int32_t count);
void gh_engine_pend_clear(void* engine);

// Pend stream format (RUN_DESCRIPTOR_ABI.md v2): 1 = literal 5-double
// records (format 1, bit-identical legacy layout), 2 = tagged element
// stream — literals plus BLOCK descriptors that expand to many notes.
// RAID engines report 2 by default (RAID_JUDGE_STRICT pins 1); JSON
// engines always report 1. gh_engine_set_pend_format is the consumer
// negotiation hook — call it BEFORE feeding; it returns -1 on a bad
// handle/format or a JSON engine.
//
// On format 2, gh_engine_pend_count/pend_consume count ELEMENTS, not
// logical notes (a BLOCK element can carry thousands). Walk the stream
// with the element helpers below; gh_engine_pend_logical_count reports
// the physical-note debt for cap checks.
int32_t gh_engine_pend_format(void* engine);
int32_t gh_engine_set_pend_format(void* engine, int32_t fmt);

const double* gh_engine_pend_ptr2(void* engine, int32_t side);
int32_t      gh_engine_pend_elems(void* engine, int32_t side);
double       gh_engine_pend_elem_time(const double* p);  // first-note ms
double       gh_engine_pend_elem_size(const double* p);  // doubles consumed
void         gh_engine_pend_consume_elems(void* engine, int32_t side,
                                          int32_t elemCount);
double       gh_engine_pend_logical_count(void* engine, int32_t side);

// Statistics for the expired prefix dropped by gh_engine_pend_expire.
// judged* describe records in [songStartMs, hitWindowStartMs) — the band
// the strumline would have skipped as past-due; the host applies aggregate
// miss/auto-hit accounting for them. silentCount records below
// songStartMs are dropped unjudged (pre-start notes, same as sprites).
typedef struct GhPendExpire {
    double judgedCount;     // logical notes in the judged band
    double stackSum;        // stack-weighted sum of judged records
    double firstTimeMs;     // timeMs of first judged record
    double lastTimeMs;      // timeMs of last judged record
    double silentCount;     // pre-start records dropped unjudged
    double firstData;       // data int of first judged record
    double firstUid;        // event id of first judged record
    double physicalRecords; // literal-equivalent notes dropped (fmt2;
                            // equals judgedCount+silentCount on fmt1)
    double elementCount;    // pend elements dropped (fmt2; == records fmt1)
} GhPendExpire;

// Drops the expired prefix of `side`'s pend queue in one native pass —
// the same set the Haxe drain would skip record-by-record
// (timeMs < songStartMs || timeMs < hitWindowStartMs). Records are
// time-ordered so the expired set is always a prefix. Judged-band stats
// are written to `out` (may be NULL). Returns the judged record count.
// No-op on null/bad handles and non-pend engines.
int32_t gh_engine_pend_expire(void* engine, int32_t side,
                              double songStartMs, double hitWindowStartMs,
                              GhPendExpire* out);

// Rewind for restart / practice / scrub. Returns 0 on success.
int32_t gh_engine_seek(void* engine, double tMs);

// Optional decode warm-up for [tMs, tMs+horizonMs). No-op for engines
// without a decode cache.
void gh_engine_prefetch(void* engine, double tMs, double horizonMs);

// Chunk decode-cache instrumentation for raid engines, written into
// `buf` as "hits=.. misses=.. decodes=.. bytes=.. cached=.. cap=..".
// Writes "json" for materialized charts. Returns 0 on success, -1 on a
// bad handle or insufficient buffer.
int32_t gh_engine_cache_stats(void* engine, char* buf, size_t len);

// One stretch of a chunk's op stream (raid only) — see
// gh::raid::Reader::OpSegment. kind 0 = literal run, 2 = pattern
// instance; for patterns `count` is the patternId and `aux` the repeat
// count. Expanded events lose pattern identity; this is the "which
// pattern is playing when" view used for call-driven scheduling/logging.
typedef struct GhOpSegment {
    double startMs;
    double endMs;
    uint32_t chunk;
    uint8_t  kind;
    uint32_t count;
    uint32_t aux;
    int32_t  pitchDelta;
    int32_t  laneDelta;
} GhOpSegment;

// Fills `buf` with op segments overlapping [startMs, endMs), in playback
// order. Returns the number written (0 for json engines / empty window).
// Decodes chunk op streams synchronously — callers should throttle and
// keep windows modest; it does not materialize events.
size_t gh_engine_oplog(void* engine, double startMs, double endMs,
                       GhOpSegment* buf, size_t capacity);

// Last pump/decode error for the engine (empty string when healthy).
// Lets streaming hosts distinguish "no events due" from a stalled feed.
int32_t gh_engine_last_error(void* engine, char* buf, size_t len);

#ifdef __cplusplus
}
#endif
