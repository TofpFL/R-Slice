# Run-Descriptor Pend ABI — Design Specification (v2)

Status: **design proposal — not implemented**. Requires review before any
runtime change. Evidence base: `DENSE_FEED_DIAGNOSIS.md` (runs 16–22) and
`RUN_DESCRIPTOR_INVESTIGATION.md` (Phase-0 probe + benchmarks).
Constraint reminders: no chart-format changes, no correctness sacrifice,
strict per-record mode retained as reference, no assumed speedup factor.

**v2 changes vs the v1 draft** (v1 was never implemented — this is a spec
revision, not a runtime migration; see §11 for consumer versioning):

- BLOCK group encoding extended: single `stackStep`/`uidStep` pair replaced
  by `stackMode {CONST, ARITH, EXC}` + sparse stack exceptions +
  piecewise-arithmetic uid segments. Required by probe evidence — v1's
  single-arithmetic-fit precondition measured **0% coverage** on dense
  sections; v2 measures **100% / 99.9% union** at ~0.49 encoded slots/note.
- Cap semantics formalized into two explicit budgets (§7).
- Golden test vectors added (§12).
- RUN descriptor unchanged from v1 (still arithmetic-only; dense content
  doesn't produce runs — literals cover the remainder).

## 1. Problem restated

At ~5.35M logical notes/s (E404C dense peak ~4.5M events/100 ms
instantaneous), the expand→pend→expire→judge pipeline costs more
per-record CPU than the frame budget. `fedUs` cannot establish lead over
`hitWindowStart (= songPosition − 160 ms)`, so ~92% of emitted 5-double
records are past-due on arrival. Queue capacity is irrelevant (run22
proved it); per-record work is the wall.

The dense content's real structure (probe `dump_groups`, t=169 s): per
timestamp ~4 lane-groups × ~44 records; uid piecewise-arithmetic with ~1
index jump per group; stack constant with ~1 exception per group. v2's
grammar encodes exactly this.

## 2. Versioned pend format

```c
int32_t gh_engine_pend_format(void* engine);          // -> 1 | 2
int32_t gh_engine_set_pend_format(void* engine, int32_t fmt);
```

- **Format 1** = today's layout: `notePend[side]` is `vector<double>` of
  5-double records `[timeMs, data, lengthMs, stack, uid]`, `timeMs >= 0`,
  non-decreasing per side. Unchanged code path. `RAID_JUDGE_STRICT=1`
  forces format 1 (correctness reference).
- **Format 2** = tagged variable-length element stream per side. Each
  element begins with a `double tag`:
  - `tag >= 0` → **literal**, 4 more doubles follow (5 total). Bit-identical
    semantics to format 1. `tag` *is* `timeMs`.
  - `tag == -1.0` → **BLOCK** descriptor (§3.1).
  - `tag == -2.0` → **RUN** descriptor (§3.2).
  - `tag == -3.0` → **REPEAT** descriptor (§3.3).
  - Any other negative value → reserved/corrupt; consumer treats as
    protocol error and the session falls back to format 1 (defensive).

Element order per side remains non-decreasing in *first-note time*
(literals: `timeMs`; BLOCK: its single `timeMs`; RUN/REPEAT: `t0`).
Equal times keep emit order (stable), matching format-1 ordering
exactly.

### 2.1 Consumer walk (replaces fixed-stride reads)

Format-1 consumers use `pendPtr/pendCount/pendConsume` with stride 5.
Format 2 needs a cursor walk. Proposed additions (Haxe-visible via
`raid_bridge.cpp` as today):

```c
// Element-level accessors (element count, NOT logical notes).
const double* gh_engine_pend_ptr2(void* engine, int32_t side);
int32_t      gh_engine_pend_elems(void* engine, int32_t side);
double       gh_engine_pend_elem_time(const double* p);   // first-note ms
double       gh_engine_pend_elem_size(const double* p);   // doubles consumed
// Consume through element cursor (element index), not record count.
void         gh_engine_pend_consume_elems(void* engine, int32_t side,
                                          int32_t elemIndex);
```

`pend_elem_size` walks group headers to sum variable-length payloads —
O(group count) per call; consumers cache the cursor between calls (the
Haxe drain already iterates sequentially, so amortized O(1)).
`pendCount/pendPtr/pendConsume` keep working for format 1; format 2 callers
use the `_elems` variants. `pendExpire` gains a format-aware counterpart
(§4) — the existing `GhPendExpire` return contract is preserved and
extended with descriptor-aware fields.

## 3. Descriptor grammar (v2)

All fields are `double` (IEEE-754; integer-valued fields are exact below
2^53 — emitter MUST verify and fall back to literal otherwise). Times are
**ms**; `uid` is the engine global event index; `data` keeps the
`(side==1 ? 0 : 4) + lane` encoding; `stack` keeps `max(stack,1)` clamping
applied at expansion/consume time exactly as format 1 does.

### 3.1 BLOCK — simultaneous multi-group stack (v2 encoding)

A set of playable notes sharing one timestamp, partitioned into groups by
`(data, lengthMs)`. Each group carries its own stack and uid encodings.

```
[0]  -1.0          tag
[1]  timeMs        shared timestamp
[2]  G             group count (>= 1)
per group g in 0..G-1:
  [.]  data            lane/side code
  [.]  lengthMs        hold length (0 = tap)
  [.]  count           notes in group (>= 1)
  [.]  stackMode       1=CONST | 2=ARITH | 3=EXC   (§3.1.1)
  [.]  stack0          base stack value (see mode)
  [.]  stackStep       arithmetic step (ARITH only; 0 otherwise)
  [.]  excCount        stack exception entries (EXC only; else 0)
  [.]  exc[2*excCount] (indexDelta u16-range int, stackValue) pairs,
                       indexDelta = record index i within group (0-based,
                       strictly increasing), stackValue = absolute stack
  [.]  uidSegCount     >= 1
  [.]  uidSegs[3*uidSegCount] (startIdx, uidAtStart, step) triples:
                       segment covers record indices [startIdx, nextStart),
                       uid_i = uidAtStart + (i - startIdx)*step;
                       first segment MUST have startIdx = 0
```

Element size = `3 + Σ_g (8 + 2·excCount_g + 3·uidSegCount_g)` doubles.

#### 3.1.1 Stack modes — precise definitions

For group records `i = 0..count-1` with raw stacks `s_i`:

- **STACK_CONST (1)**: `s_i = stack0` for all i. `stackStep`, `excCount`
  must be 0. Reconstruction: `s_i = stack0`.
- **STACK_ARITH (2)**: `s_i = stack0 + i·stackStep` exactly (integer
  arithmetic, verified at emit). `excCount` must be 0.
  Reconstruction: `s_i = stack0 + i·stackStep`.
- **STACK_EXC (3)**: base `b_i = stack0 + i·stackStep` (CONST base is the
  common case: `stackStep = 0`), then `excCount` overrides: at each
  `(indexDelta, stackValue)`, `s_{indexDelta} = stackValue`. Overrides
  apply AFTER base evaluation and are absolute values, not deltas.
  `indexDelta` strictly increasing, `< count`, `excCount ≤ max(4,
  count/8)` (emitter-enforced sparsity bound — denser deviations fall
  back to literal). Reconstruction: compute `b_i`, apply overrides.

Stack values are integers in `[0, 65535]` pre-clamp (`0 → 1` at consume,
same as format 1). `stackSum` for judge aggregation:
`count·stack0 + stackStep·count·(count−1)/2 + Σ_exc (stackValue −
baseValue_at_index)` — all terms integer-valued, exact in Float64
(bounded by ~65535·count « 2^53).

#### 3.1.2 UID segment reconstruction

`uidSegs` encode `uid_i` piecewise-arithmetically. Segment j covers
indices `[startIdx_j, startIdx_{j+1})` (last covers to `count-1`):
`uid_i = uidAtStart_j + (i − startIdx_j)·step_j`.

- First segment: `startIdx = 0` (required).
- `startIdx` strictly increasing; each subsequent segment re-anchors
  `uidAtStart` absolutely (NOT a delta) — this is what absorbs the
  observed +67 global-index jumps.
- `uidSegCount ≤ 8` per group (emitter-enforced; denser → literal).
- Reconstruction is exact integer arithmetic; `uid` values are global
  event indices « 2^53.
- **Overflow behavior**: emitter verifies every reconstructed
  `stack_i ∈ [0,65535]`-representable and `uid_i` fits f64 integer
  precision; any violation → literal fallback for the whole span. No
  wraparound, no saturation — failure is always fallback, never
  truncation.

#### 3.1.3 Ordering within a span

Groups emitted in ascending `data` order (deterministic). Within a group,
record order = index order `0..count-1` — identical to the literal emit
order for that (timestamp, data, lengthMs) class. Groups interleave
correctly with other timestamps because BLOCK is atomic per timestamp.

### 3.2 RUN — arithmetic time progression (unchanged from v1)

For notes at `t_i = t0 + i·dt` (`dt > 0`, may be fractional ms), uniform
`(data, lengthMs)`, arithmetic `stack`/`uid`:

```
[0]  -2.0   tag
[1]  t0      first timeMs
[2]  dt      interval ms (> 0)
[3]  count   notes (>= 1)
[4]  data
[5]  lengthMs
[6]  stack0
[7]  stackStep
[8]  uid0
[9]  uidStep
```

Size = 10 doubles regardless of `count`. RUN retains v1's single
arithmetic fit for `uid` (no segments) — dense E404C content does not
produce RUN-eligible spans (probe: run% ≈ 0 in dense sections); RUN
exists for stream/jack-style content in other charts. Non-uniform spans
split or fall back to literals. If a chart exhibits uid-jump runs,
future grammar may add `uidSegs` to RUN — deferred until a chart
motivates it.

### 3.3 REPEAT — identical BLOCK body × R (v2.1)

`R` consecutive timestamp spans that are identical modulo a constant
time stride and uid delta — the "same pattern called X times" case.
The group section is byte-identical to a BLOCK body (repeat-0 uid
segments); repeat `r` decodes at `t0 + r·dt` with every uid shifted by
`r·uidRepStep`.

```
[0]  -3.0        tag
[1]  t0          first repeat's timeMs
[2]  dt          stride ms (> 0, exact)
[3]  R           repeat count (>= 2; count 1 emits as BLOCK)
[4]  uidRepStep  uid delta between consecutive repeats
[5]  G           group count (>= 1)
[6..] BLOCK group bytes verbatim (repeat-0 uidAtStart values)
```

Size = `6 + bodyBytes` regardless of `R`. Emission rules (all exact
double comparisons; any mismatch ends the chain and flushes):

- Consecutive spans must have identical group bytes except each uid
  segment's `uidAtStart`, which must shift by a single constant
  `uidRepStep` across ALL segments of ALL groups.
- `dt` must be constant and `> 0` (bit-exact — emitter verifies).
- Only BLOCK-eligible spans chain (V7 all-or-nothing still applies per
  span); a literal span or non-match flushes the pending chain.
- Chains break at pump-call boundaries only if the next call's first
  span doesn't continue them — flushAll emits whatever accumulated.

Expire (§4) is repeat-granular like RUN; a partial split advances
`t0 += k·dt`, `R -= k`, and adds `k·uidRepStep` to every segment's
`uidAtStart` in place.

### 3.4 Literals

Unchanged 5-double records. Used for: sparse charts, non-uniform spans,
hold/kinded notes that don't fit group keys, uidSegCount > 8, stack
excCount above sparsity bound, and as the universal fallback whenever
descriptor preconditions fail. **Correctness never depends on coverage** —
worst case is format-1 behavior plus tag-check overhead.

## 4. Expire semantics (format 2)

`pendExpire(side, songStartMs, hitWindowStartMs)` equivalent:

- Bound = `max(songStart, hitWindowStart)` as today; drop boundary is
  "first-note time < bound".
- **Literal**: unchanged.
- **BLOCK**: atomic — `timeMs < bound` drops the whole element; else kept.
  Judged band `[songStart, hitWindowStart)` likewise atomic per element
  (single timestamp ⇒ never straddles a bound).
- **RUN**: monotone `t_i` ⇒ expired prefix length
  `k = clamp(floor((bound − t0)/dt) + 1, 0, count)` in O(1).
  - `k == count`: drop element.
  - `0 < k < count`: **split** — head `k` notes → expire stats; tail
    becomes new RUN `[t0+k·dt, dt, count−k, …, stack0+k·step,
    uid0+k·uidStep]`. Element count stays 1.
- **REPEAT**: same repeat-granular split as RUN over `R` repeats
  (`k` whole repeats expire; partial split re-anchors `t0`, `R`, and
  every uid segment's `uidAtStart += k·uidRepStep`). Judged-band stats
  multiply the per-repeat group sums by the judged repeat count.
- Stack sums: literal = scan as today; BLOCK = per-group series sums
  O(G + exc); RUN = one series O(1). **The O(expired) `sdrain` stack-sum
  loop is eliminated for descriptor-covered records.**

Return contract: `GhPendExpire` extended (new fields, old ones keep
meaning): `judgedCount`, `judgedStackSum`, `silentCount`,
`silentStackSum`, `firstTimeMs`, `lastTimeMs`, `firstData`, `firstUid`,
plus `physicalRecords` (literal-equivalent note count) and
`elementCount` for ledger reconciliation. `judgedCount`/`silentCount`
remain **logical note counts** (sum of `count_g`), matching
`addExpired`'s stack-linear contract.

## 5. Drain / delivery semantics

`Strumline.updateNotes` walks elements via `pend_elems` cursor:

- **Literal**: identical to today (`raidJudge.addRaw` /
  `raidGLNotes.addNoteRaw`, or sprite path when `lengthMs > 0`/compare).
- **BLOCK/RUN/REPEAT with `lengthMs == 0` groups**: delivered to the
  judge as aggregate run(s) — one `RaidNoteJudge.addRunRaw(...)` per
  group per repeat (REPEAT: per (repeat, group) pair at `t0 + r·dt`,
  uid `+ r·uidRepStep`), NOT per-note `addRaw`. Judge tallies are
  stack-linear (Phase B audit, Q1); representative fields =
  first-of-group `time/data/uid`, `stack` = `min(stackSum, 2e9)` — same
  approximation contract as today's batch runs. Aggregation is
  restricted to auto-judged sides: the controlled human side expands
  every group per-note because run records inside the may-hit window
  would be un-hittable.
- **Groups with `lengthMs > 0` or compare/strict mode**: expand to
  literals at drain time (bounded — decode benchmark §6 of investigation
  doc: ~5 ns/note, 200M notes/s, ~40× headroom over emit rate) and take
  the existing sprite/`addRaw` path. Hold-note visuals and script-event
  semantics intact. Expansion reproduces uid segments and stack
  exceptions **exactly** — materialized records are bit-identical to
  format-1 records.
- Render-window gate applies to **first-note time** for RUN/REPEAT
  (straddling runs drain eligible prefix, split like expire). BLOCK
  atomic; REPEAT is atomic as an element — all repeats are delivered
  when `t0` enters the window (tail notes land in the judge early,
  bounded by the logical cap).

## 6. Judge-side contract

`RaidNoteJudge` gains (Haxe side, names provisional):

```haxe
function addRunRaw(block:Bool, t0:Float, dt:Float, count:Int,
                   data:Int, lengthMs:Float,
                   stackMode:Int, stack0:Float, stackStep:Float,
                   excCount:Int, excData:Bytes,   // or flat array
                   uidSegCount:Int, uidSegData:Bytes):Void
```

- Auto/opponent side + expired aggregates: `stackSum` per §3.1.1
  (integer-exact), `nEvents`/physical counts recorded for ledger;
  contributes to existing run machinery — `raidJudgeRun` already accepts
  `(time, dir, data, stackSum, nEvents, uid)`.
- Player side live delivery: aggregate runs feed the same path; the
  controlled-side **may-hit window** (±160 ms) is the only place per-note
  identity is required — groups intersecting it expand incrementally
  (budgeted like `MAX_MATERIALIZE_PER_TICK`) into `addRaw` records with
  exact reconstructed `stack`/`uid`. Measured expansion cost makes this
  feasible (~5 ns/note worst case).
- `RAID_JUDGE_STRICT=1` ⇒ engine forced to format 1 ⇒ byte-identical
  reference path preserved.

## 7. Backpressure / cap semantics — two explicit budgets

v1 left cap units open; v2 formalizes (probe evidence: one record can
carry stack=65535 ⇒ "records" and "logical notes" differ by ~4 orders of
magnitude in dense sections):

| Budget | Unit | Bounds | Default | Env override |
|---|---|---|---|---|
| `pendElementCap` | **elements** per side (literal record = 1 element; descriptor = 1 element) | queue memory & cursor-walk cost | `1<<20` elements/side | `RAID_PEND_ELEMS` |
| `pendLogicalCap` | **logical notes** per side (`Σ count_g`, stack NOT multiplied — physical-note count) | delivery debt / judge backlog | `131072` (unchanged effective default) | `RAID_NOTE_CAP` |

- Emit stops at whichever budget binds first; groups **split at the
  logical boundary** (group `count` clamped; remainder emitted as a
  follow-up element — identical timestamp, order unaffected; exc/uidSeg
  lists filtered and index-rebased to the suffix).
- `pendElementCap` exists because element size is variable — a pathological
  chart could emit huge BLOCK elements; element count alone doesn't bound
  bytes. Additionally `pendByteCap` (doubles per side, default `1<<24`)
  bounds worst-case memory; exceeding → emit pause (backpressure, same as
  today — nothing dropped).
- `getNoteCap()`/`capped` Haxe checks become budget-aware via
  `gh_engine_pend_logical_count` + `gh_engine_pend_elems` (new queries).
  The OR-across-sides `capped` semantics in `RaidChartStream.pump` are
  preserved (documented existing behavior — per-side caps would change
  feed fairness; keep OR for v2, revisit separately).
- Naming convention going forward: **elements** = pend stream items,
  **records** = format-1 5-double notes, **logical notes** = `Σ count`
  physical notes (stack multiplicity is a scoring weight, NOT a count
  unit — `stacksums` totals remain a reporting metric only).

## 8. Seek / determinism / compatibility

- `gh_engine_seek` resets `fedUs/fedIndex/pends` — descriptors derive from
  the same expansion order, so seek reproduces identical element streams.
  Resume mid-group: `minIndex` filtering applies per group; emitter
  splits groups at index boundaries exactly as literals do today
  (exc/uidSeg lists re-based to the suffix — indices are group-relative,
  so filtering is local).
- Equal-time ordering is emit order — preserved by construction.
- `.raid` container, chunk cache, prefetch, decode paths: **unchanged**.
  Only the final emit stage (`rangeWindowPackedNotesChunk` and the
  `notePend` append path) learns descriptor grouping.
- JSON-family charts use a separate emit path — unchanged (format 1 only).
- Other `notePend` consumers: audit required — known reader is
  `Strumline.updateNotes` only; engine tests/`pendexpire_check` tooling
  must be updated or run under format 1.
- Old consumer + new engine: consumer calls `gh_engine_set_pend_format(1)`
  at open → identical behavior. New consumer + old engine:
  `pend_format` query returns 1/absent → literal path. Bidirectionally
  safe.

## 9. Investigation resolutions (was: open questions)

1. **Judge per-note dependencies** — RESOLVED (investigation Q1):
   `raidJudgeRun` is already aggregate; only the controlled-side may-hit
   window needs per-note expansion → hybrid design in §5/§6.
2. **Cap units** — RESOLVED: §7 two-budget + byte-cap convention.
3. **GL notes path** — RESOLVED as out-of-scope Level-2 workstream;
   `lengthMs>0`/sprite-path groups take literal expansion, preserving
   today's GL semantics for covered content.
4. **Coverage** — RESOLVED: 100% dense / 99.9% total under v2 grammar
   (probe v2); literals cover the remainder.
5. **stack=65535 semantics** — RESOLVED: pure u16 multiplicity, zero
   value-based branching; exceptions preserve exact values.

## 10. Benchmark plan

Phase 0 — DONE: `coverage_probe` (99.9% union, 0.49 slots/note) and
`desc_bench` (18.1× memory, ~5 ns/note expansion, ~1.1 ns/note aggregate).

Phase 1 — correctness gates (must all pass before perf claims):
- Ledger reconciliation: `delivered_logical + expired_logical =
  emitted_logical` per side per window, physical AND stack-weighted.
- Strict equivalence: full E404C, `RAID_JUDGE_STRICT=1` (format 1) vs
  hybrid (format 2): identical score/health/combo/miss/opponent totals,
  identical script-event/SFX dispatch counts (`jrev`/`jrfx` totals).
- Seek determinism: seek into dense section, play 10 s, tallies match the
  uninterrupted reference segment.
- Literal fallback: sections failing preconditions produce byte-identical
  format-1 streams (hash compare).
- Golden vectors (§12): engine emit → consumer decode must reproduce
  exact per-note `(time,data,lengthMs,stack,uid)` for every mode.

Phase 2 — performance (same E404C dense window t≈168–206 s, 1 GB cache,
botplay, hydratasker):
- Frame times: EMA, **P50/P95/P99/P99.9/max**, missed-deadline count.
- `stream=` (emit), `sdrain` (expire), `jresolve/jrun/jrev/jrfx`,
  `judge`, `notes`, `strum` per 2 s.
- Emit rate, element vs literal counts, logical notes/s.
- `fed-now = fedUs − songPosition` — target ≥ ~0 sustained.
- Expire fraction (`sexp/(sdn+sexp)`) — expect ≪ 92%.
- A/B: format 1 vs format 2, same build; cap variants.
- Regression charts: fraudulent, quantum, raidstress, watermelon.

Success criteria (explicitly not "1000×"):
- Frame EMA ≤ ~5 ms and P99 ≤ ~20 ms through the dense window
  (vs run22's 50–66 ms / 100 ms).
- `fed-now ≥ −50 ms` sustained; expire fraction < 10%.
- Zero correctness-gate failures; strict-mode tallies bit-identical.
- No regression > noise on sparse charts.

## 11. v1→v2 migration & versioning

v1 was a paper draft — no runtime ever emitted format 2. Therefore:

- **Engine**: `pend_format` returns `2` only when v2 grammar is emitted.
  There is no v1-format-2 stream in the wild; no dual-decode needed.
- **Consumers**: implement v2 walk once. If a future v3 appears,
  `pend_format` returns 3 and consumers must re-negotiate via
  `set_pend_format` — the version query is the migration hook.
- **Spec versioning rule**: any grammar change bumps the format integer
  and requires a new §12 vector set; consumers MUST reject unknown
  negative tags as corrupt (already specified).
- Documentation trail: v1 draft content is superseded by §3.1.1/§3.1.2/
  §7/§12; `RUN_DESCRIPTOR_INVESTIGATION.md` holds the evidence for why
  v1's arithmetic-only precondition was insufficient.

## 12. Golden test vectors

All values are `double` slots. `→` shows expected per-note expansion
`(timeMs, data, lengthMs, stack, uid)`. These vectors are the
correctness contract — implementation must reproduce them exactly.

### V1 — literal (format-1 equivalence)

```
[169000.0, 4.0, 0.0, 65535.0, 4824975.0]
[169000.0, 4.0, 0.0, 65535.0, 4824976.0]
```
→ two records, identical fields. Tag ≥ 0 path.

### V2 — BLOCK / STACK_CONST / single uid segment (dense canonical)

```
[-1.0, 169000.0, 1,                      // tag, timeMs, G=1
 4.0, 0.0, 3,                            // data, lengthMs, count=3
 1, 65535.0, 0.0, 0,                     // CONST, stack0, step, excCount
 1, 0.0, 4824975.0, 1.0]                 // uidSegs: 1 seg, start0, uid0, step
```
→ `(169000, 4, 0, 65535, 4824975)`, `(…, 4824976)`, `(…, 4824977)`
Size = 3 + 8 + 3 = 14 doubles vs 15 literal — small here; real dense
groups have count≈44 → 14 vs 220.

### V3 — BLOCK / STACK_EXC / multi-segment uid (dense with variant + jump)

```
[-1.0, 169000.0, 1,
 4.0, 0.0, 4,                            // count=4
 3, 65535.0, 0.0, 2,                     // EXC, base 65535, 2 exceptions
 1.0, 57762.0,                            // i=1 → stack 57762
 3.0, 40465.0,                            // i=3 → stack 40465
 2,                                      // uidSegCount=2
 0.0, 100.0, 1.0,                        // seg0: i∈[0,2): uid=100+i
 2.0, 200.0, 1.0]                        // seg1: i∈[2,4): uid=200+(i-2)
```
→ i=0: (…,65535,100)  i=1: (…,57762,101)
i=2: (…,65535,200)  i=3: (…,40465,201)
Note uid jumps 101→200 across the segment boundary (the +67-class gap).

### V4 — RUN (arithmetic time progression)

```
[-2.0, 1000.0, 10.0, 5, 0.0, 0.0, 2.0, 0.0, 500.0, 3.0]
```
→ t=1000,1010,…,1040; data=0; stack=2 const; uid=500,503,…,512.

### V5 — expire split (RUN partial)

RUN V4 with `bound=1025.0`: `k = floor((1025-1000)/10)+1 = 3` →
head 3 notes expire; tail becomes `[-2.0, 1030.0, 10.0, 2, 0.0, 0.0,
2.0, 0.0, 509.0, 3.0]` (stack0/uid0 advanced by k·step).

### V6 — expire atomicity (BLOCK)

V2 with `bound=169001.0`: `timeMs=169000 < bound` → whole element drops
(all 3 notes to expire stats). With `bound=169000.0`: kept whole —
BLOCK never splits.

### V7 — fallback trigger

A span where one group's `uidSegCount` would exceed 8, or stack
deviations exceed `count/8`, emits **only literals** for that span —
no partial descriptor. Consumers must never see a "mostly-descriptor"
span.

### V8 — corrupt tag

`tag = -3.0` (or any negative ≠ −1,−2) → consumer protocol error →
session falls back to format 1. Engine must never emit it; tests assert
consumers reject it.

### V9 — cap split (logical boundary)

BLOCK count=44 with `pendLogicalCap` allowing only 20 more: emit
`count=20` element (exc entries with `indexDelta < 20` kept as-is;
uidSegs filtered to coverage of [0,20) — a straddling segment's
`uidSegCount`/`startIdx` need no rebase since indices are
suffix-relative from 0) then a second `count=24` element for original
indices [20,44): exc `indexDelta' = indexDelta − 20`; uidSegs —
drop segments ending ≤20; for the segment containing index 20 (or the
first surviving segment), `startIdx' = max(0, startIdx − 20)` and
`uidAtStart' = uidAtStart + max(0, 20 − startIdx)·step` (i.e. the uid
value at original index 20, re-anchored); fully-surviving later
segments keep `startIdx' = startIdx − 20`, same `uidAtStart`/`step`.
Tests must verify reconstructed uid/stack series are identical to the
unsplit group.
