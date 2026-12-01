// Phase-0 coverage probe v2 for the run-descriptor pend ABI (temporary,
// non-invasive — uses only the public gh_engine_* ABI, no engine changes).
// Streams the emitted per-side pend record flow exactly as Strumline
// would consume it, and classifies every record:
//   BLOCK-eligible : same-timestamp span whose (data,lengthMs) groups all
//                    satisfy: uid arithmetic AND stack in {CONST, ARITH,
//                    CONST+exceptions(sparse)}
//   RUN-eligible   : >=4 consecutive records with constant dt, uniform
//                    (data,lengthMs), arithmetic stack & uid (unchanged)
//   literal        : everything else
// Reports eligible/ineligible counts per side per 10 s section, stack-mode
// breakdown, exception density, and an encoded-elements-per-note estimate
// (descriptor fields + exception entries vs 5 doubles/note literal).
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cmath>
#include <vector>
#include <unordered_map>
#include "engine_abi.h"

namespace {

// Stack modes for a (data,lengthMs) group series.
enum StackMode { SM_LITERAL = 0, SM_CONST = 1, SM_ARITH = 2, SM_EXC = 3 };

struct Group {
    std::vector<double> st;    // stack series (integral values)
    std::vector<double> uid;   // uid series
    int count() const { return int(st.size()); }
};

struct SideStats {
    static const int SECT = 64;
    double total[SECT] = {};
    double blockOk[SECT] = {};
    double runOk[SECT] = {};
    double unionOk[SECT] = {};
    double excEntries[SECT] = {};   // exception slots emitted for covered groups
    double descFields[SECT] = {};   // descriptor header slots for covered groups
    double modeConst[SECT] = {}, modeArith[SECT] = {}, modeExc[SECT] = {};
    double failUid[SECT] = {};      // notes in groups failing uid arithmetic
    double failStack[SECT] = {};    // notes in groups with no stack mode
    double failShape[SECT] = {};    // span-level failures (non-uniform etc.)
    int sectOf(double t) const { int s = int(t / 10000.0); return s < SECT ? s : SECT - 1; }
};

// Classify a group's stack series. Returns mode; *exc = deviation count for
// SM_EXC (exceptions beyond the dominant const base).
StackMode classifyStack(const Group& g, int* exc)
{
    int n = g.count();
    *exc = 0;
    if (n == 0) return SM_LITERAL;
    // CONST / dominant-value pass
    std::unordered_map<long long, int> freq;
    freq.reserve(16);
    long long bestKey = 0; int bestN = 0;
    for (double v : g.st)
    {
        long long k = (long long)v;
        int c = ++freq[k];
        if (c > bestN) { bestN = c; bestKey = k; }
    }
    int dev = n - bestN;
    // ARITH pass: st[i] = st0 + i*step (step from first two distinct? use
    // first->second element; verify all). Only meaningful if not already const.
    bool arith = n >= 2;
    double step = 0;
    if (arith)
    {
        step = g.st[1] - g.st[0];
        for (int i = 2; i < n; ++i)
            if (std::fabs(g.st[i] - (g.st[0] + i * step)) > 1e-6) { arith = false; break; }
    }
    if (bestN == n) return SM_CONST;
    if (arith) return SM_ARITH;
    // EXC: dominant const base + sparse deviations. Threshold: exceptions
    // must cost less than literal — allow up to 1/8 of records, min 4.
    if (dev <= std::max(4, n / 8)) { *exc = dev; return SM_EXC; }
    return SM_LITERAL;
}

// uid piecewise-arithmetic: count maximal segments where
// uid[i] = uid[segStart] + (i-segStart)*step. Dense groups show ~1 jump
// per ~44 records (inter-source index gaps), so a segment list — not a
// single arithmetic fit — is the right model. Returns segment count.
int uidSegments(const Group& g)
{
    int n = g.count();
    if (n < 3) return n; // 0,1,2 records need no segment table
    int segs = 1;
    int start = 0;
    double step = g.uid[1] - g.uid[0];
    for (int i = 2; i < n; ++i)
    {
        double expect = g.uid[start] + (i - start) * step;
        if (std::fabs(g.uid[i] - expect) > 1e-6)
        {
            // close segment; new segment starts at i-1 so it has two
            // points to define its own step (i-1 matched old seg, i is new)
            segs++;
            start = i - 1;
            step = g.uid[i] - g.uid[i - 1];
            // recheck current i against new segment trivially true
        }
    }
    return segs;
}

static const int UID_SEG_MAX = 8; // eligibility cap on uid segments/group

struct BlockAnalyzer {
    double t = -1;
    std::vector<double> rec;  // 5-stride, current timestamp span
    SideStats& st;

