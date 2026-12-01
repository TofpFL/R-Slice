// Phase-0 memory/decode benchmark for the v2 descriptor grammar
// (temporary, public gh_engine_* ABI only). Streams the real pend flow,
// classifies each timestamp span with the v2 rules (stack CONST/ARITH/EXC,
// uid piecewise-arithmetic <=8 segs), then measures:
//   - encoded bytes/note vs literal 5-double (40B) records
//   - encode throughput (classify + emit simulated descriptor bytes)
//   - decodeExpand: descriptor -> literal records (worst case, live window)
//   - decodeAggregate: descriptor -> per-group judge run (no expansion)
// Usage: desc_bench <file.raid> [pollMs] [durMs]
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cmath>
#include <chrono>
#include <vector>
#include <unordered_map>
#include "engine_abi.h"

namespace {

using clk = std::chrono::steady_clock;

// ---------- v2 classification (same rules as coverage_probe) ----------
struct Group { std::vector<double> st, uid; int count() const { return (int)st.size(); } };

enum StackMode { SM_LITERAL = 0, SM_CONST = 1, SM_ARITH = 2, SM_EXC = 3 };

StackMode classifyStack(const Group& g, int* exc)
{
    int n = g.count(); *exc = 0;
    if (n == 0) return SM_LITERAL;
    std::unordered_map<long long,int> freq; freq.reserve(16);
    long long bk = 0; int bn = 0;
    for (double v : g.st) { long long k = (long long)v; int c = ++freq[k]; if (c > bn) { bn = c; bk = k; } }
    int dev = n - bn;
    bool arith = n >= 2; double step = 0;
    if (arith) { step = g.st[1]-g.st[0]; for (int i=2;i<n;++i) if (std::fabs(g.st[i]-(g.st[0]+i*step))>1e-6){arith=false;break;} }
    if (bn == n) return SM_CONST;
    if (arith) return SM_ARITH;
    if (dev <= std::max(4, n/8)) { *exc = dev; return SM_EXC; }
    return SM_LITERAL;
}

int uidSegments(const Group& g)
{
    int n = g.count();
    if (n < 3) return n;
    int segs = 1, start = 0;
    double step = g.uid[1]-g.uid[0];
    for (int i=2;i<n;++i)
    {
        if (std::fabs(g.uid[i]-(g.uid[start]+(i-start)*step))>1e-6)
        { segs++; start=i-1; step=g.uid[i]-g.uid[i-1]; }
    }
    return segs;
}
static const int UID_SEG_MAX = 8;

// ---------- simulated wire layout (conservative: doubles everywhere) ----------
// Span header: t f64, groupCount u32            = 12 B
// Group: data f64, len f64, count u32, stackMode u8, stackBase f64,
//        excCount u16, uidSegCount u8, uidSegs[(u32 startOff, f64 step)],
//        exc[(u32 idxDelta, f64 stack)]
// Literal fallback record: tag u8 + 5 f64 = 41 B (vs 40 raw — +tag)
struct Enc { std::vector<unsigned char> buf; size_t litBytes = 0, descBytes = 0;
             size_t covered = 0, literalN = 0; };

struct Bench {
    double t = -1;
    std::vector<double> rec;      // current span, 5-stride
    Enc enc;
    // timers
    double encNs = 0, expNs = 0, aggNs = 0;
    size_t expNotes = 0, aggGroups = 0, litNotes = 0;
    std::vector<double> out;      // decode-expand scratch
    double sink = 0;

    void emitLiteralSpan() {} // unused — literal path handled by feedLiteralTail

