// raid.js — JavaScript port of the RAID Engine read path (engine/src/raid.cpp
// + raid_chart.cpp). Implements the .raid v1/v2 decoder: header, chunk index,
// deflate sections (via DecompressionStream), pattern table, op-stream
// expansion (literals, pattern instances, groups, bursts) and the streaming
// pump used by `streamtest`/`bench`.
//
// Fidelity notes:
//  - int64 fields are JS Numbers: exact to 2^53 (~285 years of microseconds),
//    beyond what any real chart reaches.
//  - The Phase-D compiled op cache is an optimization only; this port always
//    uses the reference emitOps path, which produces identical output.
//  - Prefetch is synchronous (single-threaded): warmChunks decodes ahead into
//    the same LRU the pump reads, matching ChartStream's coverage semantics.

const K_HEADER_SIZE = 128;
const K_INDEX_ENTRY_SIZE = 56;
const K_VERSION = 2;
const K_MIN_VERSION = 1;
const K_MAX_CHUNK_EXPAND = 4194304; // 1 << 22
const K_MAX_DEPTH = 8;
const K_FIELD_BOUND = 1099511627776; // 1 << 40
const K_MAX_ASSETS = 256;
const K_MAX_ASSET_BYTES = 512 * 1048576;

const INT64_MIN = -9223372036854775808;
const INT64_MAX = 9223372036854775807;

const OP_LITERAL_ABS = 0;
const OP_LITERAL_REL = 1;
const OP_PATTERN = 2;
const OP_GROUP = 3;
const OP_BURST = 4;

const ASSETS_MAGIC = [0x52, 0x41, 0x49, 0x44, 0x41, 0x53, 0x53, 0x54]; // "RAIDASST"
const ASSETS_FOOTER_SIZE = 24;

// ---------------------------------------------------------------- crc32 --

const CRC_TABLE = (() => {
    const t = new Uint32Array(256);
    for (let i = 0; i < 256; ++i) {
        let c = i;
        for (let k = 0; k < 8; ++k) c = (c & 1) ? 0xEDB88320 ^ (c >>> 1) : c >>> 1;
        t[i] = c >>> 0;
    }
    return t;
})();

export function crc32(bytes) {
    let c = 0xFFFFFFFF;
    for (let i = 0; i < bytes.length; ++i)
        c = CRC_TABLE[(c ^ bytes[i]) & 0xFF] ^ (c >>> 8);
    return (c ^ 0xFFFFFFFF) >>> 0;
}

// ------------------------------------------------------------ inflate -----

// miniz mz_compress2 emits zlib (RFC 1950) streams; DecompressionStream
// 'deflate' expects exactly that wrapper.
async function inflate(src, rawSize) {
    const ds = new DecompressionStream('deflate');
    const stream = new Blob([src]).stream().pipeThrough(ds);
    const buf = await new Response(stream).arrayBuffer();
    if (buf.byteLength !== rawSize)
        throw new Error('section decompression failed');
    return new Uint8Array(buf);
}

// ------------------------------------------------------------ byte I/O ----

class Cur {
    constructor(buf, off = 0, len = buf.length - off) {
        this.b = buf;
        this.p = off;
        this.end = off + len;
        this.ok = true;
    }
    u8() {
        if (this.p >= this.end) { this.ok = false; return 0; }
        return this.b[this.p++];
    }
    u16() { return this.u8() | (this.u8() << 8); }
    u32() { return (this.u16() | (this.u16() << 16)) >>> 0; }
    u64() { return this.u32() + this.u32() * 4294967296; }
    i64() {
        const v = this.u64();
        return v >= 9223372036854775808 ? v - 18446744073709551616 : v;
    }
    var() {
        if (this.p >= this.end) { this.ok = false; return 0; }
        let c = this.b[this.p];
        if (!(c & 0x80)) { ++this.p; return c; }
        let v = c & 0x7F, s = 7;
        ++this.p;
        for (;;) {
            if (this.p >= this.end) { this.ok = false; return 0; }
            c = this.b[this.p++];
            v += (c & 0x7F) * Math.pow(2, s);
            if (!(c & 0x80)) return v;
            s += 7;
            if (s > 63) { this.ok = false; return 0; }
        }
    }
    zig() {
        const v = this.var();
        return (v & 1) ? -(v + 1) / 2 : v / 2;
    }
    skip(n) {
        if (this.end - this.p < n) { this.ok = false; return false; }
        this.p += n;
        return true;
    }
}

// ------------------------------------------------------------ helpers -----

function satSub(w, s) {
    if (s > 0) return w < INT64_MIN + s ? INT64_MIN : w - s;
    if (s < 0) return w > INT64_MAX + s ? INT64_MAX : w - s;
    return w;
}
function satInc(a) { return a === INT64_MAX ? a : a + 1; }
function floorDiv64(a, b) {
    let q = Math.trunc(a / b);
    if (a % b < 0) --q;
    return q;
}
function ceilDiv64(a, b) {
    let q = Math.trunc(a / b);
    if (a % b > 0) ++q;
    return q;
}

function lowerBoundTime(arr, v) {
    let lo = 0, hi = arr.length;
    while (lo < hi) {
        const mid = (lo + hi) >> 1;
        if (arr[mid].timeUs < v) lo = mid + 1; else hi = mid;
    }
    return lo;
}

function newEvent() {
    return { timeUs: 0, lengthUs: 0, pitch: -1, lane: 0, side: 0,
             kind: 0, flags: 0, type: 0, stack: 1 };
}

// ------------------------------------------------------------ emit core ---

function emitOne(eo, e, seqIdx) {
    eo.out.push(e);
    if (eo.indices) eo.indices.push(eo.indexBase + seqIdx);
}

function emitLiteral(cur, relative, pat, ctx, eo, err) {
    if (!relative) eo.sawAbsLiteral = true;
    const n = cur.u32();
    if (!cur.ok || n === 0 || n > (1 << 24)) { err.s = 'bad literal count'; return false; }
    const tmp = new Array(n);
    let t = relative ? ctx.timeBase : 0;
    if (relative) {
        const d = cur.var();
        if (d > INT64_MAX || (t >= 0 && d > INT64_MAX - t)) { err.s = 'time overflow'; return false; }
        t += d;
    } else {
        t = cur.zig();
    }
    if (!cur.ok) { err.s = 'truncated literal'; return false; }
    if (t < 0) { err.s = 'negative event time'; return false; }
    for (let k = 0; k < n; ++k) tmp[k] = newEvent();
    tmp[0].timeUs = t;
    for (let k = 1; k < n; ++k) {
        const d = cur.var();
        if (!cur.ok) { err.s = 'truncated literal'; return false; }
        if (d > INT64_MAX || (t >= 0 && d > INT64_MAX - t)) { err.s = 'time overflow'; return false; }
        t += d;
        tmp[k].timeUs = t;
    }
    const unclipped = ctx.clipLo === INT64_MIN && ctx.clipHi === INT64_MAX;
    let kept = n;
    if (!unclipped) {
        kept = 0;
        for (let k = 0; k < n; ++k)
            kept += (tmp[k].timeUs >= ctx.clipLo && tmp[k].timeUs < ctx.clipHi) ? 1 : 0;
    }
    if (eo.produced + kept > eo.limit) { err.s = 'chunk expands beyond its declared size'; return false; }
    for (let k = 0; k < n; ++k) {
        const v = cur.var();
        if (!cur.ok || v > 0xFFFFFFFF) { err.s = 'truncated literal'; return false; }
        tmp[k].lengthUs = v;
    }
    for (let k = 0; k < n; ++k) {
        const p = cur.zig();
        if (!cur.ok || p < -K_FIELD_BOUND || p > K_FIELD_BOUND) { err.s = 'pitch out of range'; return false; }
        const pv = relative ? (pat && pat.hasPitch ? ctx.pitchBase + p : -1) : p - 1;
        if (pv < -1 || pv > 0x0FFFFFFF) { err.s = 'pitch out of range'; return false; }
        tmp[k].pitch = pv;
    }
    for (let k = 0; k < n; ++k) {
        const l = relative ? cur.zig() : cur.var();
        if (!cur.ok || l < -K_FIELD_BOUND || l > K_FIELD_BOUND) { err.s = 'lane out of range'; return false; }
        const lane = relative ? ctx.laneBase + l : l;
        if (lane < 0 || lane > 255) { err.s = 'lane out of range'; return false; }
        tmp[k].lane = lane;
    }
    for (let k = 0; k < n; ++k) {
        const a = cur.var();
        if (!cur.ok || a > 0x3FF) { err.s = 'bad note attr'; return false; }
        tmp[k].side = a & 1;
        tmp[k].kind = (a >> 1) & 1;
        tmp[k].flags = (a >> 2) & 0xFF;
    }
    for (let k = 0; k < n; ++k) {
        const v = cur.var();
        if (!cur.ok || v > 0xFFFF) { err.s = 'bad note type'; return false; }
        tmp[k].type = v;
    }
    for (let k = 0; k < n; ++k) {
        const v = cur.var();
        if (!cur.ok || v > 0xFFFF) { err.s = 'bad note stack'; return false; }
        tmp[k].stack = v === 0 ? 1 : v;
    }
    let w = n;
    if (!unclipped) {
        w = 0;
        for (let k = 0; k < n; ++k) {
            const e = tmp[k];
            if (e.timeUs < ctx.clipLo || e.timeUs >= ctx.clipHi) continue;
            tmp[w++] = e;
        }
    }
    if (!eo.indices && eo.qLo === INT64_MIN && eo.qHi === INT64_MAX) {
        for (let j = 0; j < w; ++j) eo.out.push(tmp[j]);
    } else {
        const seqBase = eo.produced;
        for (let j = 0; j < w; ++j) {
            const e = tmp[j];
            if (e.timeUs < eo.qLo || e.timeUs >= eo.qHi) continue;
            emitOne(eo, e, seqBase + j);
        }
    }
    eo.produced += kept;
    return true;
}

