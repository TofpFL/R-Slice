// Phase-0 coverage probe for the run-descriptor pend ABI (temporary,
// non-invasive — uses only the public gh_engine_* ABI, no engine changes).
// Streams the emitted per-side pend record flow exactly as Strumline
// would consume it, and classifies every record:
//   BLOCK-eligible : same-timestamp span whose (data,lengthMs) groups all
//                    have arithmetic stack & uid progressions
//   RUN-eligible   : >=4 consecutive records with constant dt, uniform
//                    (data,lengthMs), arithmetic stack & uid
//   literal        : everything else
// Reports eligible/ineligible logical-note counts per side per 10 s
// section and per failure reason. Gate: >=80% union coverage in dense
// sections or the ABI is not justified.
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cmath>
#include <vector>
#include <unordered_map>
#include "engine_abi.h"

namespace {

struct Group {
    // key: (data,lengthMs) packed; values checked for arithmetic progressions
    double stack0 = 0, uid0 = 0;
    double stackStep = 0, uidStep = 0;
    bool stackArith = true, uidArith = true;
    int count = 0;
    double lastStack = 0, lastUid = 0;
};

struct SideStats {
    // per-10s-section accumulators (206s -> 21 buckets, cap at 64)
    static const int SECT = 64;
    double total[SECT] = {};
    double blockOk[SECT] = {};
    double runOk[SECT] = {};
    double unionOk[SECT] = {};
    double failStack[SECT] = {};   // notes failing arithmetic stack
    double failUid[SECT] = {};     // notes failing arithmetic uid
    double failShape[SECT] = {};   // non-uniform data/length or dt
    double failSingle[SECT] = {};  // isolated timestamps / short runs
    int sectOf(double t) const { int s = int(t / 10000.0); return s < SECT ? s : SECT - 1; }
};

struct BlockAnalyzer {
    // Accumulates records of one timestamp; flushes on time change.
    double t = -1;
    std::vector<double> rec;  // 5-stride
    SideStats& st;
    int sectBase;
    // RUN state persists across block boundaries (leftover stream)
    bool runLive = false;
    double rt0 = 0, rdt = 0, ruid0 = 0, rstack0 = 0;
    double ruidStep = 0, rstackStep = 0;
    int rcount = 0;
    bool rStackArith = true, rUidArith = true;
    double rData = -1, rLen = -1;
    double rLastT = 0, rLastUid = 0, rLastStack = 0;
    // notes already counted RUN-eligible inside current run (avoid double count w/ union)
    std::vector<char> recBlockOk;  // parallel to rec: 1 if this note BLOCK-eligible

    explicit BlockAnalyzer(SideStats& s) : st(s) {}

