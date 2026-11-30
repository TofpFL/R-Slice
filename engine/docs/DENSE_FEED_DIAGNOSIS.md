# Dense-Feed Diagnosis — Why ~90% of Pend Records Are Born Expired

Status: **diagnosis complete** (runs 16–22, E404C, hydratasker, 1 GB chunk cache,
`RAID_PLAYSTATE=1 RAID_BOTPLAY=1 RAIDS=1 RAID_PROFILE=1`).
Supersedes the earlier "fedUs starvation / pend-cap backpressure" hypothesis —
the cap was a *throttle*, not the root cause. Design response:
`RUN_DESCRIPTOR_ABI.md`.

## 1. Pipeline recap

```
raid.cpp pattern/literal expansion
  -> pumpPackedNotes -> notePend[side]  (5 doubles/record:
       [timeMs, data=(side?0:4)+lane, lengthMs, stack, uid=eventIndex])
  -> Strumline.updateNotes (every frame, per side)
       -> gh_engine_pend_expire: drop prefix t < max(songStart, hitWindowStart)
          judged band [songStart, hitWindowStart) -> RaidNoteJudge.addExpired
       -> drain loop: deliver t in [hitWindowStart, renderWindowStart]
          -> raidJudge.addRaw / raidGLNotes.addNoteRaw
  -> RaidNoteJudge.batchResolve -> PlayState.raidJudgeRun (aggregate tallies)
```

`hitWindowStart = songPosition - HIT_WINDOW_MS (160 ms)`;
`renderWindowStart = songPosition + renderDistanceMs (~1.6 s)`.
`fed=` in the cache stats block is `eng.fedUs` in **microseconds** — the
emit frontier. `fed - t*1000` is the emit lag.

## 2. Evidence chain

### Run16–17 (emit path change, cache A/B)

- run16 (128 MB cache): `stream=` ~1.8 s/2 s — prefetch lead collapsed to
  ~310 ms, synchronous decode misses dominated.
- run17 (1 GB cache, clean A/B): `stream=` ~200–300 ms/2 s, `lead=` 2482 ms.
  Decode moved to workers; bottleneck shifted downstream to `strum=`/`judge=`.

### Run18–20 (Phase A/B instrumentation)

- `sdrain` ≈ 100% of `strum=`; `jrun` ≈ most of `jresolve`; `smat=0`
  (no sprite materialization on the raw path).
- `ssk` (silently skipped) ≈ 6–10M/2 s — ~90% of drained records were already
  past-due **before Phase B**. Phase B (`gh_engine_pend_expire`, commit
  `4b89444`) moved the skip native and routed the judged band
  `[songStart, hitWindowStart)` to `RaidNoteJudge.addExpired`:
  `ssk=0`, `sexp=3.5–9.4M/2 s`, `sdn+sexp ≈ emit`. Correctness fixed; cost moved.

### Run21 (drain counters: `spre/smid/sres/sall/sbrk/srd/sgate/sf`)

Dense window t≈182–206 s, cap=131 072, per 2 s (t=194 259 representative):

| counter | value | meaning |
|---|---|---|
| `ev` | 10 747 904 | records emitted into notePend |
| `sexp` | 9 858 554 | expired at `pendExpire` (judged band + silent) |
| `sdn` | 889 350 | delivered to judge/GL |
| `ssk` | 0 | in-loop skips (all handled natively) |
| `sres` | 0 | post-drain residual — queues always empty after drain |
| `sf`/`sall` | 9/9 | only 9 updateNotes calls/2 s saw post-expire `pendN>0`; every drain ran to completion |
| `spre`/`smid` | 1.18M / 889k | pre-/post-expire depth summed over those 9 calls (~131k ≈ cap each) |
| `srd` | 14 400 | `renderDistanceMs` sum over drain calls (~1.6 s each) |
| `sdrain` | ~200 ms | ≈ all of `strum=` — expire stack-sum scan over ~10M dropped records |
| `jresolve`/`jrun` | ~240 ms | judge on 889k delivered + ~40k aggregate runs |
| `fed - t` | −138 … −660 ms | emit frontier trails playhead |
| `buf` | 131 072 | notePend saturated at report instant |

Accounting reconciles **exactly**: `sdn + sexp = ev` every window
(889 350 + 9 858 554 = 10 747 904). Every emitted record is either delivered
or expire-judged — no silent drops remain.