// Leaf-pattern instance expansion for sliced decode (port of leafTail).
// Returns 0 = emitted, 1 = caller should use the reference per-repeat loop,
// -1 = hard error.
function leafTail(pat, absLit, unit, reps, ctx, eo, err) {
    if (absLit) return 1;
    for (let i = 1; i < pat.length; ++i)
        if (pat[i].timeUs < pat[i - 1].timeUs) return 1;
    if (pat.length === 0) return 0;
    const front = pat[0], back = pat[pat.length - 1];

    const runRepeat = (r) => {
        const shift = r * unit;
        if (front.timeUs + shift < 0) { err.s = 'negative event time'; return -1; }
        const kLo = satSub(ctx.clipLo, shift), kHi = satSub(ctx.clipHi, shift);
        const qLo = satSub(eo.qLo, shift), qHi = satSub(eo.qHi, shift);
        const fi = lowerBoundTime(pat, kLo);
        const li = lowerBoundTime(pat, kHi);
        const kept = li - fi;
        if (eo.produced + kept > eo.limit) {
            err.s = 'chunk expands beyond its declared size';
            return -1;
        }
        const repBase = eo.produced;
        if (kept && qLo < qHi) {
            // Emit the kept events inside the (shifted) playback window.
            for (let i = fi; i < li; ++i) {
                const e0 = pat[i];
                if (e0.timeUs < qLo || e0.timeUs >= qHi) continue;
                const e = Object.assign({}, e0);
                e.timeUs += shift;
                emitOne(eo, e, repBase + (i - fi));
            }
        }
        eo.produced += kept;
        return 0;
    };

    if (unit > 0 && reps > 0) {
        const L = pat.length;
        if (front.timeUs < 0) { err.s = 'negative event time'; return -1; }
        const eLo = ceilDiv64(satSub(eo.qLo, back.timeUs), unit);
        const eHi = satInc(floorDiv64(satSub(satSub(eo.qHi, 1), front.timeUs), unit));
        const cLo = ceilDiv64(satSub(ctx.clipLo, back.timeUs), unit);
        const cHi = satInc(floorDiv64(satSub(satSub(ctx.clipHi, 1), front.timeUs), unit));
        const clampR = (v) => v < 0 ? 0 : (v > reps ? reps : v);
        const rLo = clampR(Math.max(eLo, cLo));
        let rHi = clampR(Math.min(eHi, cHi));
        if (rHi < rLo) rHi = rLo;

        const keptSum = (a, b) => {
            if (b <= a || L === 0) return 0;
            if (ctx.clipLo === INT64_MIN && ctx.clipHi === INT64_MAX)
                return (b - a) * L;
            let sum = 0;
            for (const e of pat) {
                const lo = ceilDiv64(satSub(ctx.clipLo, e.timeUs), unit);
                const hi = ceilDiv64(satSub(ctx.clipHi, e.timeUs), unit);
                const l = Math.max(lo, a), h = Math.min(hi, b);
                if (h > l) sum += h - l;
            }
            return sum;
        };

        let skipped = keptSum(0, rLo);
        if (eo.produced + skipped > eo.limit) {
            err.s = 'chunk expands beyond its declared size';
            return -1;
        }
        eo.produced += skipped;
        for (let r = rLo; r < rHi; ++r) {
            if (runRepeat(r) < 0) return -1;
        }
        skipped = keptSum(rHi, reps);
        if (eo.produced + skipped > eo.limit) {
            err.s = 'chunk expands beyond its declared size';
            return -1;
        }
        eo.produced += skipped;
        return 0;
    }

    for (let r = 0; r < reps; ++r)
        if (runRepeat(r) < 0) return -1;
    return 0;
}

function emitLeafCached(env, child, unit, reps, anchor, pitchDelta, laneDelta,
                        ctx, depth, eo, err) {
    const pat = [];
    const pe = { out: pat, produced: 0, limit: K_MAX_CHUNK_EXPAND,
                 qLo: INT64_MIN, qHi: INT64_MAX, indices: null,
                 indexBase: 0, sawAbsLiteral: false };
    const pc = { timeBase: ctx.timeBase + anchor,
                 pitchBase: ctx.pitchBase + pitchDelta,
                 laneBase: ctx.laneBase + laneDelta,
                 clipLo: INT64_MIN, clipHi: INT64_MAX };
    const cc = new Cur(env.blob, child.off, child.len);
    if (!emitOps(cc, env, child, pc, depth + 1, pe, err)) {
        if (err.s === 'chunk expands beyond its declared size') {
            err.s = null;
            return 1;
        }
        return -1;
    }
    return leafTail(pat, pe.sawAbsLiteral, unit, reps, ctx, eo, err);
}

function checkInst(env, child, reps, anchor, pitchDelta, laneDelta, limit, err) {
    if (!env.pats || child === undefined) { err.s = 'bad pattern id'; return false; }
    if (child.len < 4 || child.off > env.blob.length ||
        child.len > env.blob.length - child.off ||
        child.spanUs > (1125899906842624) ||
        (child.spanUs && reps > (1125899906842624) / child.spanUs) ||
        anchor < -(1125899906842624) || anchor > (1125899906842624) ||
        pitchDelta < -K_FIELD_BOUND || pitchDelta > K_FIELD_BOUND ||
        laneDelta < -K_FIELD_BOUND || laneDelta > K_FIELD_BOUND) {
        err.s = 'pattern transform out of range ' + JSON.stringify(
            { len: child.len, off: child.off, blob: env.blob.length, spanUs: child.spanUs,
              reps, anchor, pitchDelta, laneDelta, limit });
        return false;
    }
    if (reps > limit) { err.s = 'pattern repeat count too large'; return false; }
    return true;
}