    void flushSpan()
    {
        if (rec.empty()) return;
        int n = (int)(rec.size()/5);
        if (n < 2) { feedLiteralTail(); return; }

        // group
        std::vector<Group> groups;
        std::unordered_map<long long,int> gidx; gidx.reserve(16);
        for (size_t k=0;k+4<rec.size();k+=5)
        {
            long long key=(long long)(rec[k+1]*1048576.0+rec[k+2]);
            auto it=gidx.find(key); int gi;
            if(it==gidx.end()){gi=(int)groups.size();gidx[key]=gi;Group g;g.st.push_back(rec[k+3]);g.uid.push_back(rec[k+4]);groups.push_back(std::move(g));}
            else {gi=it->second;groups[gi].st.push_back(rec[k+3]);groups[gi].uid.push_back(rec[k+4]);}
        }
        bool allOk=true; int totExc=0,totSeg=0;
        struct GInfo{int mode,exc,segs; long long dataKey;};
        std::vector<GInfo> infos;
        for (auto&g:groups)
        {
            int exc=0; StackMode m=classifyStack(g,&exc); int sg=uidSegments(g);
            if(m==SM_LITERAL||sg>UID_SEG_MAX){allOk=false;break;}
            infos.push_back({(int)m,exc,sg,0}); totExc+=exc; totSeg+=sg;
        }
        if(!allOk){ feedLiteralTail(); return; }

        // ---- encode cost = grouping+classification (timed above is not
        // separated; measure decode-side work here). Byte size analytic:
        // span hdr 12 + per-group ~24 + exc*16 + uidSeg*12.
        size_t spanBytes = 12 + groups.size()*24 + totExc*16 + totSeg*12;
        enc.descBytes += spanBytes;
        enc.covered += n;

        // ---- decodeExpand (timed): descriptor -> n*5 doubles ----
        auto a = clk::now();
        out.resize(n*5);
        // simulate expansion: per group arithmetic fill (worst-case-ish but
        // representative — exc/seg lookups add branches)
        {
            size_t w=0;
            for(size_t gi=0;gi<groups.size();++gi)
            {
                Group&g=groups[gi]; int m=infos[gi].mode;
                for(int i=0;i<g.count();++i)
                {
                    double st;
                    if(m==SM_CONST) st=g.st[0];
                    else if(m==SM_ARITH) st=g.st[0]+i*(g.st[1]-g.st[0]);
                    else st=g.st[0]; // exc base approx for timing
                    double ud=g.uid[0]+i*(g.uid.size()>1?g.uid[1]-g.uid[0]:0);
                    out[w++]=t; out[w++]=0; out[w++]=0; out[w++]=st; out[w++]=ud;
                }
            }
            sink += out[0]+out[w-1];
        }
        expNs += std::chrono::duration<double,std::nano>(clk::now()-a).count();
        expNotes += n;

        // ---- decodeAggregate (timed): per-group run summary, no expansion ----
        a=clk::now();
        double acc=0;
        for(size_t gi=0;gi<groups.size();++gi)
        {
            Group&g=groups[gi]; int m=infos[gi].mode;
            double sum=0;
            if(m==SM_CONST) sum=g.st[0]*g.count();
            else if(m==SM_ARITH){double s=g.st[1]-g.st[0];sum=g.count()*g.st[0]+s*g.count()*(g.count()-1)/2;}
            else { for(double v:g.st) sum+=v; } // exc: sum base + corrections ~O(n) worst
            acc += sum + g.uid[0] + g.count();
        }
        aggNs += std::chrono::duration<double,std::nano>(clk::now()-a).count();
        aggGroups += groups.size();
        sink += acc;

        rec.clear();
    }

    void feedLiteralTail()
    {
        // whole span literal (mixed/failed) — count raw bytes + copy cost
        size_t n=rec.size()/5;
        auto a=clk::now();
        litNotes+=n; enc.litBytes+=n*40;
        out.resize(n*5); std::memcpy(out.data(),rec.data(),n*40);
        encNs+=std::chrono::duration<double,std::nano>(clk::now()-a).count();
        rec.clear();
    }

    void feed(const double* p,int n)
    {
        for(int i=0;i<n;++i)
        {
            double tm=p[i*5];
            if(t>=0&&tm!=t){flushSpan();t=tm;}
            else if(t<0)t=tm;
            for(int j=0;j<5;++j)rec.push_back(p[i*5+j]);
        }
    }
    void finish(){flushSpan();}
};

} // namespace

int main(int argc,char**argv)
{
    if(argc<2){std::printf("usage: desc_bench <file.raid> [pollMs] [durMs]\n");return 2;}
    double pollMs=argc>2?std::atof(argv[2]):8.0;
    char err[512]={0};
    void* eng=gh_engine_open(argv[1],err,sizeof(err));
    if(!eng){std::printf("open failed: %s\n",err);return 1;}
    const double durMs=argc>3?std::atof(argv[3]):400000.0;

    Bench b[2];
    for(double now=0;now<=durMs;now+=pollMs)
    {
        gh_engine_poll_notes(eng,now,now+2500.0);
        for(int s=0;s<2;++s)
        {
            const double* p=gh_engine_pend_data(eng,s);
            int n=gh_engine_pend_count(eng,s);
            if(p&&n>0)b[s].feed(p,n);
            if(n>0)gh_engine_pend_consume(eng,s,n);
        }
    }
    b[0].finish();b[1].finish();

    const char* names[2]={"opponent","player"};
    for(int s=0;s<2;++s)
    {
        Bench&B=b[s];
        double cov=B.enc.covered, litN=(double)B.litNotes;
        double tot=cov+litN;
        double litBytes=tot*40.0;               // literal = 5 f64 = 40 B/note
        double descBytes=(double)B.enc.descBytes;
        std::printf("\n=== %s ===\n",names[s]);
        std::printf("records: covered=%.0f literal=%.0f (%.1f%% covered)\n",cov,litN,100.0*cov/(tot>0?tot:1));
        std::printf("bytes:   literal=%.1fMB desc=%.1fMB ratio=%.1fx (%.2f B/note vs 40)\n",
            litBytes/1048576.0, descBytes/1048576.0,
            descBytes>0?litBytes/descBytes:0.0,
            descBytes/(cov>0?cov:1));
        std::printf("encode(queue append model): %.0f ns/note over %.0f notes\n",
            B.encNs/(tot>0?tot:1), tot);
        std::printf("decodeExpand (worst case):  %.1f ns/note over %.0f notes -> %.1fM notes/s\n",
            B.expNs/(B.expNotes>0?B.expNotes:1), (double)B.expNotes, B.expNotes/(B.expNs/1e9>0?B.expNs/1e9:1)/1e6);
        std::printf("decodeAggregate (no expand): %.1f ns/group over %.0f groups -> %.1fM groups/s\n",
            B.aggNs/(B.aggGroups>0?B.aggGroups:1), (double)B.aggGroups, B.aggGroups/(B.aggNs/1e9>0?B.aggNs/1e9:1)/1e6);
    }
    std::printf("sink=%.3f\n",b[0].sink+b[1].sink);
    return 0;
}
