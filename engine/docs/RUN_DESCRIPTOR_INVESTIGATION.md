# Phase C Pre-Implementation Investigation — Run Descriptor ABI

Status: **investigation complete** — resolves the five open questions from
`RUN_DESCRIPTOR_ABI.md` §9. No production ABI, judging, rendering, or chart
serialization changes were made. Probe: `engine/tests/coverage_probe.cpp`
(public `gh_engine_*` ABI only, temporary).

## Q1 — Judge per-note dependencies (P0)

### Call graph

```
Strumline.updateNotes (per frame, per side)
  -> RaidEngine.pendExpire          [expired band -> judge.addExpired]
  -> drain loop -> RaidNoteJudge.addRaw(time,data,stack,uid)  [live records]
RaidNoteJudge.tick(songPosition,isControlled)  [PlayState.processNotes]
  -> flushExpired -> raidJudgeRun(stackSum,nEvents,...)       [aggregate]
  -> batchResolve -> per due record -> run aggregation
       -> flushRun -> PlayState.raidJudgeRun(time,dir,data,stackSum,nEvents,uid)
PlayState.raidJudgeRun  [PlayState.hx:3861]
  -> jrev: ONE NoteScriptEvent(NOTE_MISS) or HitNoteScriptEvent per run,
     probe NoteSprite carrying SongNoteData(time,data,stack=min(stackSum,2e9),raidUid=uid);
     bounded by raidEventBudget=JUDGE_EVENTS_PER_TICK=256/frame; eventCanceled cancels whole run
  -> jrfx: tallies/score/health/vocals/playConfirm (see below)
Human input path (controlled side only):
  PlayState.processInputQueue -> RaidNoteJudge.getPendingMayHit(pos)
    -> materialize(i) -> NoteSprite -> vanilla sprite judgement (hitNote/applyScore)
```

### Dependency map — what actually needs per-note identity

| Operation | Needs per-note? | Evidence |
|---|---|---|
| Tallies (`missed/sick/good/bad/shit`) | No — `+= stackSum`, linear | PlayState.hx:3919 |
| Score (`songScore`) | No — `missScore * stackSum` | :3922 |
| Combo | No — miss sets 0, auto doesn't touch; `+= stack` linear | :3921, :3976 |
| Accuracy/maxCombo | No — linear in stack | :3976-3977 |
| Health (miss) | **Semi** — `for k in 0...nEvents: health += healthChange` is O(nEvents) per run, value constant per run | :3923-3924 |
| playerNotesHit/opponentNotesHit | No — `+= stackSum` | :3936-3937 |
| Script events (HitNote/NoteScriptEvent) | Representative only — one per run, probe sprite with first-of-run `time/dir/data/uid`, aggregated `stack` | :3868-3913 |
| `eventCanceled` | Cancels whole run (documented approximation) | :3900, :3910 |
| `onNoteIncoming` | Not fired for batch-resolved records (documented) | JUDGE_BATCH.md |
| Human hit selection | **Yes** — `getPendingMayHit` returns record indices; input materializes ONE specific record | RaidNoteJudge.hx:311 |
| Sprite-owned records (holds, kinds, compareMode) | Yes — sprite loops own outcome; force run boundaries | :419-425 |
| GL kill-tracking uids | Yes per visual note — separate path (Q5) | RaidGLNotes.hx:46-47 |

### Findings