function emitOps(cur, env, pat, ctx, depth, eo, err) {
    if (depth > K_MAX_DEPTH) { err.s = 'pattern nesting too deep'; return false; }
    const opCount = cur.u32();
    if (!cur.ok || opCount > (1 << 22)) { err.s = 'bad op count'; return false; }
    for (let o = 0; o < opCount; ++o) {
        const kind = cur.u8();
        if (!cur.ok) { err.s = 'truncated op'; return false; }
        if (kind === OP_LITERAL_ABS) {
            if (!emitLiteral(cur, false, null, ctx, eo, err)) return false;
        } else if (kind === OP_LITERAL_REL) {
            if (!pat) { err.s = 'relative literal outside a pattern'; return false; }
            if (!emitLiteral(cur, true, pat, ctx, eo, err)) return false;
        } else if (kind === OP_PATTERN) {
            const pid = cur.u32();
            const reps = cur.u32();
            const anchor = cur.zig();
            const pitchDelta = cur.zig();
            const laneDelta = cur.zig();
            if (!cur.ok) { err.s = 'truncated pattern op'; return false; }
            if (!env.pats || pid >= env.pats.length) { err.s = 'bad pattern id'; return false; }
            const child = env.pats[pid];
            if (!checkInst(env, child, reps, anchor, pitchDelta, laneDelta, eo.limit, err)) return false;
            let done = false;
            if (reps && env.uniform && pid < env.uniform.length && env.uniform[pid]) {
                const rc = emitLeafCached(env, child, child.spanUs, reps,
                                          anchor, pitchDelta, laneDelta,
                                          ctx, depth, eo, err);
                if (rc < 0) return false;
                done = (rc === 0);
            }
            if (!done)
                for (let r = 0; r < reps; ++r) {
                    const sub = { timeBase: ctx.timeBase + anchor + r * child.spanUs,
                                  pitchBase: ctx.pitchBase + pitchDelta,
                                  laneBase: ctx.laneBase + laneDelta,
                                  clipLo: ctx.clipLo, clipHi: ctx.clipHi };
                    const cc = new Cur(env.blob, child.off, child.len);
                    if (!emitOps(cc, env, child, sub, depth + 1, eo, err)) return false;
                }
        } else if (kind === OP_BURST) {
            const pid = cur.u32();
            const reps = cur.u32();
            const anchor = cur.zig();
            const pitchDelta = cur.zig();
            const laneDelta = cur.zig();
            const stride = cur.zig();
            if (!cur.ok) { err.s = 'truncated burst op'; return false; }
            if (!env.pats || pid >= env.pats.length) { err.s = 'bad pattern id'; return false; }
            const child = env.pats[pid];
            if (!checkInst(env, child, reps, anchor, pitchDelta, laneDelta, eo.limit, err)) return false;
            if (!(stride >= 0 && stride <= K_FIELD_BOUND) ||
                (stride && reps > (1125899906842624) / stride)) {
                err.s = 'pattern transform out of range';
                return false;
            }
            let done = false;
            if (reps && env.uniform && pid < env.uniform.length && env.uniform[pid]) {
                const rc = emitLeafCached(env, child, stride, reps,
                                          anchor, pitchDelta, laneDelta,
                                          ctx, depth, eo, err);
                if (rc < 0) return false;
                done = (rc === 0);
            }
            if (!done)
                for (let r = 0; r < reps; ++r) {
                    const sub = { timeBase: ctx.timeBase + anchor + r * stride,
                                  pitchBase: ctx.pitchBase + pitchDelta,
                                  laneBase: ctx.laneBase + laneDelta,
                                  clipLo: ctx.clipLo, clipHi: ctx.clipHi };
                    const cc = new Cur(env.blob, child.off, child.len);
                    if (!emitOps(cc, env, child, sub, depth + 1, eo, err)) return false;
                }
        } else if (kind === OP_GROUP) {
            const nEnt = cur.u32();
            if (!cur.ok || nEnt === 0 || nEnt > 4096) { err.s = 'bad group count'; return false; }
            const ents = [];
            for (let i = 0; i < nEnt; ++i) {
                const pid = cur.u32();
                const reps = cur.u32();
                const anchor = cur.zig(), pd = cur.zig(), ld = cur.zig();
                const lo = cur.zig(), hi = cur.zig();
                if (!cur.ok) { err.s = 'truncated group op'; return false; }
                if (!env.pats || pid >= env.pats.length) { err.s = 'bad pattern id'; return false; }
                const child = env.pats[pid];
                if (!checkInst(env, child, reps, anchor, pd, ld, eo.limit, err)) return false;
                if (lo > hi) { err.s = 'pattern transform out of range'; return false; }
                ents.push({ child, pid, reps, anchor, pd, ld, lo, hi });
            }
            const budget = eo.limit - eo.produced;
            const arena = [];
            const partOff = new Array(ents.length), partCnt = new Array(ents.length);
            let total = 0;
            for (let i = 0; i < ents.length; ++i) {
                const ge = ents[i];
                const start = arena.length;
                const sub = { out: arena, produced: 0, limit: budget,
                              qLo: INT64_MIN, qHi: INT64_MAX, indices: null,
                              indexBase: 0, sawAbsLiteral: false };
                let done = false;
                if (ge.reps && env.uniform && ge.pid < env.uniform.length && env.uniform[ge.pid]) {
                    const gctx = { timeBase: ctx.timeBase, pitchBase: ctx.pitchBase,
                                   laneBase: ctx.laneBase, clipLo: ge.lo, clipHi: ge.hi };
                    const rc = emitLeafCached(env, ge.child, ge.child.spanUs, ge.reps,
                                              ge.anchor, ge.pd, ge.ld, gctx, depth, sub, err);
                    if (rc < 0) return false;
                    done = (rc === 0);
                }
                if (!done)
                    for (let r = 0; r < ge.reps; ++r) {
                        const sctx = { timeBase: ctx.timeBase + ge.anchor + r * ge.child.spanUs,
                                       pitchBase: ctx.pitchBase + ge.pd,
                                       laneBase: ctx.laneBase + ge.ld,
                                       clipLo: ge.lo, clipHi: ge.hi };
                        const cc = new Cur(env.blob, ge.child.off, ge.child.len);
                        if (!emitOps(cc, env, ge.child, sctx, depth + 1, sub, err)) return false;
                    }
                partOff[i] = start;
                partCnt[i] = arena.length - start;
                total += sub.produced;
                if (total > budget) { err.s = 'chunk expands beyond its declared size'; return false; }
            }
            // k-way merge by (timeUs, part index) — binary min-heap.
            const heap = [];
            const hcmp = (a, b) => a.t - b.t || a.i - b.i;
            const hpush = (it) => {
                heap.push(it);
                let c = heap.length - 1;
                while (c > 0) {
                    const p = (c - 1) >> 1;
                    if (hcmp(heap[p], heap[c]) <= 0) break;
                    [heap[p], heap[c]] = [heap[c], heap[p]];
                    c = p;
                }
            };
            const hpop = () => {
                const top = heap[0], last = heap.pop();
                if (heap.length) {
                    heap[0] = last;
                    let c = 0;
                    for (;;) {
                        const l = 2 * c + 1, r = l + 1;
                        let m = c;
                        if (l < heap.length && hcmp(heap[l], heap[m]) < 0) m = l;
                        if (r < heap.length && hcmp(heap[r], heap[m]) < 0) m = r;
                        if (m === c) break;
                        [heap[m], heap[c]] = [heap[c], heap[m]];
                        c = m;
                    }
                }
                return top;
            };
            const pos = new Array(ents.length).fill(0);
            for (let i = 0; i < ents.length; ++i)
                if (partCnt[i]) hpush({ t: arena[partOff[i]].timeUs, i });
            const gBase = eo.produced;
            let mergePos = 0;
            while (heap.length) {
                const { i } = hpop();
                const e = arena[partOff[i] + pos[i]++];
                if (e.timeUs >= eo.qLo && e.timeUs < eo.qHi)
                    emitOne(eo, e, gBase + mergePos);
                ++mergePos;
                if (pos[i] < partCnt[i])
                    hpush({ t: arena[partOff[i] + pos[i]].timeUs, i });
            }
            eo.produced += total;
        } else {
            err.s = 'unknown op kind';
            return false;
        }
    }
    return cur.ok;
}

// ------------------------------------------------- pattern section scans --

function skipInstFields(cur, zigCount, err) {
    cur.u32(); cur.u32();
    for (let i = 0; i < zigCount; ++i) cur.var();
    if (!cur.ok) { err.s = 'truncated pattern op'; return false; }
    return true;
}

// scanPatternOps: hasInst + literal event/note counts physically stored.
function scanPatternOps(cur, err) {
    const res = { hasInst: false, ev: 0, notes: 0 };
    const opCount = cur.u32();
    if (!cur.ok || opCount > (1 << 22)) { err.s = 'bad op count'; return null; }
    for (let o = 0; o < opCount; ++o) {
        const kind = cur.u8();
        if (!cur.ok) { err.s = 'truncated op'; return null; }
        if (kind === OP_LITERAL_ABS || kind === OP_LITERAL_REL) {
            const n = cur.u32();
            if (!cur.ok || n === 0 || n > (1 << 24)) { err.s = 'bad literal count'; return null; }
            for (let k = 0; k < n; ++k) { cur.var(); if (!cur.ok) { err.s = 'truncated literal'; return null; } }
            for (let col = 0; col < 5; ++col)
                for (let k = 0; k < n; ++k) { cur.var(); if (!cur.ok) { err.s = 'truncated literal'; return null; } }
            for (let k = 0; k < n; ++k) {
                const s = cur.var();
                if (!cur.ok) { err.s = 'truncated literal'; return null; }
                res.notes += s ? s : 1;
            }
            res.ev += n;
        } else if (kind === OP_PATTERN) {
            res.hasInst = true;
            if (!skipInstFields(cur, 3, err)) return null;
        } else if (kind === OP_BURST) {
            res.hasInst = true;
            if (!skipInstFields(cur, 4, err)) return null;
        } else if (kind === OP_GROUP) {
            res.hasInst = true;
            const nEnt = cur.u32();
            if (!cur.ok || nEnt === 0 || nEnt > 4096) { err.s = 'bad group count'; return null; }
            for (let i = 0; i < nEnt; ++i) {
                cur.u32(); cur.u32();
                for (let z = 0; z < 5; ++z) cur.var();
                if (!cur.ok) { err.s = 'truncated group op'; return null; }
            }
        } else {
            err.s = 'unknown op kind';
            return null;
        }
    }
    return cur.ok ? res : null;
}

// scanPatternGroupInfo: group ops + child pids for the uniform-shift proof.
function scanPatternGroupInfo(cur, err) {
    const res = { hasGroup: false, refs: [] };
    const opCount = cur.u32();
    if (!cur.ok || opCount > (1 << 22)) { err.s = 'bad op count'; return null; }
    for (let o = 0; o < opCount; ++o) {
        const kind = cur.u8();
        if (!cur.ok) { err.s = 'truncated op'; return null; }
        if (kind === OP_LITERAL_ABS || kind === OP_LITERAL_REL) {
            const n = cur.u32();
            if (!cur.ok || n === 0 || n > (1 << 24)) { err.s = 'bad literal count'; return null; }
            for (let k = 0; k < n; ++k) { cur.var(); if (!cur.ok) { err.s = 'truncated literal'; return null; } }
            for (let col = 0; col < 6; ++col)
                for (let k = 0; k < n; ++k) { cur.var(); if (!cur.ok) { err.s = 'truncated literal'; return null; } }
        } else if (kind === OP_PATTERN || kind === OP_BURST) {
            const pid = cur.u32();
            cur.u32();
            const zig = kind === OP_PATTERN ? 3 : 4;
            for (let z = 0; z < zig; ++z) cur.var();
            if (!cur.ok) { err.s = 'truncated pattern op'; return null; }
            res.refs.push(pid);
        } else if (kind === OP_GROUP) {
            res.hasGroup = true;
            const nEnt = cur.u32();
            if (!cur.ok || nEnt === 0 || nEnt > 4096) { err.s = 'bad group count'; return null; }
            for (let i = 0; i < nEnt; ++i) {
                cur.u32(); cur.u32();
                for (let z = 0; z < 5; ++z) cur.var();
                if (!cur.ok) { err.s = 'truncated group op'; return null; }
            }
        } else {
            err.s = 'unknown op kind';
            return null;
        }
    }
    return cur.ok ? res : null;
}

// ------------------------------------------------------------- op walker --