    // RUN state persists across block boundaries
    bool runLive = false;
    double rt0 = 0, rdt = 0, ruid0 = 0, rstack0 = 0;
    double ruidStep = 0, rstackStep = 0;
    int rcount = 0;
    bool rStackArith = true, rUidArith = true;
    double rData = -1, rLen = -1;
    double rLastT = 0, rLastUid = 0, rLastStack = 0;
    std::vector<char> recBlockOk;

    explicit BlockAnalyzer(SideStats& s) : st(s) {}

    void feedRunCandidate(double tm, double data, double len, double stack, double uid)
    {
        if (!runLive)
        {
            runLive = true; rcount = 1;
            rt0 = tm; rdt = 0; ruid0 = uid; rstack0 = stack;
            ruidStep = rstackStep = 0;
            rData = data; rLen = len; rStackArith = rUidArith = true;
            rLastT = tm; rLastUid = uid; rLastStack = stack;
            return;
        }
        double ndt = tm - rLastT;
        bool ext = false;
        if (rcount == 1)
        {
            if (data == rData && len == rLen && ndt > 0)
            {
                rdt = ndt;
                ruidStep = uid - ruid0;
                rstackStep = stack - rstack0;
                ext = true;
            }
        }
        else
        {
            double expect = rt0 + (rcount) * rdt;
            if (std::fabs(tm - expect) < 1e-6 && data == rData && len == rLen)
                ext = true;
        }
        if (ext)
        {
            double eu = ruid0 + rcount * ruidStep;
            double es = rstack0 + rcount * rstackStep;
            if (std::fabs(uid - eu) > 1e-6) rUidArith = false;
            if (std::fabs(stack - es) > 1e-6) rStackArith = false;
            rcount++;
            rLastT = tm; rLastUid = uid; rLastStack = stack;
            return;
        }
        closeRun();
        runLive = true; rcount = 1;
        rt0 = tm; rdt = 0; ruid0 = uid; rstack0 = stack;
        ruidStep = rstackStep = 0; rData = data; rLen = len;
        rStackArith = rUidArith = true;
        rLastT = tm; rLastUid = uid; rLastStack = stack;
    }

    void closeRun()
    {
        if (!runLive) return;
        runLive = false;
        if (rcount >= 4 && rStackArith && rUidArith)
        {
            int s = st.sectOf(rt0);
            st.runOk[s] += rcount;
            st.unionOk[s] += rcount;
        }
        else if (rcount >= 4)
        {
            int s = st.sectOf(rt0);
            if (!rStackArith) st.failStack[s] += rcount;
            if (!rUidArith) st.failUid[s] += rcount;
            st.failShape[s] += rcount;
        }
        rcount = 0;
    }

    void flushBlock()
    {
        if (rec.empty()) return;
        int s = st.sectOf(t);
        int n = int(rec.size() / 5);
        st.total[s] += n;
        recBlockOk.assign(n, 0);

        // group by (data,lengthMs) preserving first-seen order
        std::vector<Group> groups;
        std::unordered_map<long long, int> gidx;
        gidx.reserve(16);
        for (size_t k = 0; k + 4 < rec.size(); k += 5)
        {
            double data = rec[k+1], len = rec[k+2];
            long long key = (long long)(data * 1024.0 + len);
            auto it = gidx.find(key);
            int gi;
            if (it == gidx.end())
            {
                gi = int(groups.size());
                gidx[key] = gi;
                Group g;
                g.st.push_back(rec[k+3]);
                g.uid.push_back(rec[k+4]);
                groups.push_back(std::move(g));
            }
            else
            {
                gi = it->second;
                groups[gi].st.push_back(rec[k+3]);
                groups[gi].uid.push_back(rec[k+4]);
            }
        }

        // verdict per group; span is BLOCK-eligible iff every group is.
        bool allOk = n >= 2;
        int totalExc = 0, totalUidSegs = 0;
        int failU = 0, failS = 0;
        for (const Group& g : groups)
        {
            int exc = 0;
            StackMode m = classifyStack(g, &exc);
            int usegs = uidSegments(g);
            bool uOk = usegs <= UID_SEG_MAX;
            if (uOk && m != SM_LITERAL)
            {
                if (m == SM_CONST) st.modeConst[s] += g.count();
                else if (m == SM_ARITH) st.modeArith[s] += g.count();
                else st.modeExc[s] += g.count();
                totalExc += exc;
                totalUidSegs += usegs;
            }
            else
            {
                allOk = false;
                if (!uOk) failU += g.count();
                if (m == SM_LITERAL) failS += g.count();
            }
        }
        if (allOk)
        {
            st.blockOk[s] += n;
            st.unionOk[s] += n;
            st.excEntries[s] += totalExc * 2 + totalUidSegs * 3; // exc=(idx,val), seg=(start,step)~3
            st.descFields[s] += double(groups.size()) * 8.0; // ~8 slots/group hdr
            for (int i = 0; i < n; ++i) recBlockOk[i] = 1;
        }
        else
        {
            st.failUid[s] += failU;
            st.failStack[s] += failS;
            st.failShape[s] += n;
            // mode counters above still record what *would* be coverable;
            // union only credits fully-covered spans.
        }

        for (size_t k = 0; k + 4 < rec.size(); k += 5)
        {
            int idx = int(k / 5);
            if (recBlockOk[idx]) continue;
            feedRunCandidate(rec[k], rec[k+1], rec[k+2], rec[k+3], rec[k+4]);
        }
        rec.clear();
        recBlockOk.clear();
    }

