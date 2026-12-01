// Dense-section record dump for descriptor-coverage investigation (temporary).
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include "engine_abi.h"

int main(int argc, char** argv)
{
    const char* path = argc > 1 ? argv[1] : "assets/songs/e404c/e404c.raid";
    double seekT = argc > 2 ? atof(argv[2]) : 169000;
    int limit = argc > 3 ? atoi(argv[3]) : 200;
    char err[512] = {};
    void* e = gh_engine_open(path, err, sizeof err);
    if (!e) { printf("%s\n", err); return 1; }
    gh_engine_seek(e, seekT);
    gh_engine_poll_notes(e, seekT, seekT + 250);
    for (int side = 0; side < 2; ++side)
    {
        const double* p = gh_engine_pend_data(e, side);
        int n = gh_engine_pend_count(e, side);
        printf("=== side %d pend=%d ===\n", side, n);
        for (int i = 0; i < n && i < limit; ++i)
            printf("t=%.4f d=%.0f len=%.1f st=%.0f uid=%.0f\n",
                   p[i*5], p[i*5+1], p[i*5+2], p[i*5+3], p[i*5+4]);
        gh_engine_pend_consume(e, side, n);
    }
    return 0;
}