function walkLiteral(cur, relative, ctx, wo, emit, err) {
    const n = cur.u32();
    if (!cur.ok || n === 0 || n > (1 << 24)) { err.s = 'bad literal count'; return false; }
    let t = relative ? ctx.timeBase : 0;
    if (relative) {
        const d = cur.var();
        if (d > INT64_MAX || (t >= 0 && d > INT64_MAX - t)) { err.s = 'time overflow'; return false; }
        t += d;
    } else {
        t = cur.zig();
    }
    if (!cur.ok) { err.s = 'truncated literal'; return false; }
    if (t < 0) { err.s = 'negative event time'; return false; }
    let kept = 0, kFirst = 0, kLast = 0;
    const note = (tt) => {
        if (tt >= ctx.clipLo && tt < ctx.clipHi) {
            if (kept === 0) kFirst = tt;
            kLast = tt;
            ++kept;
        }
    };
    note(t);
    for (let k = 1; k < n; ++k) {
        const d = cur.var();
        if (!cur.ok) { err.s = 'truncated literal'; return false; }
        if (d > INT64_MAX || (t >= 0 && d > INT64_MAX - t)) { err.s = 'time overflow'; return false; }
        t += d;
        note(t);
    }
    if (wo.produced + kept > wo.limit) { err.s = 'chunk expands beyond its declared size'; return false; }
    for (let col = 0; col < 6; ++col)
        for (let k = 0; k < n; ++k) {
            cur.var();
            if (!cur.ok) { err.s = 'truncated literal'; return false; }
        }
    if (emit && kept)
        wo.segs.push({ startUs: kFirst, endUs: kLast, chunk: wo.chunk,
                       kind: 0, count: kept, aux: 0, pitchDelta: 0, laneDelta: 0 });
    wo.produced += kept;
    return true;
}

function walkOps(cur, env, ctx, depth, wo, emit, err) {
    if (depth > K_MAX_DEPTH) { err.s = 'pattern nesting too deep'; return false; }
    const opCount = cur.u32();
    if (!cur.ok || opCount > (1 << 22)) { err.s = 'bad op count'; return false; }
    for (let o = 0; o < opCount; ++o) {
        if (++wo.visits > (1 << 25)) { err.s = 'op log too large'; return false; }
        const kind = cur.u8();
        if (!cur.ok) { err.s = 'truncated op'; return false; }
        if (kind === OP_LITERAL_ABS) {
            if (!walkLiteral(cur, false, ctx, wo, emit, err)) return false;
        } else if (kind === OP_LITERAL_REL) {
            if (depth === 0) { err.s = 'relative literal outside a pattern'; return false; }
            if (!walkLiteral(cur, true, ctx, wo, emit, err)) return false;
        } else if (kind === OP_PATTERN) {
            const pid = cur.u32();
            const reps = cur.u32();
            const anchor = cur.zig();
            const pitchDelta = cur.zig();
            const laneDelta = cur.zig();
            if (!cur.ok) { err.s = 'truncated pattern op'; return false; }
            if (!env.pats || pid >= env.pats.length) { err.s = 'bad pattern id'; return false; }
            const child = env.pats[pid];
            if (child.len < 4 || child.off > env.blob.length ||
                child.len > env.blob.length - child.off ||
                child.spanUs > (1125899906842624) ||
                (child.spanUs && reps > (1125899906842624) / child.spanUs) ||
                anchor < -(1125899906842624) || anchor > (1125899906842624) ||
                pitchDelta < -K_FIELD_BOUND || pitchDelta > K_FIELD_BOUND ||
                laneDelta < -K_FIELD_BOUND || laneDelta > K_FIELD_BOUND) {
                err.s = 'pattern transform out of range';
                return false;
            }
            if (reps > wo.limit) { err.s = 'pattern repeat count too large'; return false; }
            const leaf = !env.hasInst || pid >= env.hasInst.length || env.hasInst[pid] === 0;
            if (leaf && emit) {
                const startUs = ctx.timeBase + anchor;
                let endUs = startUs + reps * child.spanUs;
                if (endUs < startUs) endUs = INT64_MAX;
                wo.segs.push({ startUs, endUs, chunk: wo.chunk,
                               kind: 2, count: pid, aux: reps,
                               pitchDelta, laneDelta });
            }
            const childEmit = emit && !leaf;
            for (let r = 0; r < reps; ++r) {
                const sub = { timeBase: ctx.timeBase + anchor + r * child.spanUs,
                              pitchBase: ctx.pitchBase + pitchDelta,
                              laneBase: ctx.laneBase + laneDelta,
                              clipLo: ctx.clipLo, clipHi: ctx.clipHi };
                const cc = new Cur(env.blob, child.off, child.len);
                if (!walkOps(cc, env, sub, depth + 1, wo, childEmit, err)) return false;
            }
        } else if (kind === OP_BURST) {
            const pid = cur.u32();
            const reps = cur.u32();
            const anchor = cur.zig();
            const pitchDelta = cur.zig();
            const laneDelta = cur.zig();
            const stride = cur.zig();
            if (!cur.ok) { err.s = 'truncated burst op'; return false; }
            if (!env.pats || pid >= env.pats.length) { err.s = 'bad pattern id'; return false; }
            const child = env.pats[pid];
            if (child.len < 4 || child.off > env.blob.length ||
                child.len > env.blob.length - child.off ||
                child.spanUs > (1125899906842624) ||
                (stride && reps > (1125899906842624) / stride) ||
                stride < 0 || stride > K_FIELD_BOUND ||
                anchor < -(1125899906842624) || anchor > (1125899906842624) ||
                pitchDelta < -K_FIELD_BOUND || pitchDelta > K_FIELD_BOUND ||
                laneDelta < -K_FIELD_BOUND || laneDelta > K_FIELD_BOUND) {
                err.s = 'pattern transform out of range';
                return false;
            }
            if (reps > wo.limit) { err.s = 'pattern repeat count too large'; return false; }
            const leaf = !env.hasInst || pid >= env.hasInst.length || env.hasInst[pid] === 0;
            if (leaf && emit && reps) {
                const startUs = ctx.timeBase + anchor;
                let endUs = startUs + (reps - 1) * stride + child.spanUs;
                if (endUs < startUs) endUs = INT64_MAX;
                wo.segs.push({ startUs, endUs, chunk: wo.chunk,
                               kind: 2, count: pid, aux: reps,
                               pitchDelta, laneDelta });
            }
            const childEmit = emit && !leaf;
            for (let r = 0; r < reps; ++r) {
                const sub = { timeBase: ctx.timeBase + anchor + r * stride,
                              pitchBase: ctx.pitchBase + pitchDelta,
                              laneBase: ctx.laneBase + laneDelta,
                              clipLo: ctx.clipLo, clipHi: ctx.clipHi };
                const cc = new Cur(env.blob, child.off, child.len);
                if (!walkOps(cc, env, sub, depth + 1, wo, childEmit, err)) return false;
            }
        } else if (kind === OP_GROUP) {
            const nEnt = cur.u32();
            if (!cur.ok || nEnt === 0 || nEnt > 4096) { err.s = 'bad group count'; return false; }
            for (let i = 0; i < nEnt; ++i) {
                const pid = cur.u32();
                const reps = cur.u32();
                const anchor = cur.zig(), pd = cur.zig(), ld = cur.zig();
                const lo = cur.zig(), hi = cur.zig();
                if (!cur.ok) { err.s = 'truncated group op'; return false; }
                if (!env.pats || pid >= env.pats.length) { err.s = 'bad pattern id'; return false; }
                const child = env.pats[pid];
                if (child.len < 4 || child.off > env.blob.length ||
                    child.len > env.blob.length - child.off ||
                    child.spanUs > (1125899906842624) ||
                    (child.spanUs && reps > (1125899906842624) / child.spanUs) ||
                    anchor < -(1125899906842624) || anchor > (1125899906842624) ||
                    pd < -K_FIELD_BOUND || pd > K_FIELD_BOUND ||
                    ld < -K_FIELD_BOUND || ld > K_FIELD_BOUND ||
                    lo > hi) {
                    err.s = 'pattern transform out of range';
                    return false;
                }
                if (reps > wo.limit) { err.s = 'pattern repeat count too large'; return false; }
                const leaf = !env.hasInst || pid >= env.hasInst.length || env.hasInst[pid] === 0;
                if (leaf && emit) {
                    const startUs = ctx.timeBase + anchor;
                    let endUs = startUs + reps * child.spanUs;
                    if (endUs < startUs) endUs = INT64_MAX;
                    let sStart = Math.max(startUs, lo);
                    let sEnd = Math.min(endUs, hi);
                    if (sEnd < sStart) { sStart = sEnd = startUs; }
                    wo.segs.push({ startUs: sStart, endUs: sEnd,
                                   chunk: wo.chunk,
                                   kind: 2, count: pid, aux: reps,
                                   pitchDelta: pd, laneDelta: ld });
                }
                const childEmit = emit && !leaf;
                for (let r = 0; r < reps; ++r) {
                    const sub = { timeBase: ctx.timeBase + anchor + r * child.spanUs,
                                  pitchBase: ctx.pitchBase + pd,
                                  laneBase: ctx.laneBase + ld,
                                  clipLo: lo, clipHi: hi };
                    const cc = new Cur(env.blob, child.off, child.len);
                    if (!walkOps(cc, env, sub, depth + 1, wo, childEmit, err)) return false;
                }
            }
        } else {
            err.s = 'unknown op kind';
            return false;
        }
    }
    return cur.ok;
}

