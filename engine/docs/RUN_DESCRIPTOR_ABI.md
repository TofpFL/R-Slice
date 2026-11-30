# Run-Descriptor Pend ABI — Design Specification (v1 draft)

Status: **design proposal — not implemented**. Requires review before any
runtime change. Evidence base: `DENSE_FEED_DIAGNOSIS.md` (runs 16–22).
Constraint reminders: no chart-format changes, no correctness sacrifice,
strict per-record mode retained as reference, no assumed speedup factor.

## 1. Problem restated

At ~5.35M logical notes/s (E404C dense peak ~4.5M events/100 ms instantaneous),
the expand→pend→expire→judge pipeline costs more per-record CPU than the
frame budget. `fedUs` cannot establish lead over `hitWindowStart
(= songPosition − 160 ms)`, so ~92% of emitted 5-double records are past-due
on arrival. Queue capacity is irrelevant (run22 proved it); per-record work
is the wall.

The dense content is highly regular — uniform `kind/len/type/pitch`, 4-lane
cycles, `stack` mostly constant 65535 — but it is **not** a single arithmetic
progression: same-timestamp multi-lane blocks with per-lane stack variants.
The descriptor grammar therefore needs (at least) two run types plus literals.

## 2. Versioned pend format

New query/selector pair (names provisional):

```c
int32_t gh_engine_pend_format(void* engine);          // -> 1 | 2
int32_t gh_engine_set_pend_format(void* engine, int32_t fmt);
```

- **Format 1** = today's layout: `notePend[side]` is `vector<double>` of
  5-double records `[timeMs, data, lengthMs, stack, uid]`,
  `timeMs >= 0`, non-decreasing per side. Unchanged code path.
- **Format 2** = tagged variable-length element stream per side. Each
  element begins with a `double tag`:
  - `tag >= 0` → **literal**, 4 more doubles follow (5 total). Bit-identical
    semantics to format 1. `tag` *is* `timeMs`.
  - `tag == -1.0` → **BLOCK** descriptor (§3.1).
  - `tag == -2.0` → **RUN** descriptor (§3.2).
  - Any other negative value → reserved; consumer must treat as corrupt and
    fall back to format 1 for the session (defensive).

Element order per side remains non-decreasing in *first-note time*
(literals: `timeMs`; BLOCK: its single `timeMs`; RUN: `t0`). Equal times
keep emit order (stable), matching format-1 ordering exactly.

### 2.1 Consumer walk (replaces fixed-stride reads)

Format-1 consumers use `pendPtr/pendCount/pendConsume` with stride 5.
Format 2 needs a cursor walk. Proposed additions (Haxe-visible via
`raid_bridge.cpp` as today):

```c
// Returns element count (NOT logical notes) and a pointer to the live
// region; elements are variable-length — walk with pendElemSize().
const double* gh_engine_pend_ptr2(void* engine, int32_t side);
int32_t      gh_engine_pend_elems(void* engine, int32_t side);
double       gh_engine_pend_elem_time(const double* p);   // first-note ms
int32_t      gh_engine_pend_elem_size(const double* p);   // doubles consumed
// Consume through element cursor (element index), not record count.
void         gh_engine_pend_consume_elems(void* engine, int32_t side,
                                          int32_t elemIndex);
```

`pendCount/pendPtr/pendConsume` keep working for format 1; format 2 callers
use the `_elems` variants. `pendExpire` gains a format-aware counterpart
(§4) — the existing `GhPendExpire` return contract is preserved and
extended with descriptor-aware fields.

## 3. Descriptor grammar

All fields are `double` (IEEE-754; integer-valued fields are exact below
2^53). Times are **ms** (same units as format-1 `timeMs`); `uid` is the
engine global event index (same as `r[4]` today); `data` keeps the
`(side==1 ? 0 : 4) + lane` encoding; `stack` keeps `max(stack,1)` clamping.

### 3.1 BLOCK — simultaneous multi-group stack

For a set of playable notes sharing one timestamp, grouped by
`(data, lengthMs, stack arithmetic progression, uid arithmetic progression)`:

```
[0]  -1.0          tag
[1]  timeMs        shared timestamp
[2]  G             group count (>= 1)
per group g in 0..G-1, 7 doubles each:
[3+7g+0]  data          lane/side code
[3+7g+1]  lengthMs      hold length (0 = tap)
[3+7g+2]  count         notes in group (>= 1)
[3+7g+3]  stack0        stack of first note (>= 1)
[3+7g+4]  stackStep     stack_i = stack0 + i*stackStep (may be 0)
[3+7g+5]  uid0          uid of first note
[3+7g+6]  uidStep       uid_i = uid0 + i*uidStep
```

Total size = `3 + 7*G` doubles. Notes within a group share `timeMs`, `data`,
`lengthMs`; `stack`/`uid` vary arithmetically. Logical note count =
`sum(count_g)`; stack sum = `sum over g of arithmeticSeries(stack0,count,step)`.

Emitter rules (all must hold or the span falls back to literals):
- Every note in the block has identical `timeMs`.
- `data`, `lengthMs` constant within each group.
- `stack_i` and `uid_i` are exact arithmetic progressions per group
  (verified during emit; `uidStep` may differ per group).
- Groups are emitted in ascending `data` order for determinism.
- `count` fits exactly in double (< 2^53 — trivially true).

Coverage expectation (E404C dense): per timestamp ~4 lanes × ~20–1000
copies, stack mostly constant → G ≈ 4–12, size ≈ 31–87 doubles vs
`5 × notes` literals (hundreds–thousands). Estimated 10–50× element
compression in dense regions; **not** the theoretical 1000× — pattern-level
references are a possible later extension, out of scope for v1.

### 3.2 RUN — arithmetic time progression

For notes at `t_i = t0 + i*dt` (`dt > 0` may be fractional ms), uniform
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

Total size = 10 doubles regardless of `count`. `dt` need not be uniform
across the chart — only within the run; emitter groups maximal uniform
spans. `uidStep`/`stackStep` may be 0.

Emitter rules: same arithmetic-verification requirement as BLOCK; times
strictly increasing (`dt > 0`); non-uniform spans → literals or split.

### 3.3 Literals

Unchanged 5-double records. Used for: sparse charts, non-uniform spans,
hold/kinded notes that don't fit group keys, and as the universal fallback
whenever descriptor preconditions fail. **Correctness never depends on
coverage** — worst case is format-1 behavior plus tag-check overhead.

## 4. Expire semantics (format 2)

`pendExpire(side, songStartMs, hitWindowStartMs)` equivalent:

- Bound = `max(songStart, hitWindowStart)` as today; drop boundary is
  "first-note time < bound".
- **Literal**: unchanged.
- **BLOCK**: atomic — `timeMs < bound` drops the whole element; else kept.
  Judged band `[songStart, hitWindowStart)` likewise atomic per element
  (single timestamp ⇒ never straddles a bound).
- **RUN**: monotone `t_i` ⇒ expired prefix length
  `k = clamp(floor((bound − t0)/dt) + 1, 0, count)` computed in O(1).
  - If `k == count`: drop element.
  - If `0 < k < count`: **split** — head `k` notes go to expire stats,
    tail becomes a new RUN element `[t0+k·dt, dt, count−k, …, stack0+k·step,
    uid0+k·uidStep]`. Element count stays 1; cursor adjust is local.
- Stack sums: literal = scan as today; BLOCK = G arithmetic series (O(G));
  RUN = one arithmetic series (O(1)). **The O(expired) `sdrain` stack-sum
  loop is eliminated for descriptor-covered records.**

Return contract: `GhPendExpire` extended (new fields, old ones keep
meaning): `judgedCount`, `judgedStackSum`, `silentCount`, `silentStackSum`,
`firstTimeMs`, `lastTimeMs`, `firstData`, `firstUid`, plus
`physicalRecords` (literal-equivalent note count) for ledger reconciliation.
`judgedCount`/`silentCount` remain **logical note counts** (sum of
`count_g`), matching `addExpired`'s existing stack-linear contract.

## 5. Drain / delivery semantics

`Strumline.updateNotes` walks elements via `pend_elems` cursor:

- **Literal**: identical to today (`raidJudge.addRaw` / `raidGLNotes.
  addNoteRaw`, or sprite path when `lengthMs > 0`/compare mode).
- **BLOCK/RUN with `lengthMs == 0` groups**: delivered to the judge as
  aggregate run(s) — one `RaidNoteJudge.addRunRaw(...)` per group (or per
  descriptor for RUN), NOT per-note `addRaw`. Judge tallies are already
  stack-linear (Phase B); per-note identity is preserved through
  `uid0/uidStep` for the run's identity fields.
- **Groups with `lengthMs > 0` or compare/strict mode**: expand to literals
  at drain time (bounded by the live window — see §7) and take the existing
  sprite/`addRaw` path. This keeps hold-note visuals and script-event
  semantics intact.
- Render-window gate applies to **first-note time** for RUN (a run may
  straddle `renderWindowStart` — drain delivers the eligible prefix and
  leaves the tail queued, splitting like expire does). BLOCK is atomic.

## 6. Judge-side contract

`RaidNoteJudge` gains (Haxe side, names provisional):

```haxe
function addRunRaw(block:Bool, t0:Float, dt:Float, count:Int,
                   data:Int, lengthMs:Float, stack0:Float, stackStep:Float,
                   uid0:Float, uidStep:Float):Void
```

- For auto/opponent side and expired aggregates: contributes
  `stackSum = count * stack0 + stackStep * count*(count-1)/2` (overflow-safe
  — use Float64 accumulation; max |stack| ≤ 65535·count, count < 2^53) to the
  existing run machinery; `nEvents`/physical counts recorded for the ledger.
- For player side live delivery: judge must preserve per-note *judgment
  semantics*. Live-window density after the fix should be small (fedUs
  reaches horizon ⇒ only ~renderDistance of notes are "live"), but at
  5M notes/s even 1.6 s ≈ 8.5M notes — **per-note judge expansion inside
  the live window remains a risk**. Mitigation options (decide at
  implementation review): (a) judge expands RUN/BLOCK into its existing
  batched `times/stacks` SoA arrays — ~10 ns/record per JUDGE_BATCH.md,
  8.5M ≈ 85 ms — too slow; (b) extend `raidJudgeRun` to accept
  descriptor runs directly and apply tallies arithmetically — preferred,
  requires auditing `PlayState.raidJudgeRun` for per-note dependencies
  (script events indexed by uid? combo increments are per-note? — audit
  required before claiming equivalence).
- `RAID_JUDGE_STRICT=1` ⇒ engine forced to format 1 ⇒ byte-identical
  reference path preserved.

## 7. Backpressure / cap semantics

`RAID_NOTE_CAP`/`notePendCap()` today bounds *records* per side. In format 2
an element can cover thousands of logical notes, so record-count capping
would silently multiply effective capacity. Spec:

- Cap applies to **logical note equivalents**: `sum(count)` per side,
  tracked incrementally at emit.
- Descriptor emission stops at cap boundary; oversized BLOCK groups are
  split across the boundary (group `count` clamped; remainder emitted as
  a follow-up element — times identical so ordering is unaffected).
- `getNoteCap()` Haxe check becomes logical-count-aware via a new
  `gh_engine_pend_logical_count` (or the stats block). Default cap stays
  131 072 **logical notes** — at ~25 ms of dense song this is small, but
  with cheap descriptor emit the frontier should reach the horizon anyway;
  revisit default after benchmark (candidate: cap in *elements* +
  separate logical budget — open question §9).

## 8. Seek / determinism / compatibility

- `gh_engine_seek` resets `fedUs/fedIndex/pends` — descriptors derive from
  the same expansion order, so seek reproduces identical element streams.
  Resume mid-descriptor: `minIndex` filtering applies per group; emitter
  splits groups at index boundaries exactly as literals do today.
- Equal-time ordering is emit order — preserved by construction.
- `.raid` container, chunk cache, prefetch, decode paths: **unchanged**.
  Only the final emit stage (`rangeWindowPackedNotesChunk` and the
  `notePend` append path) learns descriptor grouping.
