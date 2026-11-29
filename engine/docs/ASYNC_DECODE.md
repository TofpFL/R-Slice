# Phase A — Asynchronous RAID Decoding

Status: proposed. Benchmark data: E404C ("trillion-note") on Windows,
RAID_PROFILE=1 telemetry, Intel reference + Ryzen 5 1400 (4C/8T).

## 1. Measured baseline

Dense section ≈ song t=152s–210s of a ~222s chart:

| metric | value |
|---|---|
| chunk decodes (`misses`) | ~46K, ~99.9% inside the dense section |
| mean decode cost | ~0.63 ms/chunk (`em=` / `decodes`) |
| `em=` cumulative at t=210s | 27.5s (Intel) / 33.5s (Ryzen 1400) |
| `stream=` per 2s window | ~1.3–1.7s (game-thread pump time) |
| `frame=` during density | 13–21ms; f95 ~35–40ms; fmax 100ms |
| pend queues | pinned at 65,536 cap; `jres=0` during saturation |
| LRU cache | `cached` pinned at 5,592,405 events = 128 MiB budget |
| `RAID_DECODES=4` vs `8` | identical within noise |

Chunk sizes are bimodal: the first ~150s is ~54 chunks expanding to
~2.8M events each (cheap: `decodes=54`, `em`≈70ms). The dense section is
~46K small chunks (~hundreds–thousands of events each).

## 2. Root-cause analysis

`Reader::rangeWindow` → `rangeWindowChunk` runs **on the game thread**
inside `pollH`. On a cache miss it calls `decodeChunk` (whole-chunk,
LRU-cached) or `decodeChunkSliced` (window-only, uncached) synchronously.
That is the `stream=` cost.

Prefetch (`ChartStream::prefetch` → `Reader::warmChunksAsync` →
`warmChunk` → `decodeChunk` → `cacheStore`) already runs on worker
threads — but the LRU cannot hold what prefetch produces:

- `memBudget_` = 128 MiB ⇒ `cacheCapEvents_` = 5,592,405 events
  (`sizeof(Event)` = 24 B).
- The pump lookahead is 4 s; prefetch extends ~2–3 s beyond that
  (`kPrefetchMs` clamped by the `fitSec` heuristic, floor 500 ms).
- At ~2.6M physical events/s in the dense section, the prefetch horizon
  covers ~16M+ events ≈ 400 MB — **~3× the cache capacity**.

Consequences, all visible in telemetry:

1. Prefetched chunks are evicted (LRU, event-count bound) before the
   pump's playhead reaches them → the decode work is wasted.
2. The pump still misses → synchronous decode on the game thread →
   `stream=` ~85% of a core during density.
3. `em=` ≈ total `stream=` decode time ⇒ nearly all decode executes on
   the game thread; workers contribute mostly *wasted* decodes.
   Effective per-chunk cost is paid ~twice.

Corollary: `RAID_DECODES` cannot help — the constraint is not worker
throughput but cache residency vs. prefetch distance. Raising worker
count (or SMT contention at 8) only adds contention, consistent with
the observed `judge=` spikes on the Ryzen at `RAID_DECODES=8`.

## 3. Design goals (from spec)

- Bounded asynchronous prefetch; game-thread poll nonblocking.
- Deterministic event ordering; explicit backpressure; no silent drops.
- Seek/rewind/cancel invalidates stale work safely.
- Thread-safe; cache configurable and measurable.
- Do not assume worker count helps — measure concurrency/contention.

## 4. Options considered

### Option A — config-only: raise `RAID_CACHE_MB`

`RAID_CACHE_MB=1024` gives ~44M event slots ≈ 1 GiB — enough for the
~16M-event prefetch window. Zero code. Validates the thrash hypothesis
in one run. Risks: memory on low-end/Android; treats symptom not cause
(the LRU still evicts in LRU order, not consumption order; boundary
re-reads still scan whole chunks). **Run this first as a diagnostic.**

### Option B — clamp prefetch distance to cache capacity

Make `prefetch()` request only as far ahead as the LRU can retain
(strictly: `(cap − in-flight window) / evPerSec`), and drop the 500 ms
floor when density is extreme. Cheap, but the pump's own 4 s lookahead
already exceeds the 128 MiB budget at peak density — the LRU would still
thrash on the *consumption* side. Partial fix only.

### Option C — ordered decoded-chunk ready queue (recommended)

Replace "LRU hoping prefetch stays warm" with an explicit pipeline for
the sequential-access case that dominates playback:

```
 workers:  chunk index queue (in order) → decodeChunk → ready map
 game:     pump() consumes ready chunks in index order → window filter
           → evsBuf; LRU remains only for seek-back/re-read
```