// payloadHasV2Ops: does a sealed chunk payload's TOP-LEVEL op stream use
// v2 ops (group/burst)? Used for the mislabeled-version warning.
function payloadHasV2Ops(p) {
    if (p.length < 12) return false;
    const cur = new Cur(p, 0, p.length);
    const opCount = cur.u32();
    const opsEnd = p.length - 8;
    for (let o = 0; o < opCount; ++o) {
        if (!cur.ok || cur.p >= opsEnd) return false;
        const kind = cur.u8();
        if (kind === OP_LITERAL_ABS || kind === OP_LITERAL_REL) {
            const n = cur.u32();
            for (let k = 0; k < n * 7; ++k) cur.var();
        } else if (kind === OP_PATTERN) {
            cur.u32(); cur.u32();
            for (let i = 0; i < 3; ++i) cur.var();
        } else if (kind === OP_BURST || kind === OP_GROUP) {
            return true;
        } else {
            return false;
        }
        if (!cur.ok || cur.p > opsEnd) return false;
    }
    return false;
}

// ---------------------------------------------------------------- reader --

export class RaidFile {
    constructor(name, buf) {
        this.name = name;
        this.buf = buf;               // Uint8Array, whole file
        this.info = null;
        this.chunks = [];
        this.fileSize = buf.length;
        this.metaOff = 0; this.metaStored = 0; this.metaRaw = 0;
        this.patOff = 0; this.patStored = 0; this.patRaw = 0;
        this.patternBlob = null;
        this.patterns = null;         // null until loadPatterns()
        this.patHasInst = null;
        this.patUniform = null;
        this.patUniqueEvents = 0;
        this.patUniqueNotes = 0;
        this.patternsLoaded = false;
        this.patternsLoadErr = null;
        this.cache = new Map();       // chunk index -> {events, stamp}
        this.cacheStamp = 0;
        this.cacheEvents = 0;
        // Mirrors Reader::recomputeLimits with a JS-approximated
        // sizeof(Event) of 64 bytes: one chunk decode may materialize at
        // most min(kMaxChunkExpand, budget/events) events; the LRU is
        // bounded by the same budget.
        this.cacheCapEvents = Math.floor((128 * 1048576) / 64);
        this.maxChunkEvents = Math.min(K_MAX_CHUNK_EXPAND, this.cacheCapEvents);
        this.cacheHits = 0; this.cacheMisses = 0;
        this.chunkDecodes = 0; this.bytesDecoded = 0;
        this.chunkV2 = [];            // lazily filled v2 flags per chunk
    }

    err(msg) { const e = { s: msg }; return e; }

    async open() {
        if (this.info) return this.info;
        const b = this.buf;
        if (b.length < K_HEADER_SIZE) throw new Error('short raid header');
        if (b[0] !== 0x52 || b[1] !== 0x41 || b[2] !== 0x49 || b[3] !== 0x44)
            throw new Error('not a raid file');
        const c = new Cur(b, 0, K_HEADER_SIZE);
        c.skip(4);
        const info = {};
        info.version = c.u32();
        info.flags = c.u32();
        c.u32(); c.u32();
        info.logicalEvents = c.u64();
        info.chunkCount = c.u64();
        info.patternCount = c.u64();
        const indexOff = c.u64(), indexSize = c.u64();
        this.metaOff = c.u64(); this.metaStored = c.u64(); this.metaRaw = c.u64();
        this.patOff = c.u64(); this.patStored = c.u64(); this.patRaw = c.u64();
        const storedCrc = c.u32();
        c.u32();
        if (!c.ok) throw new Error('bad raid header');
        if (info.version < K_MIN_VERSION || info.version > K_VERSION)
            throw new Error('unsupported raid version ' + info.version);
        const hz = b.slice(0, K_HEADER_SIZE);
        hz[108] = hz[109] = hz[110] = hz[111] = 0;
        if (crc32(hz) !== storedCrc) throw new Error('raid header checksum mismatch');
        if (info.chunkCount > (64 << 20) || info.patternCount > (1 << 24))
            throw new Error('absurd section count');
        if (indexSize !== info.chunkCount * K_INDEX_ENTRY_SIZE)
            throw new Error('bad chunk index size');
        if (indexOff > this.fileSize || indexSize > this.fileSize - indexOff ||
            this.metaOff > this.fileSize || this.patOff > this.fileSize)
            throw new Error('raid sections outside file');
        // chunk index
        const ic = new Cur(b, indexOff, indexSize);
        this.chunks = new Array(info.chunkCount);
        for (let i = 0; i < info.chunkCount; ++i) {
            this.chunks[i] = {
                firstEvent: ic.u64(),
                firstTimeUs: ic.i64(),
                lastTimeUs: ic.i64(),
                offset: ic.u64(),
                storedSize: ic.u32(),
                rawSize: ic.u32(),
                expanded: ic.u32(),
                opCount: ic.u32(),
                crc: ic.u32(),
                flags: ic.u32(),
            };
        }
        if (!ic.ok) throw new Error('cannot read chunk index');
        let prevLast = INT64_MIN;
        for (const e of this.chunks) {
            if (e.expanded === 0 || e.expanded > K_MAX_CHUNK_EXPAND ||
                e.lastTimeUs < e.firstTimeUs || e.firstTimeUs < prevLast ||
                e.offset > this.fileSize || e.firstTimeUs < 0)
                throw new Error('bad chunk index entry');
            prevLast = e.lastTimeUs;
        }
        this.info = info;
        return info;
    }

    async readSection(off, storedSize, rawSize, compressed) {
        if (rawSize > (512 << 20) || (compressed && storedSize > (512 << 20)))
            throw new Error('section too large');
        if (compressed) {
            const src = this.buf.subarray(off, off + storedSize);
            return await inflate(src, rawSize);
        }
        return this.buf.subarray(off, off + rawSize);
    }

    async loadPatterns() {
        if (this.patternsLoaded) {
            if (this.patternsLoadErr) throw new Error(this.patternsLoadErr);
            return;
        }
        this.patternsLoaded = true;
        try {
            if (this.patRaw === 0) {
                this.patternBlob = new Uint8Array(0);
                this.patterns = [];
                this.patHasInst = [];
                this.patUniform = [];
                return;
            }
            this.patternBlob = await this.readSection(
                this.patOff, this.patStored, this.patRaw, this.patStored !== 0);
            const blob = this.patternBlob;
            const n = blob.length;
            if (n < 8) throw new Error('bad pattern section');
            const want = (blob[n - 4] | (blob[n - 3] << 8) | (blob[n - 2] << 16) |
                          (blob[n - 1] << 24)) >>> 0;
            if (crc32(blob.subarray(0, n - 4)) !== want)
                throw new Error('pattern checksum mismatch');
            const c = new Cur(blob, 0, n - 4);
            const count = c.u32();
            if (!c.ok || count !== this.info.patternCount || count > (1 << 24))
                throw new Error('bad pattern count');
            this.patterns = new Array(count);
            for (let i = 0; i < count; ++i) {
                const p = {
                    spanUs: c.u64(),
                    hasPitch: (c.u8() & 1) !== 0,
                    off: 0, len: 0,
                };
                const opsLen = c.u32();
                if (!c.ok || opsLen < 4 || opsLen > n ||
                    (c.p) + opsLen > n - 4)
                    throw new Error('bad pattern record');
                p.off = c.p;
                p.len = opsLen;
                c.skip(opsLen);
                this.patterns[i] = p;
            }
            if (!c.ok || c.p !== n - 4) throw new Error('trailing pattern data');

            // hasInst + unique stats
            this.patHasInst = new Array(count).fill(0);
            let pev = 0, pnotes = 0;
            const err = this.err(null);
            for (let i = 0; i < count; ++i) {
                const p = this.patterns[i];
                const pc = new Cur(blob, p.off, p.len);
                const r = scanPatternOps(pc, err);
                if (!r) { this.patHasInst[i] = 1; }
                else {
                    this.patHasInst[i] = r.hasInst ? 1 : 0;
                    pev += r.ev;
                    pnotes += r.notes;
                }
            }
            this.patUniqueEvents = pev;
            this.patUniqueNotes = pnotes;

            // uniform-shift proof (no kOpGroup in transitive closure)
            this.patUniform = new Array(count).fill(0);
            {
                const np = count;
                const refs = new Array(np);
                const selfGroup = new Array(np).fill(0);
                let scanOk = true;
                for (let i = 0; i < np && scanOk; ++i) {
                    const p = this.patterns[i];
                    const pc = new Cur(blob, p.off, p.len);
                    const err2 = this.err(null);
                    const r = scanPatternGroupInfo(pc, err2);
                    if (!r) scanOk = false;
                    else { selfGroup[i] = r.hasGroup ? 1 : 0; refs[i] = r.refs; }
                }
                if (scanOk) {
                    const state = new Array(np).fill(0); // 0 unvisited 1 onstack 2 uniform 3 unsafe
                    const st = [];
                    for (let root = 0; root < np; ++root) {
                        if (state[root]) continue;
                        st.push({ pid: root, ri: 0 });
                        state[root] = 1;
                        while (st.length) {
                            const f = st[st.length - 1];
                            if (selfGroup[f.pid]) { state[f.pid] = 3; st.pop(); continue; }
                            const ch = refs[f.pid] || [];
                            if (f.ri < ch.length) {
                                const cc = ch[f.ri];
                                if (cc >= np) { state[f.pid] = 3; st.pop(); continue; }
                                if (state[cc] === 0) {
                                    state[cc] = 1;
                                    st.push({ pid: cc, ri: 0 });
                                    continue;
                                }
                                if (state[cc] === 1 || state[cc] === 3) {
                                    state[f.pid] = 3; st.pop(); continue;
                                }
                                ++f.ri;
                                continue;
                            }
                            state[f.pid] = 2;
                            st.pop();
                        }
                    }
                    for (let i = 0; i < np; ++i) this.patUniform[i] = state[i] === 2 ? 1 : 0;
                }
            }
        } catch (e) {
            this.patternsLoadErr = e.message || String(e);
            throw e;
        }
    }