    void feed(const double* p, int n)
    {
        for (int i = 0; i < n; ++i)
        {
            double tm = p[i * 5];
            if (t >= 0 && tm != t) { flushBlock(); t = tm; }
            else if (t < 0) t = tm;
            for (int j = 0; j < 5; ++j) rec.push_back(p[i * 5 + j]);
        }
    }

    void finish() { flushBlock(); closeRun(); }
};

} // namespace

int main(int argc, char** argv)
{
    if (argc < 2) { std::printf("usage: coverage_probe <file.raid> [pollMs] [durMs]\n"); return 2; }
    double pollMs = argc > 2 ? std::atof(argv[2]) : 8.0;
    char err[512] = {0};
    void* eng = gh_engine_open(argv[1], err, sizeof(err));
    if (!eng) { std::printf("open failed: %s\n", err); return 1; }
    const double durMs = argc > 3 ? std::atof(argv[3]) : 400000.0;

    SideStats st[2];
    BlockAnalyzer an[2] = { BlockAnalyzer(st[0]), BlockAnalyzer(st[1]) };

    for (double now = 0; now <= durMs; now += pollMs)
    {
        gh_engine_poll_notes(eng, now, now + 2500.0);
        for (int side = 0; side < 2; ++side)
        {
            const double* p = gh_engine_pend_data(eng, side);
            int n = gh_engine_pend_count(eng, side);
            if (p && n > 0) an[side].feed(p, n);
            if (n > 0) gh_engine_pend_consume(eng, side, n);
        }
    }
    an[0].finish(); an[1].finish();

    const char* names[2] = {"opponent", "player"};
    for (int side = 0; side < 2; ++side)
    {
        std::printf("\n=== %s ===\n", names[side]);
        std::printf("%8s %12s %9s %9s %9s %8s %8s %8s %8s %10s %10s\n",
            "t(s)", "total", "blk%", "run%", "uni%", "lit%", "const", "arith", "exc",
            "exc/n", "enc/n");
        double gt=0, gb=0, gr=0, gu=0, ge=0, gd=0;
        for (int s = 0; s < SideStats::SECT; ++s)
        {
            double tot = st[side].total[s];
            if (tot <= 0) continue;
            gt += tot; gb += st[side].blockOk[s]; gr += st[side].runOk[s];
            gu += st[side].unionOk[s]; ge += st[side].excEntries[s];
            gd += st[side].descFields[s];
            double cov = st[side].blockOk[s] + st[side].runOk[s];
            double encSlots = st[side].descFields[s] + st[side].excEntries[s];
            std::printf("%8d %12.0f %8.1f%% %8.1f%% %8.1f%% %8.1f%% %8.0f %8.0f %8.0f %9.3f %9.3f\n",
                s * 10, tot,
                100.0 * st[side].blockOk[s] / tot,
                100.0 * st[side].runOk[s] / tot,
                100.0 * cov / tot,
                100.0 * (tot - cov) / tot,
                st[side].modeConst[s], st[side].modeArith[s], st[side].modeExc[s],
                cov > 0 ? st[side].excEntries[s] / cov : 0.0,
                cov > 0 ? encSlots / cov : 0.0);
        }
        double covAll = gb + gr;
        double encAll = gd + ge;
        std::printf("TOTAL    %12.0f %8.1f%% %8.1f%% %8.1f%%  exc/n=%.3f enc/n=%.3f (literal=5.0)\n",
            gt, 100.0*gb/gt, 100.0*gr/gt, 100.0*covAll/gt,
            covAll > 0 ? ge / covAll : 0.0,
            covAll > 0 ? encAll / covAll : 0.0);
    }
    return 0;
}
