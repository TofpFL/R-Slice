# Phase C Handoff — Run Descriptor ABI Implementation

**Status:** Implementation just started. Spec complete and committed; NO runtime
changes committed yet for format 2. Format-1 path must remain bit-identical.

## Repo / environment

- Repo: `C:\Users\YalishannaZhou\Downloads\R-Slice-Main` (FNF fork, Haxe+hxcpp, OpenFL)
- Engine: `engine/` C++ (CMake + MSVC). Build dir `engine/build-msvc/`, Release libs `gh_*.lib`
- Test exes in `engine/build-msvc/Release/`: `gh_tests.exe` (18,922 pass),
  `pendexpire_check.exe`, `pollnotes_check.exe`, `coverage_probe.exe`,
  `desc_bench.exe`, `dump_groups.exe`, `dump_dense.exe`
- Charts: `assets/data/...` — E404C chart used for all dense benchmarks
  (~173M logical events, ~86.7M records/side, dense t≈160–200s at ~5.35M notes/s)
- Build single cpp: `call "C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvars64.bat"` then cl against `engine/build-msvc/Release/gh_*.lib`
- hxcpp patch `hxcpp-cxx20.patch` is APPLIED in `.haxelib/hxcpp/git` (min/max `#undef` + `String("")` fix) — required for `/std:c++20` raid_bridge build
- **Disk: C: was 100% full (529MB free).** Biggest reclaimable: `export\` 7.6GB (regenerable), `Backup\*.flp` 7.4GB, CrossDevice 32GB, hiberfil 6.4GB. Free space before heavy builds/benchmarks.
- hydratasker SSH for remote benchmarks: `ssh -i ~/.ssh/hydratasker_key YalishannaZhou@100.104.142.9`

## Authoritative spec

`engine/docs/RUN_DESCRIPTOR_ABI.md` v2 (commit `29c4ffc`) — READ FIRST.
Key points: BLOCK element = same-timestamp group with
`data,lengthMs,count,stackMode,stack0,stackStep,excCount,exc[(idxDelta→absolute stackVal)],uidSegCount,uidSegs[(startIdx,uidAtStart,step)]`.
stackMode: 1=CONST, 2=ARITH, 3=EXC (base + sparse absolute overrides,
emitter-enforced `excCount ≤ max(4, count/8)` else literal).
uidSegs ≤8, absolute re-anchor per segment (absorbs +67 global-index jumps).
RUN tag (-2) reserved — arithmetic runs deferred, ~0% coverage in dense content.
Three caps: `pendElementCap` (1<<20), `pendLogicalCap` (131072 = RAID_NOTE_CAP),
`pendByteCap` (1<<24 doubles). Golden vectors V1–V9 in spec §12.

Investigation docs (committed): `RUN_DESCRIPTOR_INVESTIGATION.md` (`119aa68`),
probe `engine/tests/coverage_probe.cpp` + `dump_groups.cpp` (`1b3632d`),
semantics audit + `desc_bench.cpp` (`b15e888`).

## Measured facts that drive the design

- Coverage: 100% of dense-section records classifiable; ~0.49 encoded slots/note
  vs 5.0 literal (~10×); desc_bench: 18.1× memory reduction, decodeExpand ~5ns/note.
- stack = pure multiplicity weight (u16, 0→1, max 65535); never identity/branching.
- uid = identity token only (sprite kill-tracking); +67 jumps = global index gaps.
- Judge (`raidJudgeRun`) is ALREADY aggregate: `(time,dir,data,stackSum,nEvents,uid)`.
  Only per-note need = controlled-side may-hit window → sprites.
- Per-timestamp span size ~176–450k records worst case but typically hundreds;
  buffer bounded by logical room anyway.

## Implementation plan (todo list state)

1. [~] Engine: format-2 element stream infra — IN PROGRESS
2. Engine: BLOCK emit grouping in pump path
3. Engine: format-aware pend_expire + GhPendExpire fields
4. Haxe: raid_bridge externs + RaidEngine/RaidChartStream element-walk pump
5. Haxe: Strumline drain — literals same, BLOCK→aggregate, may-hit expansion
6. Haxe: RaidNoteJudge.addRunRaw + stack/exc/uidSeg decode
7. Golden vector tests V1–V9 + pendexpire/pollnotes checks under format 2
8. Build all, correctness gates, commit

## Key code paths

- `engine/src/engine_abi.cpp`: `AbiEngine` struct (~line 60+), `pumpAndConvert`,
  `pumpPackedNotes` call ~line 266, `reconstructNoteRec` (7-double pendingNotes),
  `notePend[2]` vectors (5-double records `[timeMs,data,lengthMs,stack,idx]`),
  `notePendPos[2]`, `compactPrefix`, `gh_engine_pend_expire` (~line 728),
  `gh_engine_pend_consume` (~line 719), `gh_engine_seek` (~line 792, clears notePend)
- Caps: `kMaxBufferedEvents`=2M, `kMaxPendingEvents`=1M, `kMaxCompactThreshold`=256K,
  `notePendCap()` ~line 415
- `engine/src/raid.cpp:3942` — `Reader::Impl::rangeWindowPackedNotesChunk` emits
  via `emitOne` lambda; `Reader::rangeWindowPackedNotes` ~4309 iterates chunks
- `engine/src/raid_chart.hpp/.cpp` — `ChartStream::pumpPackedNotes` thin wrapper
- `engine/src/raid.hpp:290` — `rangeWindowPackedNotes` declaration
- `engine/src/engine_abi.h` — C ABI; GhPendExpire struct ~line 115

## Design decisions made THIS session (not yet in code)

### PendFmt2 emitter (to be added to raid.hpp before `class Reader` ~line 211)

Buffers one timestamp span per side; classifies (data,lengthMs) groups;
emits BLOCK element or literals. Owned by AbiEngine, passed down through
`pumpPackedNotes → rangeWindowPackedNotes → Impl::rangeWindowPackedNotesChunk`
as optional pointer (nullptr = format 1). Seek/clear calls `reset()`.

Per-side state: `curTimeUs`, `rec` (flat 5-stride arrival-order records),
`groups` (Group{data,len,pos[]}), `gmap` (rebuilt per span), `order`,
`callAccepted`/`acceptedTotal`/`elementsTotal` counters, `lastTimeUs`/`lastUid`,
`callFull` flag.

### Cap accounting model (worked out — implement exactly)

- `pendLogical` live = `acceptedTotal[s] - consumedLogical[s]`.
  `acceptedTotal` increments when a record is BUFFERED (committed debt);
  `consumedLogical` accumulates logical counts removed via consume/expire.
- `room` passed per call = `pendLogicalCap - live` (computed in pumpAndConvert).
- Emitter: `callAccepted[s]` counts NEW accepts per rangeWindowPackedNotes call;
  accept iff `callAccepted < room`. Buffered-from-last-call already subtracted
  via `acceptedTotal` → no double count.
- `pendByteCap`: invariant **emitted doubles ≤ 5 × logical notes** (enforce:
  emit BLOCK only if `elemDoubles < 5*spanNotes`, else literals; literal=5).
  So `room = min(logicalRoom, (byteCap - notePend.size())/5)` is safe.
- `pendElementCap`: elements ≤ notes always; track `elementsTotal`/consumed
  counters; throttle by setting room=0 when liveElements ≥ elemCap.
- lastIndex/lastTimeUs = last BUFFERED record (consumed-from-stream), NOT last
  emitted — buffered records flush later, resume must not duplicate.
- Seek/clear: emitter.reset() + clear notePend + zero consumed — buffered
  records dropped with queue (consistent: seek = full reset, fedUs rewinds).

### Flush semantics

- Timestamp change → flushSide → classify → append element(s) to out vector.
- Room exhausted mid-span → stop accepting, flush partial span (reclassify the
  partial series — natural split, spec V9), return side-full.
- byteCap overflow can't happen given room calc (literals always fit);
  still implement atomic whole-span flush check for safety.
- RUN (-2) tag: DO NOT emit initially — literals cover; decode/expire must
  handle RUN defensively per spec (split-ready).

### Element helpers needed (engine_abi.cpp)

`pend_elem_time(p)`: `p[0]>=0 ? p[0] : p[1]` (literal tag is timeMs≥0;
BLOCK tag=-1, RUN tag=-2 both have timeMs at [1]).
`pend_elem_size(p)`: literal→5; BLOCK→`3 + Σ(8 + 2*excCount + 3*uidSegCount)`
walking group headers; RUN→10.
`pend_consume_elems(eng,side,n)`: advance pos by walking n elements.
`pend_logical_count`: walk or use accepted-consumed counters.

### pend_expire format-2 (spec §4)

Walk elements from pos; drop prefix while first-note time < bound.
Literal/BLOCK atomic (BLOCK timeMs < bound → whole drop). RUN straddling →
split (emit tail). Judged band [songStart,hitWindowStart): accumulate
stackSum (series-evaluated), counts = logical notes (Σcount, NOT stack-weighted),
physicalRecords field, elementCount. Extend GhPendExpire with
`physicalRecords`, `elementCount` (append fields — internal ABI OK).
Legacy `gh_engine_pend_count/consume/data` on format 2: make count return
ELEMENT count, consume consume ELEMENTS (document); Haxe moves to _elems APIs.

### Emit integration point (raid.cpp ~3942)

`emitOne(e, idx)` currently appends 5 doubles directly. For fmt2:
`fmt2->add(side, e.timeUs, data, len, stack, uid, room, outVec)` where
outVec = out0/out1. emitOne return codes preserved: 0 accepted, 1 room-full,
2 skip (lane>3 or side∉{0,1} — skip BEFORE emitter, unchanged).
`rangeWindowPackedNotes` chunk loop: `e0/e1` room accounting must use
`fmt2->acceptedTotal` deltas (logical), not `(out.size()-o0)/5`.
stackSum accumulation unchanged (per accepted record).

### Classification helpers (mirror coverage_probe.cpp)

- stackMode: all-equal→CONST(1); arithmetic→ARITH(2); dominant+dev≤max(4,n/8)→
  EXC(3, stack0=dominant, step=0); else ineligible.
- uidSegs: greedy piecewise-arithmetic ≤8 segs, first startIdx=0;
  store (startIdx, uidAtStart, step) absolute.
- Verify reconstructed stack_i/uid_i are exact integers in range; violation→literal.
- groups keyed by (data,lengthMs) exact double equality — use unordered_map
  with pair-hash, NOT the probe's `data*1048576+len` (len can exceed 1024).

## Haxe side (not yet touched this session)

- `source/funkin/external/raid/raid_bridge.cpp` — add externs for new APIs
- `RaidEngine.hx` / `RaidChartStream.hx` (~line 106 pump) — element-walk pump
- `Strumline.hx:615-760` drain — literals same path; BLOCK→aggregate run for
  auto/expired, expand for controlled-side may-hit window
- `RaidNoteJudge.hx:153-265` — addRunRaw: store compact run {time,data,stackSum,
  nEvents,uid} resolved in time-order merged with record batches; only
  stackSum/nEvents/uid/time/data needed for raidJudgeRun
- `PlayState.hx` raidJudgeRun ~3861 already aggregate; onNoteHit stack multiply
  ~3610; onNoteMiss ~3682
- MAX_MATERIALIZE_PER_TICK=512 sprite budget; materialize() lazy

## Correctness gates (must pass before perf claims)

Ledger reconciliation (pendexpire_check), strict-vs-hybrid tally equality,
seek determinism, literal-fallback hashing, stack multiplicity, judgment
ordering, script-dispatch compat. Any mismatch = correctness failure.

## Benchmark criteria

Frame EMA ≤5ms, p99 ≤20ms, fed-now ≥−50ms, expire <10%; report
P50/P95/P99/P99.9/max, missed deadlines, per-stage CPU, emit/delivery rates,
expire rate, queue depth, memory. No success claims on avg FPS/throughput.

## Cautions

- Format-1 path bit-identical; strict mode = forced format 1.
- `pend_format` returns 1|2; version int is migration hook for future v3.
- OR-across-sides `capped` semantics preserved (existing behavior, flagged).
- All-double serialization kept for spec simplicity (typed fields = future 2×).
- Exc uses ABSOLUTE stackVal overrides (delta encoding deferred).
- Site/wasm files untouched (other agent owns them).