    env() {
        return { blob: this.patternBlob, pats: this.patterns,
                 hasInst: this.patHasInst, uniform: this.patUniform };
    }

    // Decode one chunk's payload and expand it.
    // opts: {qLo, qHi, wantIndices} — sliced decode when qLo/qHi are set.
    async decodeChunkEnt(e, opts = {}, index = -1) {
        if (e.expanded > this.maxChunkEvents) {
            throw new Error('chunk expands beyond the memory budget');
        }
        const compressed = (e.flags & 1) !== 0;
        const payload = await this.readSection(
            e.offset, compressed ? e.storedSize : 0, e.rawSize, compressed);
        if (payload.length < 12 || crc32(payload) !== e.crc)
            throw new Error('chunk checksum mismatch');
        if (index >= 0) this.chunkV2[index] = payloadHasV2Ops(payload) ? 2 : 1;
        await this.loadPatterns();

        const wantIdx = !!opts.wantIndices;
        const qLo = opts.qLo !== undefined ? opts.qLo : INT64_MIN;
        const qHi = opts.qHi !== undefined ? opts.qHi : INT64_MAX;
        const eo = { out: [], produced: 0, limit: e.expanded,
                     qLo, qHi, indices: wantIdx ? [] : null,
                     indexBase: e.firstEvent, sawAbsLiteral: false };
        const cur = new Cur(payload, 0, payload.length);
        const err = this.err(null);
        const ctx = { timeBase: 0, pitchBase: 0, laneBase: 0,
                      clipLo: INT64_MIN, clipHi: INT64_MAX };
        if (!emitOps(cur, this.env(), null, ctx, 0, eo, err))
            throw new Error(err.s || 'chunk decode failed');
        const declared = cur.u64();
        if (!cur.ok || cur.p !== cur.end || declared !== eo.produced || eo.produced !== e.expanded)
            throw new Error('chunk event count mismatch');
        return { events: eo.out, indices: eo.indices };
    }

    cacheFind(i) { return this.cache.get(i) || null; }

    cacheStore(i, events) {
        const stamp = ++this.cacheStamp;
        while (this.cache.size >= 8192 ||
               this.cacheEvents + events.length > this.cacheCapEvents) {
            // evict oldest stamp
            let oldest = null, oldestStamp = Infinity;
            for (const [k, v] of this.cache)
                if (v.stamp < oldestStamp) { oldestStamp = v.stamp; oldest = k; }
            if (oldest === null) break;
            this.cacheEvents -= this.cache.get(oldest).events.length;
            this.cache.delete(oldest);
        }
        this.cache.set(i, { events, stamp });
        this.cacheEvents += events.length;
    }

    async chunkEvents(i) {
        if (i >= this.chunks.length) throw new Error('chunk index out of range');
        const hit = this.cacheFind(i);
        if (hit) { hit.stamp = ++this.cacheStamp; ++this.cacheHits; return hit.events; }
        ++this.cacheMisses; ++this.chunkDecodes;
        this.bytesDecoded += this.chunks[i].rawSize;
        const r = await this.decodeChunkEnt(this.chunks[i], {}, i);
        if (!this.cacheFind(i)) this.cacheStore(i, r.events);
        return r.events;
    }

    async rangeChunk(i, startUs, endUs, indices) {
        if (i >= this.chunks.length) throw new Error('chunk index out of range');
        const e = this.chunks[i];
        const base = e.firstEvent;
        const hit = this.cacheFind(i);
        if (hit) {
            const out = [];
            const idx = indices ? [] : null;
            for (let k = 0; k < hit.events.length; ++k) {
                const ev = hit.events[k];
                if (ev.timeUs >= endUs) break;
                if (ev.timeUs >= startUs) {
                    out.push(ev);
                    if (idx) idx.push(base + k);
                }
            }
            hit.stamp = ++this.cacheStamp; ++this.cacheHits;
            return { events: out, indices: idx };
        }
        ++this.cacheMisses; ++this.chunkDecodes;
        this.bytesDecoded += e.rawSize;
        const r = await this.decodeChunkEnt(e, {}, i);
        const out = [], idx = indices ? [] : null;
        for (let k = 0; k < r.events.length; ++k) {
            const ev = r.events[k];
            if (ev.timeUs >= endUs) break;
            if (ev.timeUs >= startUs) {
                out.push(ev);
                if (idx) idx.push(base + k);
            }
        }
        if (!this.cacheFind(i)) this.cacheStore(i, r.events);
        return { events: out, indices: idx };
    }

    async decodeChunkSliced(i, qLo, qHi) {
        if (i >= this.chunks.length) throw new Error('chunk index out of range');
        const e = this.chunks[i];
        ++this.cacheMisses; ++this.chunkDecodes;
        this.bytesDecoded += e.rawSize;
        return await this.decodeChunkEnt(e, { qLo, qHi, wantIndices: true }, i);
    }

    async rangeWindowChunk(i, startUs, endUs) {
        if (i >= this.chunks.length) throw new Error('chunk index out of range');
        const hit = this.cacheFind(i);
        if (hit) {
            const e = this.chunks[i];
            const base = e.firstEvent;
            const out = [], idx = [];
            for (let k = 0; k < hit.events.length; ++k) {
                const ev = hit.events[k];
                if (ev.timeUs >= endUs) break;
                if (ev.timeUs >= startUs) { out.push(ev); idx.push(base + k); }
            }
            hit.stamp = ++this.cacheStamp; ++this.cacheHits;
            return { events: out, indices: idx };
        }
        const ce = this.chunks[i];
        const span = ce.lastTimeUs - ce.firstTimeUs;
        const ovLo = Math.max(startUs, ce.firstTimeUs);
        const ovHi = Math.min(endUs, ce.lastTimeUs);
        const mostlyCovered = span > 0 && (ovHi - ovLo) * 2 >= span;
        if (mostlyCovered) {
            const r = await this.rangeChunk(i, startUs, endUs, true);
            return { events: r.events, indices: r.indices };
        }
        return await this.decodeChunkSliced(i, startUs, endUs);
    }

    _windowChunks(startUs, endUs) {
        // first chunk whose lastTimeUs >= startUs
        const chunks = this.chunks;
        let lo = 0, hi = chunks.length;
        while (lo < hi) {
            const mid = (lo + hi) >> 1;
            if (chunks[mid].lastTimeUs >= startUs) hi = mid; else lo = mid + 1;
        }
        const out = [];
        for (let i = lo; i < chunks.length && chunks[i].firstTimeUs < endUs; ++i)
            out.push(i);
        return out;
    }

    async rangeWindow(startUs, endUs) {
        const events = [], indices = [];
        if (endUs <= startUs || this.chunks.length === 0) return { events, indices };
        for (const i of this._windowChunks(startUs, endUs)) {
            const r = await this.rangeWindowChunk(i, startUs, endUs);
            for (let k = 0; k < r.events.length; ++k) {
                events.push(r.events[k]);
                indices.push(r.indices[k]);
            }
        }
        return { events, indices };
    }

    async range(startUs, endUs) {
        const events = [], indices = [];
        if (endUs <= startUs || this.chunks.length === 0) return { events, indices };
        for (const i of this._windowChunks(startUs, endUs)) {
            const r = await this.rangeChunk(i, startUs, endUs, true);
            for (let k = 0; k < r.events.length; ++k) {
                events.push(r.events[k]);
                indices.push(r.indices[k]);
            }
        }
        return { events, indices };
    }

    async opLog(startUs, endUs) {
        const segs = [];
        if (endUs <= startUs || this.chunks.length === 0) return segs;
        for (const i of this._windowChunks(startUs, endUs)) {
            const e = this.chunks[i];
            const compressed = (e.flags & 1) !== 0;
            const payload = await this.readSection(
                e.offset, compressed ? e.storedSize : 0, e.rawSize, compressed);
            if (payload.length < 12 || crc32(payload) !== e.crc)
                throw new Error('chunk checksum mismatch');
            await this.loadPatterns();
            const cur = new Cur(payload, 0, payload.length);
            const wo = { segs, chunk: i, produced: 0, limit: e.expanded, visits: 0 };
            const ctx = { timeBase: 0, pitchBase: 0, laneBase: 0,
                          clipLo: INT64_MIN, clipHi: INT64_MAX };
            const err = this.err(null);
            if (!walkOps(cur, this.env(), ctx, 0, wo, true, err))
                throw new Error(err.s || 'op log failed');
            const declared = cur.u64();
            if (!cur.ok || cur.p !== cur.end || declared !== wo.produced || wo.produced !== e.expanded)
                throw new Error('chunk event count mismatch');
        }
        return segs;
    }

    chunkAtOrBefore(timeUs) {
        const chunks = this.chunks;
        if (!chunks.length) return -1;
        let lo = 0, hi = chunks.length;
        while (lo < hi) {
            const mid = (lo + hi) >> 1;
            if (chunks[mid].firstTimeUs <= timeUs) lo = mid + 1; else hi = mid;
        }
        return lo - 1;
    }

    durationUs() {
        return this.chunks.length ? this.chunks[this.chunks.length - 1].lastTimeUs : 0;
    }

    async chunkPayloadRaw(i) {
        const e = this.chunks[i];
        const compressed = (e.flags & 1) !== 0;
        const out = await this.readSection(
            e.offset, compressed ? e.storedSize : 0, e.rawSize, compressed);
        if (out.length < 12 || crc32(out) !== e.crc)
            throw new Error('chunk checksum mismatch');
        return out;
    }