- Decode requests are chunk-granular and **ordered**; results land in a
  bounded ready map keyed by chunk index (byte-budgeted, e.g. reuse
  `memBudget_`).
- `pump()` for chunk *i*: ready → consume; in-flight → bounded wait
  (yield up to ~2–4 ms) then **synchronous decode fallback** (dedup via
  in-flight set so work is never duplicated); neither → submit decode
  request + synchronous fallback. Ordering is preserved because chunks
  are consumed strictly in index order and a missing chunk blocks only
  itself.
- Backpressure: submission stops when `readyBytes + inFlightBytes`
  exceeds budget; `prefetch()` becomes "ensure decoded through time T"
  rather than fire-and-forget warming.
- Seek/rewind: generation counter; on seek, bump generation, clear
  ready map and pending requests. In-flight decodes check generation
  before publishing (stale results discarded, never consumed).
- Oversized chunks (early-section 2.8M-event monsters): bypass the ready
  queue — they already work via whole-chunk decode+cache; keep them on
  the existing path. Queue only chunks whose `expanded` fits a per-slot
  cap (e.g. ≤ 256K events).
- LRU stays for backwards seeks and re-reads; its budget can be reduced
  since the ready queue carries the forward stream.

Risks: queue starvation if workers fall behind (mitigated by bounded
wait + sync fallback — worst case degrades to today's behavior, never
worse); memory fragmentation from many small vectors (mitigate: reuse
buffers via a pool or accept vector move semantics — decode already
produces one vector per chunk); doubled decode if a chunk is both
queued and sync-fallen-back (prevented by in-flight dedup).

### Option D — decode directly into flat primitive buffers

Skip `Event` vector → `convert()` → `pending` copies by emitting
`GhGameplayEvent`-shaped records during decode. Attacks copy overhead,
not decode latency; orthogonal, better suited to Phase B/C. Defer.

## 5. Phased implementation plan

1. **A0 (diagnostic, no code):** `RAID_CACHE_MB=1024` + `RAID_DECODES=4`
   run on E404C. If `stream=` collapses → thrash confirmed; informs
   whether Option C must also fix capacity or just ordering.
2. **A1 (telemetry):** counters for in-flight decodes, ready-queue depth
   (bytes/events), pump-miss reason (not-ready / not-queued / oversized),
   worker busy time vs wall time, sync-fallback count. Expose via
   `gh_engine_cache_stats`. — **DONE**: `dec=` (decode semaphore slots
   in use) and `pf=` (outstanding prefetch batches) added to the
   cache-stats line.
3. **A2 (implemented — Option B first):** prefetch horizon is now
   anchored at `fedUs` (the real consumption frontier, ~1 s ahead of
   the playhead due to the 2M-event backlog cap — NOT the 4 s
   lookahead) and sized by the **instantaneous** feed rate
   (ΔfedEvents/ΔfedUs between prefetch calls), clamped to
   `cap/2 / evPerSec` with a 250 ms floor. Previously the horizon was
   `now+4s+pm` ≈ 6 s ahead ≈ ~16M events ≈ 3× the 128 MiB LRU — every
   prefetched chunk was evicted before use. `RAID_PREFETCH=0` disables
   prefetch for A/B; `prefetchFuts_` capped at 256 batches for
   backpressure. Same math applied to `PlaybackFeed::advance`.
   Option C (ordered ready queue) remains the fallback if pump misses
   persist after this lands.
4. **A3 (tuning):** ready-queue byte budget, per-slot event cap,
   bounded-wait budget — measure, don't guess.

## 6. Correctness invariants

- Events consumed strictly in chunk-index order ⇒ identical ordering to
  `rangeWindow` today.
- `indices` (global expanded indices) computed from `firstEvent` base —
  unchanged.
- Trailer validation (`declared == produced == expanded`) stays inside
  decode; a failed decode never enters the ready map.
- Sync fallback uses the same `decodeChunk`/`decodeChunkSliced` code —
  identical output, just on the calling thread.
- `fedstk` must remain 11,177,318,796,909 on E404C (verified baseline).

## 7. Benchmark plan (Phase D harness)

Same chart, same machine, `RAID_PROFILE=1`, 3 runs each:
baseline / A only / A+B / A+B with `RAID_CACHE_MB` sweep.
Track: `em=`, `rd=`, `stream=`, `frame=` p50/p95/p99 (f50/f95/f99/fmax),
`jres`, pend depths, `misses` vs `decodes` (dedup check: decodes should
not exceed unique chunks needed), peak memory (cache + ready + buffers).