- JSON-family charts use a separate emit path — unchanged (format 1 only).
- Other `notePend` consumers: audit required — known reader is
  `Strumline.updateNotes` only; engine tests/`pendexpire_check` tooling
  must be updated or run under format 1.
- Old consumer + new engine: consumer calls `gh_engine_set_pend_format(1)`
  at open → identical behavior. New consumer + old engine: `pend_format`
  query returns 1/absent → literal path. Bidirectionally safe.

## 9. Open questions for review

1. **Judge per-note dependencies**: does `raidJudgeRun`/script dispatch
   need individual note identity (uid) within a run, or are stack-linear
   tallies sufficient? Determines whether §6(b) is required or §6(a)
   suffices. Audit `PlayState.raidJudgeRun` + event dispatch before
   implementation.
2. **Cap units**: logical notes vs elements vs bytes — pick after measuring
   descriptor sizes on real charts.
3. **GL notes path**: `RaidGLNotes.addNoteRaw` is per-note; descriptor
   delivery needs either expansion (visual density problem — Level 2 GPU
   LOD territory, out of scope) or a batched GL path. Visual correctness
   at 5M notes/s may need its own answer; flag, don't solve here.
4. **Coverage**: what fraction of E404C (and other charts') emitted
   records satisfy BLOCK/RUN preconditions? Phase-0 benchmark: offline
   analysis pass over `window`/chunk decode counting groupable spans.
   If coverage < ~80% in dense sections, reconsider pattern-reference
   descriptors (consumer-side expansion — bigger change).
5. **stack=65535 semantics**: confirm stack is pure multiplicity (not a
   sentinel) — `stacksums` totals (~10.07e12) vs physical events (173M)
   imply avg ~58k stack/event, consistent with multiplicity, but verify
   against chart docs before relying on arithmetic-series sums.

## 10. Benchmark plan

Phase 0 — coverage probe (offline, no runtime change):
- Extend `raid_engine` (or a test tool) to walk `rangeWindowPackedNotes`
  output for E404C dense windows and report: % notes in uniform
  (time,data,length) groups, % with arithmetic stack/uid, resulting
  element-count vs literal-count ratio. Gate: proceed only if coverage
  and compression justify the ABI work.

Phase 1 — correctness gates (must all pass before perf claims):
- Ledger reconciliation: `delivered_logical + expired_logical = emitted_logical`
  per side per window, physical AND stack-weighted (extend `pendexpire_check`).
- Strict equivalence: full E404C song, `RAID_JUDGE_STRICT=1` (format 1) vs
  hybrid (format 2): identical score/health/combo/miss/opponent totals,
  identical script-event/SFX dispatch counts (`jrev`/`jrfx` totals).
- Seek determinism: seek into dense section, play 10 s, tallies match the
  uninterrupted reference segment.
- Literal fallback: charts/sections failing preconditions produce
  byte-identical format-1 streams (hash compare).

Phase 2 — performance (same E404C dense window t≈168–206 s, 1 GB cache,
botplay, hydratasker):
- Frame times: EMA, p50/p95/p99, fmax — especially during bursts.
- `stream=` (emit), `sdrain` (expire), `jresolve/jrun/jrev/jrfx`,
  `judge`, `notes`, `strum` per 2 s.
- Emit rate (`ev`), descriptor vs literal counts, logical notes/s.
- `fed-now = fedUs − songPosition` sampled per window — target ≥ ~0
  sustained (fedUs reaches `nowMs + horizon`).
- Expire fraction (`sexp/(sdn+sexp)`) — expect ≪ 92% if fedUs leads.
- A/B: format 1 vs format 2, same build; `RAID_NOTE_CAP` default vs
  element-counted variant.
- Regression charts: fraudulent, quantum, raidstress, watermelon —
  confirm literal path performance unchanged.

Success criteria (explicitly not "1000×"):
- Frame EMA ≤ ~5 ms and f99 ≤ ~20 ms through the dense window
  (vs run22's 50–66 ms / 100 ms).
- `fed-now ≥ −50 ms` sustained; expire fraction < 10%.
- Zero correctness-gate failures; strict-mode tallies bit-identical.
- No regression > noise on sparse charts.