    async metaJson() {
        if (!this.metaRaw) return '';
        const blob = await this.readSection(
            this.metaOff, this.metaStored, this.metaRaw, this.metaStored !== 0);
        if (blob.length < 4) return '';
        const want = (blob[blob.length - 4] | (blob[blob.length - 3] << 8) |
                     (blob[blob.length - 2] << 16) | (blob[blob.length - 1] << 24)) >>> 0;
        if (crc32(blob.subarray(0, blob.length - 4)) !== want) return '';
        return new TextDecoder().decode(blob.subarray(0, blob.length - 4));
    }

    async uniqueStats() {
        await this.loadPatterns();
        return { events: this.patUniqueEvents, notes: this.patUniqueNotes };
    }

    async embeddedAssets() {
        const out = [];
        const footerPos = this.fileSize >= ASSETS_FOOTER_SIZE
            ? this.fileSize - ASSETS_FOOTER_SIZE : 0;
        if (footerPos < K_HEADER_SIZE) return out;
        const foot = this.buf.subarray(footerPos, footerPos + ASSETS_FOOTER_SIZE);
        for (let i = 0; i < 8; ++i)
            if (foot[i] !== ASSETS_MAGIC[i]) return out;
        const fc = new Cur(foot, 0, foot.length);
        fc.skip(8);
        const aoff = fc.u64();
        const acrc = fc.u32();
        const blobVersion = fc.u32();
        if (!fc.ok || aoff < K_HEADER_SIZE || aoff > footerPos || blobVersion > 1)
            throw new Error('bad assets trailer');
        const blob = this.buf.subarray(aoff, footerPos);
        if (blob.length < 4 || crc32(blob) !== acrc)
            throw new Error('assets checksum mismatch');
        const bc = new Cur(blob, 0, blob.length);
        const count = bc.u32();
        if (count > K_MAX_ASSETS) throw new Error('absurd asset count');
        const dec = new TextDecoder();
        for (let i = 0; i < count; ++i) {
            const a = { name: '', data: null, reference: false, refPath: '' };
            if (blobVersion) {
                const type = bc.u8();
                if (!bc.ok || type > 1) throw new Error('bad assets trailer');
                a.reference = type === 1;
            }
            const nameLen = bc.u32();
            if (!bc.ok || nameLen > 4096 || bc.end - bc.p < nameLen)
                throw new Error('bad assets trailer');
            a.name = dec.decode(blob.subarray(bc.p, bc.p + nameLen));
            bc.p += nameLen;
            const dataSize = bc.u64();
            const cap = a.reference ? 4096 : K_MAX_ASSET_BYTES;
            if (!bc.ok || dataSize > cap || bc.end - bc.p < dataSize)
                throw new Error('bad assets trailer');
            if (a.reference) a.refPath = dec.decode(blob.subarray(bc.p, bc.p + dataSize));
            else a.data = blob.slice(bc.p, bc.p + dataSize);
            bc.p += dataSize;
            out.push(a);
        }
        if (!bc.ok || bc.p !== bc.end) throw new Error('bad assets trailer');
        return out;
    }

    // ChartStream::prefetch equivalent — warms chunks covering
    // [freshLo, endUs) into the LRU. Synchronous.
    async prefetch(startUs, endUs, state) {
        if (this.chunks.length === 0 || endUs <= startUs) return;
        const freshLo = state.covered === null ? startUs : Math.max(startUs, state.covered);
        state.covered = Math.max(state.covered ?? -Infinity, endUs);
        // first chunk with lastTimeUs >= freshLo
        let first = 0, last = this.chunks.length;
        {
            let lo = 0, hi = this.chunks.length;
            while (lo < hi) {
                const mid = (lo + hi) >> 1;
                if (this.chunks[mid].lastTimeUs >= freshLo) hi = mid; else lo = mid + 1;
            }
            first = lo;
        }
        for (let i = first; i < this.chunks.length; ++i) {
            const f = this.chunks[i].firstTimeUs;
            if (f >= endUs) { last = i; break; }
            last = i + 1;
        }
        for (let i = first; i < last; ++i) await this.warmChunk(i);
    }

    async warmChunk(i) {
        if (i >= this.chunks.length) throw new Error('chunk index out of range');
        const e = this.chunks[i];
        if (e.expanded > this.cacheCapEvents) return;
        if (this.cacheFind(i)) { this.cacheFind(i).stamp = ++this.cacheStamp; ++this.cacheHits; return; }
        ++this.cacheMisses; ++this.chunkDecodes;
        this.bytesDecoded += e.rawSize;
        const r = await this.decodeChunkEnt(e, {}, i);
        if (!this.cacheFind(i)) this.cacheStore(i, r.events);
    }
}

// ------------------------------------------------------------- meta parse --

// chartFromMeta equivalent: enough of the raid meta JSON for streamtest/bench.
export function chartFromMeta(metaJson, info) {
    const out = {
        title: '', difficulty: '', opponent: '', player: '', gf: '', stage: '',
        keys: 4, speed: 2.0, lengthMs: 0,
        playerNotes: 0, opponentNotes: 0, rawNoteCount: 0,
        noteTypes: [], tempo: [], focus: [], sections: [],
    };
    if (!metaJson) return out;
    let d;
    try { d = JSON.parse(metaJson); } catch { return out; }
    if (d.raid !== undefined && Number(d.raid) < 1) return out;
    out.title = String(d.title ?? '');
    out.difficulty = String(d.difficulty ?? '');
    out.opponent = String(d.opponent ?? '');
    out.player = String(d.player ?? '');
    out.gf = String(d.gf ?? '');
    out.stage = String(d.stage ?? '');
    out.keys = Number(d.keys ?? 4) || 4;
    out.speed = Number(d.speed ?? 2.0);
    out.lengthMs = Number(d.lengthMs ?? 0);
    out.playerNotes = Number(d.playerNotes ?? 0);
    out.opponentNotes = Number(d.opponentNotes ?? 0);
    out.rawNoteCount = info ? info.logicalEvents : 0;
    if (Array.isArray(d.noteTypes)) out.noteTypes = d.noteTypes.map(String);
    if (Array.isArray(d.tempo))
        out.tempo = d.tempo.map(t => ({ timeMs: Number(t.timeMs ?? 0), bpm: Number(t.bpm ?? 120), beat: Number(t.beat ?? 0) }));
    if (Array.isArray(d.focus))
        out.focus = d.focus.map(t => ({ timeMs: Number(t.timeMs ?? 0), side: Number(t.side ?? 0) }));
    if (Array.isArray(d.sections))
        out.sections = d.sections.map(s => ({ timeMs: Number(s.timeMs ?? 0),
            mustHit: s.mustHit !== false, gf: !!s.gf, alt: !!s.alt,
            beats: Number(s.beats ?? 4), bpm: Number(s.bpm ?? 0) }));
    return out;
}

export async function openChartStream(file) {
    // ChartStream::open equivalent
    await file.open();
    const info = file.info;
    const mj = await file.metaJson();
    const meta = chartFromMeta(mj, info);
    if (meta.lengthMs <= 0) meta.lengthMs = file.durationUs() / 1000.0;
    if (meta.keys <= 0) meta.keys = 4;
    if (!meta.noteTypes.length) meta.noteTypes.push('');
    return meta;
}

// Chart::finalize note pass: drop out-of-range notes, stable sort by
// (time, side, lane), merge same side+lane notes <1 ms apart into stacks
// (stack sum <= 65535), then lengthMs = max(time+length) and stack-weighted
// per-side totals. This is what `verify` reports — the merged note count,
// not the raw logical event count.
export function finalizeNotes(meta, events) {
    const keys = Math.min(9, Math.max(1, meta.keys | 0));
    const notes = [];
    for (const e of events) {
        const time = e.timeUs / 1000;
        if (!Number.isFinite(time) || e.lane >= keys || e.side > 1) continue;
        notes.push({
            time,
            length: Math.max(0, e.lengthUs / 1000),
            side: e.side, lane: e.lane,
            stack: e.stack ? e.stack : 1,
        });
    }
    notes.sort((a, b) => (a.time - b.time) || (a.side - b.side) || (a.lane - b.lane));
    const lastKept = new Map();  // side*keys+lane -> index into clean
    const clean = [];
    for (const n of notes) {
        const slot = n.side * keys + n.lane;
        const lk = lastKept.get(slot);
        if (lk !== undefined) {
            const k = clean[lk];
            if (Math.abs(k.time - n.time) < 1.0 && k.stack + n.stack <= 65535) {
                if (n.length > k.length) k.length = n.length;
                k.stack += n.stack;
                continue;
            }
        }
        lastKept.set(slot, clean.length);
        clean.push(n);
    }
    let lengthMs = 0, playerNotes = 0, opponentNotes = 0;
    for (const n of clean) {
        const end = n.time + Math.max(0, n.length);
        if (end > lengthMs) lengthMs = end;
        if (n.side) playerNotes += n.stack; else opponentNotes += n.stack;
    }
    return { count: clean.length, lengthMs, playerNotes, opponentNotes };
}

// ------------------------------------------------------------------ CLI ---

const fmtU = (v) => String(v);

