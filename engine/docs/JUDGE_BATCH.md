# RaidNoteJudge — Batch SoA Resolution Architecture

Status: **Phase A implemented** (`RaidNoteJudge.batchResolve` +
`PlayState.raidJudgeRun`, `RAID_JUDGE_STRICT=1` escape hatch).
Benchmark harness: `engine/tests/judge_bench.cpp`
(`g++ -O2 -o judge_bench judge_bench.cpp`).

## 1. Problem statement

`RaidNoteJudge.tick()` resolves judge-eligible streamed notes by
materializing a `NoteSprite` per record, capped at
`MAX_MATERIALIZE_PER_TICK = 512` per tick per strumline (~30K/s at 60 fps).
Records that age past the scroll-off window (`travelMs()`) before
materializing are retired by `compact()` **without ever being judged** —
`songPosition - travel` retirement does not distinguish "sprite judged"
from "never materialized". `scanCursor` is then clamped to `head`, so the
dead backlog is skipped permanently.

Observed on E404C (~1.3M events/s peak, 173M events / 11.17T stacked notes):
a burst of sprites, then silence for the remainder of the dense section.

## 2. Benchmark results

`judge_bench` simulates the record lifecycle (SoA `times`/`stacks`,
monotonic cursors, travel-window retirement, 60 fps frames) at uniform
due-rates. Cost model (ns): scan 4, materialize 1500, batch-resolve 6,
aggregate-apply 200/run, compact 2/record — conservative estimates;
`MAT_NS` dominates legacy and is the real-world sprite+alloc+dispatch cost.

| due-rate | legacy resolved | legacy lost | batch resolved | batch lost | CPU legacy | CPU batch |
|---|---|---|---|---|---|---|
| 30K/s  | 100% | 0      | 100% | 0 | 45 ms/song-s | 37 ms/song-s |
| 300K/s | 10%  | 1.49M  | 100% | 0 | 47 | 40 |
| 1.3M/s | 2.4% | 7.46M  | 100% | 0 | 48 | 51 |
| 3M/s   | 1%   | 17.6M  | 100% | 0 | 50 | 70 |

- Legacy resolves a **flat ~307K notes total** (512 × 600 frames) regardless
  of workload — the cap is a throughput ceiling, not a pacing guard.
- Batch resolution costs ~10 ns/record (compare + accumulate, auto-
  vectorizable shape) → 1.3M/s ≈ **0.8 ms/frame**, 3M/s ≈ 1.2 ms/frame.
- Batch also fixes the memory wall: resolved records retire immediately
  (no sprite to track), so live records ≈ not-yet-due window only, bounded
  by the existing `RAID_NOTE_CAP` feed backpressure — legacy accumulates
  `rate × travel(4s)` unresolved records (~5M+ per strumline at 1.3M/s).

## 3. Architecture

### 3.1 Core split: resolution vs. materialization

Today these are fused: a record is "resolved" only by becoming a sprite.
Decouple them:

```
raidPend* primitives ──drain──> judge records (SoA, no objects)
                                     │
                    ┌────────────────┴─────────────────┐
                    │ resolveCursor (monotonic)         │
                    │ classify + accumulate, no allocs  │
                    └────────────────┬─────────────────┘
                                     │
              ┌──────────────────────┼───────────────────────┐
              │ resolved outcomes    │ cosmetic materialize   │
              │ (aggregated apply)   │ (budgeted, visual only)│
              └──────────────────────┴───────────────────────┘
```

- **Resolution** is pure SoA: `times[]` already sorted; a monotonic
  `resolveCursor` scans each record once, O(1) work per record, no
  allocation. Due-ness is a single compare per record.
- **Materialization** becomes a *cosmetic* concern: sprites are spawned
  only for notes that need them (see 3.4) under a separate frame budget.
  Resolution never waits on it.

### 3.2 Outcome classification (per strumline, per tick)

`isControlled` is fixed per strumline per tick, so classification is a
single branch, not per-record logic:

