// Dense-group diagnostic: per (timestamp,data,len) group at a dense seek
// point, report size, stack distinctness, uid-step regularity.
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cmath>
#include <vector>
#include <unordered_map>
#include "engine_abi.h"

int main(int argc, char** argv)
{
    const char* path = argc > 1 ? argv[1] : "assets/songs/e404c/e404c.raid";
    double seekT = argc > 2 ? atof(argv[2]) : 169000;
    int maxGroups = argc > 3 ? atoi(argv[3]) : 40;
    char err[512] = {};
    void* e = gh_engine_open(path, err, sizeof err);
    if (!e) { printf("%s\n", err); return 1; }
    gh_engine_seek(e, seekT);
    gh_engine_poll_notes(e, seekT, seekT + 250);
    const double* p = gh_engine_pend_data(e, 0);
    int n = gh_engine_pend_count(e, 0);
    printf("pend0=%d\n", n);
    if (!p || n == 0) return 1;

    // take records of the FIRST timestamp only
    double t0 = p[0];
    struct G { std::vector<double> st, uid; double data, len; };
    std::vector<G> gs;
    std::unordered_map<long long,int> idx;
    int cnt = 0;
    for (int i = 0; i < n; ++i)
    {
        if (p[i*5] != t0) break;
        cnt++;
        long long key = (long long)(p[i*5+1]*1048576.0 + p[i*5+2]);
        auto it = idx.find(key);
        int gi;
        if (it == idx.end()) { gi = (int)gs.size(); idx[key]=gi; G g; g.data=p[i*5+1]; g.len=p[i*5+2]; gs.push_back(g); }
        else gi = it->second;
        gs[gi].st.push_back(p[i*5+3]);
        gs[gi].uid.push_back(p[i*5+4]);
    }
    printf("t0=%.3f records=%d groups=%d\n", t0, cnt, (int)gs.size());
    int shown = 0;
    for (auto& g : gs)
    {
        if (shown++ >= maxGroups) break;
        int m = (int)g.st.size();
        // stack: distinct count + mode stats
        std::unordered_map<long long,int> sf;
        for (double v : g.st) sf[(long long)v]++;
        // uid: delta histogram
        std::unordered_map<long long,int> du;
        for (int i = 1; i < m; ++i) du[(long long)(g.uid[i]-g.uid[i-1])]++;
        printf("d=%.0f len=%.1f n=%d stkDistinct=%d topStk=%lld(%d) uidDeltas:",
               g.data, g.len, m, (int)sf.size(),
               sf.empty()?0LL:[&]{long long bk=0;int bn=0;for(auto&kv:sf)if(kv.second>bn){bn=kv.second;bk=kv.first;}return bk;}(),
               [&]{int bn=0;for(auto&kv:sf)if(kv.second>bn)bn=kv.second;return bn;}());
        int shownD = 0;
        for (auto& kv : du) { if (shownD++ < 6) printf(" %lldx%d", kv.first, kv.second); }
        printf("\n");
    }
    return 0;
}