export async function cmdInfo(file) {
    const lines = [];
    await file.open();
    const info = file.info;
    lines.push(file.name);
    lines.push(`  version        : ${info.version}`);
    lines.push(`  logical events : ${fmtU(info.logicalEvents)}`);
    lines.push(`  chunks         : ${fmtU(info.chunkCount)}`);
    lines.push(`  patterns       : ${fmtU(info.patternCount)}`);
    try {
        const us = await file.uniqueStats();
        lines.push(`  unique notes   : ${fmtU(us.notes)} in ${fmtU(us.events)} stored events (pattern table)`);
    } catch { /* uniqueStats unavailable */ }
    try {
        const packs = await file.embeddedAssets();
        for (const p of packs)
            lines.push(`  ${p.reference ? 'pack ref' : 'embedded pack'}  : ${p.name} (${p.reference ? p.refPath : ''})`);
    } catch { /* no trailer */ }
    lines.push(`  duration       : ${(file.durationUs() / 1000).toFixed(0)} ms`);
    return lines;
}

export async function cmdVerify(file) {
    const lines = [];
    await file.open();
    // loadChart: decode every chunk, then Chart::finalize merges stacked
    // duplicates — the reported count is merged notes, not raw events.
    const events = [];
    for (let i = 0; i < file.info.chunkCount; ++i) {
        const evs = await file.chunkEvents(i);
        for (const e of evs) events.push(e);
    }
    const meta = chartFromMeta(await file.metaJson(), file.info);
    const fin = finalizeNotes(meta, events);
    lines.push(`${file.name}: ${fin.count} notes, title "${meta.title}", ${fin.lengthMs.toFixed(0)} ms`);
    // warnIfMislabeled: chunkPayloadVersion over every chunk. chunkV2 was
    // recorded during decodeChunkEnt; fall back to a raw payload scan.
    const stored = file.info.version;
    let need = K_MIN_VERSION;
    for (let i = 0; i < file.chunks.length; ++i) {
        let v = file.chunkV2[i];
        if (v === undefined) {
            const p = await file.chunkPayloadRaw(i);
            v = payloadHasV2Ops(p) ? K_VERSION : K_MIN_VERSION;
        }
        need = Math.max(need, v);
    }
    if (stored < need) {
        lines.push(`WARNING: File contains v${need} operations but is stamped v${stored}.`);
        lines.push(`Run: raid_engine upgrade "${file.name}"`);
    }
    return lines;
}

export async function cmdWindow(file, startMs, endMs) {
    const lines = [];
    await file.open();
    const lo = startMs * 1000, hi = endMs * 1000;
    const r = await file.range(lo, hi);
    lines.push(`${r.events.length} events in [${startMs}, ${endMs}) ms`);
    for (const e of r.events) {
        const tms = Math.floor(e.timeUs / 1000);
        const frac = e.timeUs - tms * 1000;
        lines.push(`  t=${tms}.${String(frac).padStart(3, '0')} ms lane=${e.lane} side=${e.side} kind=${e.kind} pitch=${e.pitch} len=${e.lengthUs} us type=${e.type} stack=${e.stack}`);
    }
    return lines;
}

export async function cmdMeta(file) {
    await file.open();
    return [(await file.metaJson()) || ''];
}

export async function cmdPatterns(file, startMs, endMs) {
    const lines = [];
    await file.open();
    const lo = startMs !== undefined ? startMs * 1000 : 0;
    const hi = endMs !== undefined ? endMs * 1000 : INT64_MAX;
    const segs = await file.opLog(lo, hi);
    let lits = 0, pats = 0, ppChanges = 0;
    const used = new Set();
    let prevPat = -1;
    for (const s of segs) {
        if (s.kind === 2) {
            ++pats;
            used.add(s.count);
            if (prevPat >= 0 && s.count !== prevPat) ++ppChanges;
            prevPat = s.count;
            lines.push(`  pat#${String(s.count).padEnd(7)} x${String(s.aux).padEnd(5)} chunk ${String(s.chunk).padEnd(4)} [${(s.startUs / 1000).toFixed(1).padStart(11)} - ${(s.endUs / 1000).toFixed(1).padStart(10)} ms]  pitch${s.pitchDelta >= 0 ? '+' : ''}${s.pitchDelta} lane${s.laneDelta >= 0 ? '+' : ''}${s.laneDelta}`);
        } else {
            ++lits;
            prevPat = -1;
            lines.push(`  lit      chunk ${String(s.chunk).padEnd(4)} [${(s.startUs / 1000).toFixed(1).padStart(11)} - ${(s.endUs / 1000).toFixed(1).padStart(10)} ms]  ${s.count} events`);
        }
    }
    lines.push(`  segments: ${segs.length} (${lits} literal runs, ${pats} pattern instances)`);
    lines.push(`  pattern->pattern changes: ${ppChanges}   distinct patterns: ${used.size}`);
    return lines;
}

export async function cmdStacksums(file) {
    const lines = [];
    await file.open();
    let sideP = 0, sideO = 0, events = 0;
    const t0 = performance.now();
    for (let i = 0; i < file.info.chunkCount; ++i) {
        const evs = await file.chunkEvents(i);
        for (const e of evs) {
            ++events;
            const s = e.stack ? e.stack : 1;
            if (e.side === 1) sideP += s; else sideO += s;
        }
    }
    const secs = (performance.now() - t0) / 1000;
    lines.push(`${file.name}: ${events} events -> playerNotes=${sideP} opponentNotes=${sideO} (${secs.toFixed(1)} s)`);
    return lines;
}

// streamtest: the game's feed loop — 60 Hz song clock, 4 s pump window,
// 16 s prefetch, per-10 s event buckets. Reports the ACTUAL decoded totals:
// physical events, stack-weighted notes, and per-side note counts.
export async function cmdStreamtest(file, onProgress) {
    const lines = [];
    const meta = await openChartStream(file);
    lines.push(`${file.name}: ${meta.lengthMs.toFixed(0)} ms, keys ${meta.keys}, P${meta.playerNotes} O${meta.opponentNotes} notes`);
    let fedUs = -1e18, prefetchUs = fedUs;
    const prefetchState = { covered: null };
    let songMs = -300.0;
    const stepMs = 1000.0 / 60.0;
    let total = 0, badLane = 0, stackSum = 0;
    let sidePEvents = 0, sideOEvents = 0, sidePStack = 0, sideOStack = 0;
    const bucket = new Array(48).fill(0);
    const t0 = performance.now();
    let lastProg = 0;
    while (songMs < meta.lengthMs + 5000.0) {
        songMs += stepMs;
        const endUs = Math.max(0.0, songMs + 4000.0) * 1000.0;
        if (endUs > fedUs) {
            const r = await file.rangeWindow(fedUs, endUs);
            for (const e of r.events) {
                ++total;
                if (e.lane >= meta.keys) ++badLane;
                const s = e.stack ? e.stack : 1;
                stackSum += s;
                if (e.side === 1) { ++sidePEvents; sidePStack += s; }
                else { ++sideOEvents; sideOStack += s; }
                const b = Math.min(47, Math.max(0, Math.floor(e.timeUs / 10000000)));
                ++bucket[b];
            }
            fedUs = endUs;
        }
        if (endUs >= prefetchUs) {
            await file.prefetch(endUs, endUs + 16000000, prefetchState);
            prefetchUs = endUs + 8000000;
        }
        if (onProgress && songMs - lastProg > 5000) {
            lastProg = songMs;
            onProgress(Math.min(1, Math.max(0, songMs / meta.lengthMs)),
                       { events: total, notes: stackSum });
            await new Promise(r => setTimeout(r, 0)); // keep UI alive
        }
    }
    const secs = (performance.now() - t0) / 1000;
    lines.push(`fed ${total} events, ${stackSum} stacked notes (${badLane} out-of-range lanes)`);
    lines.push(`actual totals: playerNotes=${sidePStack} opponentNotes=${sideOStack} ` +
               `(${sidePEvents} P events, ${sideOEvents} O events, ${secs.toFixed(1)} s)`);
    if (performance.memory)
        lines.push(`JS heap ${(performance.memory.usedJSHeapSize / 1048576).toFixed(1)} MB`);
    for (let i = 0; i < bucket.length; ++i)
        if (bucket[i]) lines.push(`  ${String(i).padStart(4)}0-${String(i).padStart(4)}s: ${bucket[i]}`);
    return lines;
}

// bench: decode the whole chart through the 60 Hz pump loop, events/sec.
export async function cmdBench(file, jobs) {
    const lines = [];
    const meta = await openChartStream(file);
    lines.push(`${file.name}: ${meta.lengthMs.toFixed(0)} ms, keys ${meta.keys}, P${meta.playerNotes} O${meta.opponentNotes} notes`);
    // warm-up
    await file.rangeWindow(0, 1000000);
    let fedUs = -1e18, prefetchUs = fedUs;
    const prefetchState = { covered: null };
    let songMs = -300.0;
    const stepMs = 1000.0 / 60.0;
    let total = 0;
    const t0 = performance.now();
    while (songMs < meta.lengthMs + 5000.0) {
        songMs += stepMs;
        const endUs = Math.max(0.0, songMs + 4000.0) * 1000.0;
        if (endUs > fedUs) {
            const r = await file.rangeWindow(fedUs, endUs);
            total += r.events.length;
            fedUs = endUs;
        }
        if (endUs >= prefetchUs) {
            await file.prefetch(endUs, endUs + 16000000, prefetchState);
            prefetchUs = endUs + 8000000;
        }
    }
    const sec = (performance.now() - t0) / 1000;
    lines.push(`decoded ${total} events in ${sec.toFixed(3)} s -> ${(total / sec).toFixed(0)} events/s (${(total / sec / 1e6).toFixed(1)}M NPS logical)`);
    return lines;
}