### Chart structure probe (`raid_engine window`, t=168.5–168.6 s)

- **450 560 events in 100 ms** (~4.5M/s instantaneous).
- Fields are essentially uniform: `kind=0 len=0 type=0 pitch=-1`, cycling
  `lane=0..3`, `side=0`; `stack` is almost always **65535** (u16 max) with
  occasional variants (57762, 40465, 33279, 45540 …).
- Events cluster at identical/near-identical timestamps (~20–40 µs spacing),
  i.e. massive simultaneous chord-stacks — **not** arithmetic streams.
- `info`: 173 354 427 logical events, 21 073 chunks (~9.8 ms/chunk),
  22 patterns, 206.4 s duration.

### Run22 (cap A/B: `RAID_NOTE_CAP=1048576`, 8×)

| metric (dense, per 2 s) | run21 (131k) | run22 (1M) |
|---|---|---|
| `fed - t` | −138…−660 ms | −184…−640 ms (oscillates) |
| `ev` emit rate | 5.37M/s | **13.7M/s** |
| `sexp` | ~9.9M | ~25.4M |
| `sdn` | ~0.89M | ~2.1M |
| expire fraction | ~92% | **~92% — unchanged** |
| `sdrain` | ~200 ms | ~823 ms |
| `stream=` | ~200 ms | ~1 450 ms spikes |
| `strum=` | ~230 ms | ~900 ms |
| frame EMA | ~2 ms | **~50–66 ms** |
| f99 | ~4 ms | **~100 ms sustained** |

One window (t=204 190) emitted 20.9M records, delivered **zero** — the entire
2 s was born-expired while `stream=` spiked to 1.38 s.

## 3. Root cause

The pend cap was never the binding constraint — it was a *throttle on emit
rate*. With 8× cap, emit ran 2.5× faster and delivered 2.4× more records,
yet the expired fraction stayed ~92% and `fedUs` still trailed the playhead.

The actual mechanism:

1. `fedUs` can only advance as fast as decode+pattern-expand+pend-write
   sustains — measured at roughly song rate (~5.4M records/s) within the
   per-frame pump budget, with burst capacity up to ~13.7M/s when the queue
   has room.
2. The expire boundary `hitWindowStart = songPosition − 160 ms` consumes
   everything older, every frame.
3. Therefore `fedUs` is pinned near `hitWindowStart + capTime`. For
   `fedUs` to produce *live* records it must exceed `hitWindowStart`, i.e.
   run ahead of `songPosition − 160 ms`. Emit throughput only barely exceeds
   song rate, so the frontier hovers at/below the boundary: **records are
   born expired by construction** — ~92% of expanded output is past-due the
   moment it is written.
4. Cost is paid anyway: every record is decoded, expanded, written as 5
   doubles, binary-searched, stack-summed in `pendExpire` (O(expired)
   scan — the residual `sdrain`), then aggregate-judged. The pend queue is
   a ~24–190 ms (cap-dependent) buffer of mostly-dead records.

Raising the cap cannot fix this: it only enlarges the dead buffer and the
expire scan, and converts steady emit into frame-time-spiking bursts
(run22 frame EMA 2 ms → 50–66 ms). The constraint is **per-record CPU
throughput vs. logical event rate**, not queue sizing.

## 4. What this means for the fix

The chart's dense content is *highly regular* — uniform fields, huge
simultaneous stacks (`stack=65535`), micro-interval timestamps — ideally
suited to run descriptors. But it is **not** an arithmetic progression:
same-timestamp multi-lane blocks with per-lane stack variants do not fit a
single `[startMs, intervalMs, count, lane, stack]` template. The descriptor
grammar must cover (a) simultaneous lane×stack blocks and (b) arithmetic
runs, with literals as fallback. See `RUN_DESCRIPTOR_ABI.md` §3.

Secondary findings worth keeping:

- `pendExpire`'s stack-sum loop is O(dropped records); with descriptors it
  becomes O(1) arithmetic-series math — `sdrain`'s dominant residual cost
  disappears for covered records.
- Emit bursts (run22) prove unthrottled expansion is itself a frame-time
  hazard independent of the consumer — descriptor emission must also be
  budgeted per frame.
- `sdn+sexp=ev` reconciliation must be preserved and extended to
  *logical* (stack-weighted) counts in the benchmark plan.