1. **The aggregate judge already exists and is production-proven** —
   `raidJudgeRun` was built for exactly this (JUDGE_BATCH.md, Phase B).
   Its contract `(time, dir, data, stackSum, nEvents, uid)` maps directly
   onto descriptor groups: a BLOCK group or RUN span becomes ONE call with
   `stackSum = arithmeticSeries(...)`, `nEvents = physical count`,
   `uid = uid0` (first-of-run, same convention as today's runUid).
2. **Stack-linear tallies are bit-exact** — Float accumulators exact to
   2^53; `stackSum` per call bounded by ~cap×65535 « 2^53.
3. **Health is the one O(n) leftover** — `nEvents` loop of `health += c`.
   At descriptor scale nEvents can be ~10^3–10^6 per run; the loop is
   ~1–2 ns/iter so even 5M events/s costs ~10 ms/s — acceptable, but it is
   the only remaining per-note-scaled operation. `health += c*nEvents` is
   NOT bit-identical (repeated-add vs multiply rounding); keep the loop or
   gate the multiply behind a proven-equal fast path. **Not a blocker.**
4. **Script semantics**: scripts already see representative (first-of-run)
   values in batch mode — a documented, accepted approximation. Descriptors
   do not make this worse; they make runs *larger*, so the representative
   is less local. `RAID_JUDGE_STRICT=1` preserves per-note reference.
5. **The only true per-note dependency is the controlled side's live
   window** — notes the human can actually hit must exist as addressable
   records (`getPendingMayHit` → `materialize` → sprite path). Auto sides
   (opponent, botplay player) never need it.

### Recommendation: **hybrid aggregate judging with selective expansion**

- Expired band + auto sides + controlled-side misses past the window:
  **descriptor-native** — feed `raidJudgeRun` directly, zero expansion.
- Controlled side inside `[songPosition − HIT_WINDOW_MS, songPosition +
  HIT_WINDOW_MS]` (the may-hit window, ~320 ms of song): expand
  descriptors to judge records **incrementally** — the judge already has
  `scanCursor`/due-window machinery; expansion can be budgeted like
  `MAX_MATERIALIZE_PER_TICK`. At 5M notes/s this window holds ~1.7M notes
  worst-case — heavy but bounded, and only for the side a human controls.
  On charts this dense, human play is degenerate anyway (botplay path
  already aggregates); the expansion path preserves correctness for
  hittable densities.
- Alternative considered — full live-window expansion — rejected: it
  reintroduces per-note cost proportional to renderDistance (~1.6 s ≈
  8.5M notes), the exact thing descriptors eliminate.

## Q2 — Stack semantics (P0)

`stack` is a **u16 field in the chart format**: validated `v <= 0xFFFF`,
`0 → 1` clamp (raid.cpp:411-413, 950-952), stored `uint16_t`, propagated
to `Event.stack` (:1090). `stack=65535` is a legitimate max value, not a
sentinel.

| Consumer | stack role | Per-note or aggregate? |
|---|---|---|
| `uniqNotes`/`note_total`/`stacksums` | multiplicity weight (`+= e.stack ?: 1`) | aggregate by design (:2225, :2662, :2933) |
| Judge tallies/combo/score | `stackSum` linear | aggregate-safe |
| `playerNotesHit`/`opponentNotesHit` | `+= stackSum` | aggregate-safe |
| Health | `nEvents` (physical count), NOT stack | per-record count only |
| Probe sprite `noteData.stack` | `min(stackSum, 2e9)` for scripts | representative |
| uid / identity | independent field (global event index) | unaffected |
| Timing / ordering | `timeMs` only; stack plays no role | unaffected |
| Sprite visuals | not rendered (no stack display in NoteSprite path) | n/a |
| Script dispatch | sees aggregate stack on probe | representative (documented) |

**Verdict: stack is pure multiplicity.** It weights scoring/tallies/reporting
but never identity, timing, ordering, or visuals. Arithmetic-series
aggregation (`stack0 + i·step`) reproduces sums exactly in Float64
(max |stack| 65535, count « 2^53). Per-note stack *values* are only visible
to scripts through the aggregate probe — identical exposure to today's
batch mode. Strict mode retains per-note reference. **No correctness risk.**

## Q3 — Descriptor coverage probe (P0)

Probe: `engine/tests/coverage_probe.cpp` — streams the real emitted pend
flow per side via `gh_engine_poll_notes`/`pend_data`/`pend_consume`,
classifies each record BLOCK-eligible (same-timestamp span, all
(data,lengthMs) groups arithmetic in stack+uid) or RUN-eligible (≥4
consecutive, constant dt, uniform data/length, arithmetic stack+uid).

Results: **(filled after probe run — see §Results below)**

## Q4 — Cap units (P1)

| Variable | Unit today | Site | Consumer | Overflow behavior |
|---|---|---|---|---|
| `notePendCap()` / `RAID_NOTE_CAP` | **physical 5-double records** per side | engine_abi.cpp:415 (env, default 131072, hard clamp 1<<20) | pump room calc (:251), RaidChartStream `capped` (:147), JSON path (:664) | emit stalls (backpressure), nothing dropped |
| `kMaxBufferedEvents` = 2<<20 | physical records (backlog budget) | :46, `maxBuffered` :114 | slice-loop guard (:237,:302) | pump pauses |
| `kMaxPendingEvents` = 1<<20 | physical pendingNotes records | :50 | non-hot path room (:300) | same |
| `kCompactThreshold` = 1<<18 | elements (doubles×stride) | :55 | prefix compaction (:407,:455,:725,:778) | memory reclaim trigger |
| `cachedEventCapacity`/`memBudget` | decoded `Event` structs / bytes | raid.cpp Impl | chunk LRU | prefetch lead shrinks |
| `MAX_MATERIALIZE_PER_TICK` = 512 | sprites/tick | RaidNoteJudge.hx:64 | legacy/strict path | deferred resolution |
| `JUDGE_EVENTS_PER_TICK` = 256 | script events/frame | PlayState.hx:3834 | `raidEventBudget` | dispatch throttled |
| `GROUP_COMPACT_THRESHOLD` = 768 | sprites per group | Strumline.hx:59 | sprite pool compaction | memory |
| Haxe `noteCap` = 131072 | mirrors engine (physical records) | RaidChartStream.hx:60-70 | `capped` check | feed pause |

**Ambiguity**: "noteCap"/"note" counts *physical emitted records*, not
logical (stack-weighted) notes — at stack=65535 one record ≈ 65k logical
notes. `events`/`notes`/`records` are used interchangeably across the ABI.

**Recommendation**: two explicit budgets —
- `pendElementCap`: bounds queue *elements* (memory) per side.
- `pendLogicalCap`: bounds stack-weighted logical notes in flight per side
  (delivery debt / judge backlog). Default preserves today's effective
  behavior; descriptor emit must check logical budget per group and split
  at boundaries (spec §7 already requires this).

## Q5 — OpenGL notes path (P2, out of scope)

`RaidGLNotes.addNoteRaw(time, data, sprite, uid)` ingests per-note records
into instanced draw batches; `uids[]` gives stable identity for
kill-tracking (`noteKilled`). Descriptor delivery would need either
per-note expansion GPU-side (instance generation from descriptors — the
Level-1/Level-2 GPU work explicitly deferred) or CPU expansion at drain.
**Visual density at ~5M notes/s is unsolved regardless of the pend ABI** —
instance count scales with notes, not records. Documented as a separate
workstream; the ABI spec already routes `lengthMs>0`/sprite-path groups
through literal expansion, keeping GL semantics intact for covered-today
content.

## Correctness requirements (defined, not yet run)

1. **Ledger reconciliation**: `delivered_logical + expired_logical =
   emitted_logical` per side per window — physical AND stack-weighted.
2. **Strict-vs-hybrid tally equality**: full E404C, `RAID_JUDGE_STRICT=1`
   (format 1) vs hybrid — identical score/health/combo/miss/opponent
   totals; health compared with FP-tolerance note (repeated-add order is
   preserved by keeping the nEvents loop).
3. **Seek determinism**: seek into dense section → 10 s tallies match
   uninterrupted reference.
4. **Literal-fallback hashing**: sections failing preconditions emit
   byte-identical format-1 streams.
5. **Stack multiplicity**: arithmetic-series sums vs per-note sums on
   boundary stacks (1, 2, 65535, mixed steps).
6. **Judgment ordering**: runs flush in time order; sprite-owned records
   force boundaries — verify no reordering vs strict.
7. **Script-dispatch compatibility**: `jrev`/`jrfx` event counts and
   representative-field sanity vs strict run.

## Benchmark methodology

Run matrix preserved: E404C dense window t≈168–206 s, 1 GB cache,
botplay, hydratasker; A/B format 1 vs format 2 same build; regression
charts (fraudulent, quantum, raidstress, watermelon).

Report per 2 s window AND frame-ring percentiles: frame EMA, **P50, P95,
P99, P99.9, max**; missed-deadline count (frames >16.6 ms); CPU by stage
(`stream/sdrain/jresolve/jrun/jrev/jrfx/jcompact/notes/strum/glnotes/
input`); emit/delivery/expiration rates; queue depth; `fed-now`; memory.
Success = frame EMA ≤5 ms, P99 ≤20 ms, `fed-now ≥ −50 ms`, expire <10%,
zero correctness-gate failures — **never** avg-FPS or ev/s alone.

## Go / No-Go

### **CONDITIONAL GO**

The architecture is justified — dense sections are *more* compressible than
estimated (uid-perfect, stack ~95% constant), and Phase B proved aggregate
judging is correct. But the v1 grammar's arithmetic-only precondition
measures **0% coverage** on the section that matters, so implementation
cannot start against the current spec.

**Blockers to resolve before GO:**

1. **Stack-representation extension** — add `STACK_CONST`/`STACK_EXC`
   modes (above). Re-run `coverage_probe` with relaxed rules; require
   ≥80% on dense windows before proceeding.
2. **Variant-stack semantics audit** — determine what the ~4.5% variant
   stacks encode (per-voice weight? note type?). If they affect scoring
   beyond multiplicity, the exception list must preserve per-position
   values exactly (it does — literal stack per exception) and script
   probes must see the same aggregate approximation as today.
3. **Judge expansion budget** — confirm the controlled-side may-hit window
   (±160 ms ≈ up to ~1.7M notes at peak density) can be expanded
   incrementally within frame budget, or document that descriptor-native
   judging applies to auto sides + expired/miss paths only, with literal
   expansion retained for the live controlled window.

**Non-blockers (resolved):** judge aggregate path exists and is
production-proven (Q1); stack is pure multiplicity (Q2); cap units get an
explicit two-budget convention (Q4); GL path is a separate deferred
workstream (Q5).

### Coverage probe results — STRICT arithmetic rules

Probe: `engine/tests/coverage_probe.cpp` (streams the real pend flow via
`gh_engine_poll_notes`/`pend_data`/`pend_consume`, per side, 10 s buckets;
BLOCK = same-timestamp span, all (data,len) groups arithmetic in stack+uid;
RUN = ≥4 consecutive, constant dt, uniform data/len, arithmetic stack+uid).

E404C full-song run (86.7M records/side):

| Section | block% | run% | union% | literal% |
|---|---|---|---|---|
| Sparse (t≈30–150 s) | 0–99% (varies by phrase) | 0–16% | 4–99% | remainder |
| **Dense (t≈160–200 s, ~86M records)** | **0.0%** | **0.0%** | **0.0%** | **100.0%** |

Strict arithmetic coverage in the dense window = **0% — the ≥80% gate FAILS
for the v1 grammar as specified.** Both `failStk` and `failUid` ≈ total:
every group contains at least one non-arithmetic element.

### Why it fails — the actual dense-block structure (`dump_dense.cpp` @ t=169 s)

```
t=169000.0000 d=4 len=0 st=65535 uid=4824975 … uid=4824995   (21×)
t=169000.0000 d=4 len=0 st=57762  uid=4824996               (1× exception)
t=169000.0000 d=5 len=0 st=65535 uid=4824997 … uid=4825017   (21×)
t=169000.0000 d=5 len=0 st=40465  uid=4825018               (1× exception)
t=169000.0000 d=6 len=0 st=65535 uid=4825019 …               (22× …)
```

Per (timestamp × lane) the emitted stream is **~22 records: uid strictly
+1 consecutive, stack = 65535 for ~95%, with ONE variant stack at a
regular position (~every 22nd record)**. The variant breaks the arithmetic
stack check → the entire group falls back to literal. UID arithmetic is
perfect; only the stack series is non-arithmetic, and only at ~4.5% of
positions.

### Revised eligibility rules (required grammar extension)

BLOCK gains a **stack representation** field with three modes:
- `STACK_CONST` — all records stack = S (covers ~95% of dense records).
- `STACK_ARITH` — arithmetic series (today's rule; covers stream/jack runs).
- `STACK_EXC` — const/arithmetic base + sparse exception list
  `[(indexDelta, stack), …]` — covers the observed ~1-in-22 pattern at
  ~1 entry per 22 records (still ~20× element compression).

With `STACK_EXC`, projected dense coverage ≈ **~100%** (uid arithmetic is
exact; exceptions are sparse and regular). This must be re-verified by
re-running the probe with the relaxed rule before implementation — the
variant positions/stacks may encode per-voice data that needs the same
representative-treatment audit as Q1 script fields.

Sparse sections already show 40–99% coverage under strict rules — the
extension only helps; literals remain the fallback.
