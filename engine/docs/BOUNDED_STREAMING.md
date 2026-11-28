# Bounded-Memory Streaming Architecture

Audit + implementation log for the E404C memory-exhaustion fix. Applies to
**every platform** — the bounds live in shared engine code (`gh_core`) and
the shared Haxe stream layer; only asset I/O differs per platform.

## The failure

E404C: 173,354,427 logical events, 5.3 MB compressed, 111 MB decoded,
58,844 chunk decodes. On Android the app was LMK-killed at ~88 s
(1.8 GB RSS + 4.8 GB swap); PC showed the same signature (frame 16.6 →
93.2 ms, monotonic buffer growth).

## Phase 1 — audit: where logical events became resident

| # | Location | Retention bug | Fix |
|---|----------|---------------|-----|
| 1 | `AbiEngine::pending` (`engine_abi.cpp`) | Converted-but-undrained events; backlog check counted only the *unconverted* half, so `pending` grew without bound while the caller lagged | Counted in `backlog()` together with `evsBuf`; capped at `kMaxPendingEvents` (1M) |
| 2 | `AbiEngine::evsBuf`/`idxBuf` | Vector + drain cursor: the **consumed prefix stayed resident until a full drain that never arrives under saturation**. Measured: `evsBuf` grew to **169,280,832 events (~5 GiB)** while the true backlog stayed ~2.2M | `compactPair()` moves the live tail to scratch and swaps once `bufPos >= 2^18`; peak `evsBuf` now **2,467,692 events (~80 MB)** |
| 3 | `PlaybackFeed::evsBuf_`/`idxBuf_` (`raid_chart.cpp`) | Same prefix-retention bug, and **no backlog cap at all** in the fetch loop | Same `compactPair` + `kMaxBufferedEvents` (2M) stall |
| 4 | `Session::gcMarginMs_` (`session.hpp`) | Default **30 s** of resolved `LaneNote`s kept for "scroll-off" — at spam densities that's tens of millions of notes (~GBs). No caller ever overrode it | Default → **5 s** (streaming charts don't support deep rewind anyway) |
| 5 | `RaidChartStream` → `Strumline.noteData` | Every polled event became a `SongNoteData`; engine lookahead was a fixed **4 s** regardless of what the strumlines could render. At 3M ev/s that's millions of live Haxe objects (observed `oppData=2,728,658`) | Feed horizon = max(strumline `renderDistanceMs`) + 300 ms margin; hard per-side cap (`RAID_NOTE_CAP`, default 131,072) pauses the feed — engine backpressure, nothing dropped |
| 6 | `Strumline.noteData` compaction | Old rule required `nextNoteIndex > 8192 && nextNoteIndex*2 > length` — the unspawned tail kept `length` large so compaction rarely fired | `RaidChartStream.compact()` splices eagerly at `nextNoteIndex >= 32768` |
| 7 | `RaidNoteJudge` record arrays | 4 parallel arrays (`datas/times/sprites/checked`) lived until `travelMs` (~4.7 s) even after the sprite was judged | Resolved sprites retire immediately (`hasBeenHit/hasMissed/handledMiss/!alive`); far-past unmaterialized records still retire at travel distance |
| 8 | `gh_engine_note_total` | First call **decoded every chunk** to count events — for E404C that's all 58,844 chunks at song start (bulk of the 35.6 s `em`) and it polluted the decode cache | Meta JSON stores stack-weighted `playerNotes`/`opponentNotes`/`allNotes`; `note_total()` answers from meta in **0.0 ms** when present, falls back to full scan otherwise |

Pattern expansion itself (`leaf`, `cpat`) was never the memory problem —
patterns stay compressed in the chunk LRU; only the *decoded event
window* was unbounded.

## Budgets (all shared, all platforms)

| Resource | Budget | Mechanism |
|----------|--------|-----------|
| `evsBuf`+`idxBuf` (unconverted) | ≤ ~2.3M events (~75 MB) | `kMaxBufferedEvents` stall + `compactPair` prefix reclaim |
| `pending` (converted, undrained) | ≤ 1M events (~48 MB) | `kMaxPendingEvents` conversion pause + `compactPrefix` |
| Total native event backlog | ≤ ~3.3M events (~125 MB) | `backlog() = evsBuf-tail + pending-tail` counted together |
| Decode chunk LRU | 128 MiB (`cached=5,592,405` events cap) | existing byte-budget LRU, unchanged |
| `noteData`/`raidPend*` per strumline | ≤ 131,072 (`RAID_NOTE_CAP`) | feed pause = backpressure; order preserved, zero drops |
| `RaidNoteJudge` records | ~horizon window + 32,768 splice threshold | judged-sprite early retirement; primitive arrays ~40 B/record |
| `Session` lanes (native path) | ~4 s lookahead unresolved + 5 s resolved | `gcBefore` + `gcMarginMs_=5000` |

Backpressure semantics: when a budget is hit the engine **stalls `fedUs`**
(position preserved, ordering preserved) rather than dropping events.
Consumers that keep up never see the stall.

## Phase 2b — deferred materialization (rolling window + object recycling)

Second-generation fix for the *throughput* ceiling the first pass exposed:
memory stayed bounded but E404C's ~3M events/sec still allocated one
`SongNoteData` (+ `params` array) per event at feed time — GC churn that
saturated the frame budget and starved the strumlines.

**Design: primitives in, objects out.** Streamed events now travel as
flat primitives end-to-end; `SongNoteData` is constructed only at the
last moment it can matter:

```
engine flat event ──> Strumline.raidPend* (5 primitive arrays, no alloc)
                          │  drained by updateNotes at renderWindowStart
                          ├─ judge-eligible tap ──> RaidNoteJudge.addRaw
                          │     (times/pdata/pstack/puid/sprites — ~40 B,
                          │      no object) + RaidGLNotes.addNoteRaw
                          │     └─ materialize() at judgement ──> builds
                          │        SongNoteData lazily, then NoteSprite
                          └─ everything else (holds/kinded/customPos/
                             compareMode) ──> SongNoteData built here,
                             sprite path unchanged
```

- **`Strumline.raidPend{Time,Data,Len,Stack,Uid}`** — per-strumline FIFO,
  drained through the *same* `songStart/hitWindowStart/renderWindowStart`
  gate the `noteData` scan used. `raidPendingCount()` feeds the
  `RAID_NOTE_CAP` backpressure check (unchanged semantics: stall, never
  drop). Consumed prefix splices at 65,536.
- **`RaidNoteJudge`** — added `pdata/pstack/puid` primitive arrays;
  `datas[i]` stays `null` until `materialize(i)` lazily constructs the
  `SongNoteData` (only for records that actually get judged — auto-side
  hits, miss-edge, or human presses via `getPendingMayHit`/`dirAt`).
  `dirAt(i)` answers the input path's direction query without touching
  `datas`.
- **`RaidGLNotes`** — `noteObjs` (object identity) replaced by `uids`
  (engine event id, stable across seeks) + a parallel `gdead` flag array.
  `findUidIndex` keeps the binary-search + equal-time-run scan; kill
  lookup is now O(1) flag set instead of a `Map` (which also couldn't key
  on `Float` anyway). `addNoteRaw` feeds GPU batches without any
  `SongNoteData`.
- **`SongNoteData.raidUid`** — new `@:jignored` field carrying the engine
  event id (flat buffer field 7, `uint64 → double`, exact to 2^53).
- **`raid_bridge.cpp`** — flat event stride 6 → 7 fields, appends `g.id`.

Allocation profile at ~3M events/sec: before ≈ 3M `SongNoteData`+params
allocs/sec at feed time; after ≈ 0 for judge-eligible notes (the
materialized `SongNoteData` is built inside `materialize()`, amortized
with the sprite it feeds) plus ~40 B/record of primitive arrays for the
judgement window. The garbled visuals are unchanged — same notes reach
the GPU batch — but the per-event CPU cost drops to a handful of array
pushes.

## Phase 3 — pattern-aware streaming

Already satisfied by the existing design and preserved:

- `.raid` chunks stay compressed; `Reader::rangeWindow` expands only the
  `[start,end)` slice through the LRU — repeated patterns are never
  materialized as objects, `leaf`/`lskip` counters show expansion cost
  only.
- `opLog` exposes pattern *instances* (patternId, repeats, pitch/lane
  transforms) for the lookahead window — arithmetic view, not expansion.
- Seek (`gh_engine_seek`) resets `fedUs`/buffers/prefetch; determinism is
  unchanged because expansion is a pure function of (chunk, window).

## Phase 5 — cross-platform

- Bounds live in `gh_core` (engine_abi, raid_chart, session) — compiled
  identically into `libApplicationMain.so` (Android) and the desktop lib.
- Haxe bounds (`noteCap`, horizon, `compact`) are in `#if (cpp &&
  (windows || android))` shared code; Android's only difference is
  `resolveEnginePath()` copying the `.raid` asset to app storage — I/O,
  not scheduling.
- `RaidEngine.pollH`/`noteTotal` are plain C-ABI externs — same symbols
  on every target.

## Phase 6 — benchmarks

`engine/tests/stream_bench.cpp` drives the real `gh_engine_*` path at a
60 Hz cadence and drains fully per frame (consumer-keeps-up case).

### E404C before → after (PC, `stream_bench`)

| Metric | Before | After |
|--------|--------|-------|
| Logical events delivered | 173,354,427 | **173,354,427** (exact) |
| `note_total` all sides | decoded all 58,844 chunks | **0.0 ms** (meta fast path) |
| Peak `evsBuf.size()` | **169,280,832** (~5.4 GB) | **2,467,692** (~80 MB) |
| `evsBuf.capacity()` end | 206,857,504 | 3,587,226 |
| `em` cumulative | 27,785 ms | 25,023 ms |
| `rd` cumulative | 1,823.8 ms | 1,496.9 ms |
| Decode cache | cap 5,592,405, ~82 MB cached | same (bounded LRU) |

Resident native memory is now **O(window) not O(chart)**: ~80 MB event
buffer + ≤48 MB pending + ≤128 MB decode LRU ≈ **<300 MB worst case**,
independent of logical event count.

### Small-chart regression

Quantumphania (59,579 events): all events delivered, `cached=59,579`,
pump/conv ≈ 0 ms — no measurable overhead from compaction (it only fires
past 256 K consumed entries, which small charts never reach).

## Instrumentation

- `gh_engine_cache_stats` → `hits/misses/decodes/bytes/cached/cap`
- `stream_bench` prints `buf/pos/pend/pump/conv/rd/em/st/leaf/lskip/bufcap/cpat`
- `RaidChartStream` traces `playerPend/oppPend/playerSprites/oppSprites`
  + frame p50/p95/p99 every 2 s (`RAID-STREAM`), overridable via
  `RAID_NOTE_CAP`.