    void feedRunCandidate(double tm, double data, double len, double stack, double uid)
    {
        // Try to extend current RUN candidate; else restart.
        if (!runLive)
        {
            runLive = true; rcount = 1;
            rt0 = tm; rdt = 0; ruid0 = rstack0 = 0; ruidStep = rstackStep = 0;
            rData = data; rLen = len; rStackArith = rUidArith = true;
            rLastT = tm; rLastUid = uid; rLastStack = stack;
            return;
        }
        double ndt = tm - rLastT;
        bool ext = false;
        if (rcount == 1)
        {
            // second point establishes dt; ruid0/rstack0 keep FIRST values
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
            // arithmetic checks vs first
            double eu = ruid0 + rcount * ruidStep;
            double es = rstack0 + rcount * rstackStep;
            if (std::fabs(uid - eu) > 1e-6) rUidArith = false;
            if (std::fabs(stack - es) > 1e-6) rStackArith = false;
            rcount++;
            rLastT = tm; rLastUid = uid; rLastStack = stack;
            return;
        }
        // close run
        closeRun();
        // restart candidate with this record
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
        // RUN-eligible needs >=4 notes AND arithmetic stack+uid.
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
        st.total[s] += double(rec.size() / 5);
        recBlockOk.assign(rec.size() / 5, 0);
        // group by (data,lengthMs) preserving first-seen order
        std::vector<Group> groups;
        std::unordered_map<long long, int> gidx;
        gidx.reserve(16);
        for (size_t k = 0; k + 4 < rec.size(); k += 5)
        {
            double tm = rec[k], data = rec[k+1], len = rec[k+2];
            double stack = rec[k+3], uid = rec[k+4];
            long long key = (long long)(data * 1024.0 + len);
            auto it = gidx.find(key);
            int gi;
            if (it == gidx.end())
            {
                gi = int(groups.size());
                gidx[key] = gi;
                Group g; g.stack0 = stack; g.uid0 = uid;
                g.lastStack = stack; g.lastUid = uid; g.count = 1;
                groups.push_back(g);
            }
            else
            {
                gi = it->second;
                Group& g = groups[gi];
                if (g.count == 1)
                {
                    g.stackStep = stack - g.stack0;
                    g.uidStep = uid - g.uid0;
                }
                else
                {
                    if (std::fabs(stack - (g.stack0 + g.count * g.stackStep)) > 1e-6) g.stackArith = false;
                    if (std::fabs(uid - (g.uid0 + g.count * g.uidStep)) > 1e-6) g.uidArith = false;
                }
                g.lastStack = stack; g.lastUid = uid;
                g.count++;
            }
        }
        // verdict: whole timestamp span is BLOCK-eligible iff every group
        // is arithmetic in both stack and uid.
        bool allOk = true;
        for (const Group& g : groups)
            if (!g.stackArith || !g.uidArith) allOk = false;
        if (allOk && groups.size() >= 1 && rec.size() / 5 >= 2)
        {
            int n = int(rec.size() / 5);
            st.blockOk[s] += n;
            st.unionOk[s] += n;
            for (int i = 0; i < n; ++i) recBlockOk[i] = 1;
        }
        else
        {
            int n = int(rec.size() / 5);
            for (const Group& g : groups)
            {
                if (!g.stackArith) st.failStack[s] += g.count;
                if (!g.uidArith) st.failUid[s] += g.count;
            }
            st.failShape[s] += n;
        }
        // feed non-BLOCK notes into RUN analyzer (leftover stream, emit order)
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
    if (argc < 2) { std::printf("usage: coverage_probe <file.raid> [pollMs]\n"); return 2; }
    double pollMs = argc > 2 ? std::atof(argv[2]) : 8.0;
    char err[512] = {0};
    void* eng = gh_engine_open(argv[1], err, sizeof(err));
    if (!eng) { std::printf("open failed: %s\n", err); return 1; }
    // No duration query in the ABI — poll a fixed generous horizon; polls
    // past chart end are cheap no-ops once fedUs reaches the last event.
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
        std::printf("%8s %12s %12s %12s %12s %12s %12s %12s\n",
            "t(s)", "total", "block%", "run%", "union%", "lit%", "failStk", "failUid");
        double gt=0, gb=0, gr=0, gu=0;
        for (int s = 0; s < SideStats::SECT; ++s)
        {
            double tot = st[side].total[s];
            if (tot <= 0) continue;
            gt += tot; gb += st[side].blockOk[s]; gr += st[side].runOk[s];
            gu += st[side].unionOk[s];
            std::printf("%8d %12.0f %11.1f%% %11.1f%% %11.1f%% %11.1f%% %12.0f %12.0f\n",
                s * 10, tot,
                100.0 * st[side].blockOk[s] / tot,
                100.0 * st[side].runOk[s] / tot,
                100.0 * st[side].unionOk[s] / tot,
                100.0 * (tot - st[side].unionOk[s]) / tot,
                st[side].failStack[s], st[side].failUid[s]);
        }
        std::printf("TOTAL    %12.0f %11.1f%% %11.1f%% %11.1f%%\n",
            gt, 100.0*gb/gt, 100.0*gr/gt, 100.0*gu/gt);
    }
    return 0;
}
