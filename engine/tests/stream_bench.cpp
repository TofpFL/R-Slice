// Bounded-streaming benchmark for gh_engine_poll_h / note_total.
// Drives a .raid chart the way RaidChartStream does and reports peak
// resident buffered events. Compile against gh_core/gh_lua/gh_miniz.
#include "engine_abi.h"
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <vector>

int main(int argc, char** argv) {
    if (argc < 2) { std::fprintf(stderr, "usage: %s <chart.raid> [songMs]\n", argv[0]); return 2; }
    const char* path = argv[1];
    double endMs = argc > 2 ? std::atof(argv[2]) : 1e18;
    char err[512] = {};
    void* eng = gh_engine_open(path, err, sizeof(err));
    if (!eng) { std::fprintf(stderr, "open failed: %s\n", err); return 1; }

    GhEngineInfo info{};
    gh_engine_info(eng, &info);
    std::printf("engine=%d logicalEvents=%llu rawBytes=%llu\n",
                info.engine, (unsigned long long)info.logicalEvents,
                (unsigned long long)info.rawBytes);

    auto t0 = std::chrono::steady_clock::now();
    std::printf("noteTotal p=%g o=%g all=%g (%.1f ms)\n",
                gh_engine_note_total(eng, 1), gh_engine_note_total(eng, 0),
                gh_engine_note_total(eng, -1),
                std::chrono::duration<double, std::milli>(
                    std::chrono::steady_clock::now() - t0).count());

    std::vector<GhGameplayEvent> buf(8192);
    char stats[512];
    double nowMs = 0;
    const double stepMs = 16.6;
    size_t totalEvents = 0;
    size_t peakPendingish = 0;
    double nextLog = 2000;
    long long polls = 0;
    while (nowMs < endMs) {
        // Simulate the Haxe consumer: poll_h with a ~2.3 s horizon (render
        // distance + margin), drain fully, then compact-equivalent — the
        // native side only sees polls; backlog stats expose residency.
        size_t got = 0;
        for (int round = 0; round < 8; ++round) {
            size_t n = gh_engine_poll_h(eng, buf.data(), buf.size(), nowMs, 2300.0);
            if (!n) break;
            got += n;
            ++polls;
        }
        totalEvents += got;
        gh_engine_cache_stats(eng, stats, sizeof(stats));
        // parse "pend=" is not in stats; buf= is evsBuf size. Track events
        // returned per song-second as the throughput proxy.
        if (nowMs >= nextLog) {
            nextLog += 2000;
            std::printf("t=%7.0fms ev/s=%8.0f tot=%zu polls=%lld\n  %s\n",
                        nowMs, totalEvents / (nowMs / 1000.0 + 1e-9),
                        totalEvents, polls, stats);
        }
        nowMs += stepMs;
        (void)peakPendingish;
    }
    gh_engine_close(eng);
    return 0;
}