| record state | side | outcome |
|---|---|---|
| `t <= pos` (auto) / `t + W < pos` (controlled) | any | **due** |
| `pos - W <= t <= pos + W`, controlled | player | **pending-input** (unchanged: `getPendingMayHit` + on-demand `materialize`) |
| else | any | not yet due |

Due records resolve deterministically:

- **Auto side** (`isControlled=false`: opponent always, player in
  botplay): outcome is always **hit at t**. Aggregate `Σstack` per
  contiguous run → one batched effect application.
- **Controlled side** past window: outcome is always **miss**. Aggregate
  `Σstack` per run → one batched miss application
  (`tallies.missed += Σstack`, `combo = 0`,
  `songScore += missScore × Σstack`, health applied `nEvents` times —
  vanilla applies it once per sprite, i.e. once per record, so the
  sequential `health += healthChange` loop is bit-identical when
  scripts do not modify `healthChange`).

Contiguous-run boundaries: split aggregates when `Δt > 1 ms` or direction
changes, preserving ordering and giving script-event sampling natural
boundaries (3.5).

### 3.3 What "apply" means without a sprite

The per-note effects that must survive, mapped to batch equivalents:

| Effect | Per-note today | Batch equivalent |
|---|---|---|
| `playerNotesHit`/`opponentNotesHit` += stack | `Strumline.hitNote` | `+= runStack` — exact |
| `Highscore.tallies.*` (sick/good/bad/missed/combo/maxCombo/totalNotesHit) | `applyScore` | `applyScore` once per run with `stack = runStack` — tallies are linear in stack, **bit-identical sums** |
| `songScore` | `+= score × stack` | `+= score × runStack` — identical |
| health | per-note `healthChange` (once per sprite) | `health += healthChange` × `nEvents` per run — identical sequence when scripts don't mutate the event |
| popups/combo meter | per-note | throttled to run boundaries (visual only) |
| `HitNoteScriptEvent`/`NoteScriptEvent` | per-note, carries `NoteSprite` | **cannot** fire per-note at this rate — see 3.5 |
| character sing anims, note splashes, strum confirms | per-note via sprite | cosmetic budget (3.4) |
| GL note visuals | `RaidGLNotes` SoA path | **unchanged** — already sprite-less |

### 3.4 Materialization policy (what still gets sprites)

Sprites are required only where gameplay semantics touch them:

1. **Controlled-side records inside the hit window** — already lazy via
   `getPendingMayHit`/`materialize(pidx)` on key press. Unchanged.
2. **Hold/sustain notes** (`lengthMs > 0`) — need `holdNoteSprite`
   mechanics; stay on the sprite path at drain time (phase-1 scope;
   density audit of holds is follow-up work — if E404C is tap-dominated
   this is a non-issue).
3. **Compare mode** (`RAID_JUDGE_COMPARE=1`) — keeps full sprite path for
   verification.
4. **Cosmetic auto-hit sprites** — optional, budgeted (e.g. 512/frame),
   drawn from recently-resolved records for strum/anim feedback. Never
   blocks resolution; dropping them loses only animation.

Everything else — the overwhelming majority at density — resolves
sprite-free. `RaidGLNotes` continues rendering the note visuals exactly
as today (the "garble" stays identical; it is already a batched SoA
draw).

### 3.5 Script events and gameplay callbacks

`HitNoteScriptEvent`/`NoteScriptEvent` carry a `NoteSprite` and fire
per-note today. At 1.3M notes/sec no implementation can dispatch 1.3M
script events/frame-budget — this is a physical limit, not a choice.
Proposal:

- Dispatch **one representative event per resolved run** (first record's
  direction/time, aggregate stack in a new optional field), capped per
  frame. Mods reading per-note events see a correct *sequence* at bounded
  rate; mods needing every note at extreme density were already impossible.
