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

### **CONDITIONAL GO** (blocker #1 resolved; three remain)

v2 probe: **100% dense coverage, ~10× element compression** — the grammar
now expresses the actual data. Architecture remains justified.

**Remaining blockers:**

1. ~~Stack-representation extension~~ **RESOLVED** — CONST/ARITH/EXC +
   uid piecewise-segments measured at 100%/99.9% coverage.
2. **Variant-stack + uid-jump semantics audit** — the ~2% exception stacks
   and +67 uid jumps must be proven to carry no hidden per-note semantics
   (scripts see representative values only; uid feeds sprite identity /
   GL kill-tracking — decoder must reproduce both exactly).
3. **Budgeted live-window expansion** — *effectively resolved*: decode
   benchmark shows ~5 ns/note expansion (200M notes/s, ~40× headroom over
   emit rate). Remaining work is plumbing (incremental expansion budget
   inside the judge's existing scanCursor machinery), not feasibility.
   Confirm during implementation, not a pre-implementation blocker.
4. ~~Memory/decode benchmark~~ **RESOLVED** — `desc_bench.cpp` results
   below.

### Memory & decode-cost benchmark (`desc_bench.cpp`, E404C full song)

Simulated conservative layout (all-f64 fields): span hdr 12B + ~24B/group
+ 16B/stack-exception + 12B/uid-segment.

| Metric | Literal | Descriptor |
|---|---|---|
| Coverage | — | 99.9% of records |
| Bytes/note | 40.0 | **2.21** |
| Total (86.6M notes/side) | 3306 MB | **182.7 MB (18.1×)** |
| decodeExpand (worst case → 5-dbl records) | — | **~5.0 ns/note ≈ 200M notes/s** |
| decodeAggregate (no expansion, per-group judge run) | — | ~48 ns/group ≈ 1.1 ns/note |

Implications:

- **Memory**: pend cap in *elements* now bounds ~18× more logical notes —
  the `pendLogicalCap` budget becomes the real constraint, exactly the
  Q4 two-budget split.
- **Worst-case expansion is cheap**: even expanding EVERY covered note
  costs ~5 ns/note — at 5.35M notes/s that's ~27 ms/s CPU, ~40× headroom
  vs the emit path that caused the original problem. The ±160 ms
  live-window expansion (blocker #3) is bounded to ~8.5 ms worst-case
  one-time, trivially incremental per frame. **Blocker #3 effectively
  resolved by this number** — expansion is not the risk; per-note
  *queue/judge* bookkeeping was, and descriptors remove it.
- **Aggregate path is ~free**: 21M groups/s — expired/auto judging adds
  negligible CPU vs today's per-record expire scan.
- Caveat: `decodeExpand` sim models CONST/ARITH fills; EXC-mode per-note
  exception lookups add a branch (~+1–2 ns/note est.) — still ≥20×
  headroom. Wire format should use typed fields (u32/u16) for another
  ~2× memory win over this all-f64 estimate.

**Non-blockers (resolved):** judge aggregate path exists and is
production-proven (Q1); stack is pure multiplicity (Q2); cap units get an
explicit two-budget convention (Q4); GL path is a separate deferred
workstream (Q5).

### Coverage probe results — v2 grammar (CONST/ARITH/EXC stack + uid segments)

Probe v2 (`coverage_probe.cpp`): stack modes {CONST, ARITH, CONST+≤1/8
sparse exceptions}; uid modeled as **piecewise-arithmetic segments**
(greedy, ≤8 segments/group — dense groups show ~1 index jump per ~44
records from interleaved non-playable events).

E404C full song, per side (86.7M records each):

| Section | blk% | uni% | lit% | enc slots/note |
|---|---|---|---|---|
| Sparse (t≈30–150 s) | 4–99% | 4–99% | remainder | ~10–16 (small groups) |
| **Dense (t≈160–200 s)** | **100.0%** | **100.0%** | **0.0%** | **0.477** |
| **TOTAL** | 99.9% | **99.9%** | 0.1% | **0.491 vs literal 5.0 → ~10×** |

**Blocker #1 CLEARED.** Dense coverage = 100% (gate was 80%); encoded
elements per note ≈ 0.49 vs 5.0 literal — a ~10× pend-memory and
emit-work reduction even before descriptor-level batching across
timestamps. `exc/n = 0.295` — exceptions+uid-segments stay sparse.

### Why v1 failed — the actual dense-block structure (`dump_groups.cpp` @ t=169 s)

```
4 groups/timestamp (lanes 4–7), 44 records each:
  uid deltas: 1×42, then 67×1   — two arithmetic runs, one index jump
  stack:      65535×43, variant×1 — const + one exception
```

Per (timestamp × lane): ~44 records, uid piecewise-arithmetic with a
single +67 jump (skipped global indices = other-side/non-playable
events), stack constant with ~1 variant. v1's single-arithmetic-fit
requirement rejected every group; v2's segment/exception models cover
all of it.

### ABI grammar implications (revised)

- Per (data,lengthMs) group inside a BLOCK: `stackMode ∈
  {CONST, ARITH, EXC}`, `uidSegs[]` piecewise-arithmetic breakpoints,
  stack exception list `(indexDelta, stack)`.
- Decoder expansion must reproduce uid jumps EXACTLY (they encode real
  global event indices consumed by sprite identity / GL kill-tracking).
- `enc/n ≈ 0.49` is slots/double-count estimate — actual ABI should use
  compact typed fields (u32/u16) for another ~2× on wire/memory.