- `RAID_JUDGE_STRICT=1` env flag restores per-note sprite resolution
  (today's behavior) for debugging/small charts.

This is the one place semantics are *approximated* rather than identical —
flagged explicitly because the alternative (never resolving) is worse.

### 3.6 Cursor and compaction design

- `resolveCursor`: monotonic, advances over resolved records only;
  backward seek resets it (existing `reset()`/`lastTickPos` pattern).
- `retireCursor` (`head`): unchanged head-chase, but retirement condition
  simplifies — a record retires when resolved OR past-travel, whichever
  first. Resolved records no longer wait for sprite judgement, so the
  live set is `rate × (horizon + hitWindow)`, not `rate × travel`.
- Splice compaction: keep the 32K amortized policy; add incremental
  shrink so `datas[]` doesn't hold nulls for resolved records (resolved
  entries can be nulled in place during the resolve pass — free).
- `getPendingMayHit`: unchanged (controlled-side only, bounded by hit
  window density — worst case ~rate × 90 ms, small).

### 3.7 SIMD / native / parallel notes

- The resolve pass is `times[i] <= threshold` + accumulate — trivially
  vectorizable, but at ~10 ns/record the Haxe→C++ codegen already costs
  ~0.8 ms/frame at 1.3M/s. **Native acceleration is not needed for
  correctness of this fix**; revisit only if profiling shows the scan
  itself hot (>4 ms/frame ⇒ >400M records/s sustained, far beyond format
  limits: 173M events total).
- Parallel preprocessing: decode/prefetch already runs on worker threads.
  Judge *mutation* must stay on the game thread (tallies/UI), but
  classification of future windows could be speculatively parallelized —
  unnecessary at measured costs; documented as available headroom.
- Pattern-aware batching: contiguous-run aggregation already exploits
  temporal uniformity. A `(dir, stack)` run-length pre-pass could enlarge
  runs for script sampling — marginal gain, phase 3.

## 4. Correctness mapping vs. requirements

| Requirement | How it's preserved |
|---|---|
| Deterministic ordering | resolveCursor is monotonic over time-sorted records; aggregates are sums (commutative); run boundaries deterministic |
| Human hit-window semantics | pending-input path untouched — `getPendingMayHit`, on-demand `materialize`, `goodNoteHit` all identical |
| Scoring/accuracy/combo/health/stack | tallies & score are linear in stack with Float accumulators (exact to 2^53) → run aggregates are **bit-identical**; health applied once per record in vanilla order |
| Script callbacks/gameplay events | representative-per-run dispatch + `RAID_JUDGE_STRICT` escape hatch — **the one approximated area**, bounded and flagged |
| Never silently discard | resolution is total — every due record resolves or stays pending; `lost` becomes structurally impossible (no materialize gate on resolution) |
| Seek/replay determinism | cursor reset on seek; aggregates recomputed identically |
| Bounded memory | resolved records retire immediately; live set bounded by feed backpressure (`RAID_NOTE_CAP`) × horizon |

## 5. Known adjacent bottleneck (not fixed here)

`RAID-STREAM` profiles show `stream=` (native pump/convert) consuming
1–2 s per report window and `glnotes=` spiking to ~1.3 s during dense
sections — the **feed/decode path saturates independently of the judge**.
Judge batch resolution removes the judgement ceiling; sustained
1.3M events/s end-to-end additionally needs the stream-side work
(slice decode cost, conversion batching) — tracked separately. The judge
fix is still required: even a perfect feed hits the 512-sprite wall.

## 6. Rollout plan

1. **Phase A (implemented)**: `batchResolve` SoA pass +
   `PlayState.raidJudgeRun` aggregated outcomes + `RAID_JUDGE_STRICT=1`
   per-note fallback. Tap notes only; holds/compare/human-hit-window
   paths unchanged. `RAID_JUDGE_EVENTS` (default 256) caps script-event
   dispatch per frame across both strumlines.
2. **Phase B**: in-game benchmark on E404C (`RAID_PROFILE=1`) —
   before/after `jscan`/`jres`/`jmat` counters, backlog (`pend`),
   frame percentiles; tune `RUN_GAP_MS` / event budget.
3. **Phase C**: hold-note batch path if density audit shows holds matter;
   native scan offload only if Phase B profiling demands it.
4. **Phase D**: stream-side decode/convert batching (separate workstream).
