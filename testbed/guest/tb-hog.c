/* Guest program memory for the test bed: takes --mib MiB of anonymous memory, fills it
 * with a checked pattern and keeps sweeping it for --seconds (a working set that
 * must stay resident). Reports progress and the pattern check as JSON lines. */
#define _GNU_SOURCE
#include <inttypes.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

static volatile sig_atomic_t stop;
static void on_signal(int sig) { (void)sig; stop = 1; }

static double now_s(void)
{
    struct timespec t;
    clock_gettime(CLOCK_REALTIME, &t);
    return t.tv_sec + t.tv_nsec / 1e9;
}

int main(int argc, char **argv)
{
    uint64_t mib = 1024;
    int seconds = 60;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--mib") && i + 1 < argc) mib = strtoull(argv[++i], NULL, 0);
        else if (!strcmp(argv[i], "--seconds") && i + 1 < argc) seconds = atoi(argv[++i]);
        else { fprintf(stderr, "usage: %s [--mib N] [--seconds D]\n", argv[0]); return 2; }
    }
    signal(SIGTERM, on_signal);
    signal(SIGINT, on_signal);
    setvbuf(stdout, NULL, _IOLBF, 0);
    size_t bytes = (size_t)mib << 20, words = bytes / 8;
    uint64_t *p = mmap(NULL, bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (p == MAP_FAILED) { printf("{\"event\":\"fatal\",\"step\":\"mmap\"}\n"); return 1; }
    double start = now_s();
    for (size_t w = 0; w < words && !stop; w++) {
        p[w] = w * 0x9E3779B97F4A7C15ull;
        if (w % ((64u << 20) / 8) == 0)
            printf("{\"t\":%.3f,\"event\":\"fill\",\"mib\":%zu}\n", now_s(), (w * 8) >> 20);
    }
    printf("{\"t\":%.3f,\"event\":\"filled\",\"mib\":%" PRIu64 ",\"fill_s\":%.1f}\n", now_s(), mib, now_s() - start);
    uint64_t bad = 0, sweeps = 0;
    while (!stop && now_s() - start < seconds) {
        double t0 = now_s();
        for (size_t w = 0; w < words; w += 512)
            if (p[w] != w * 0x9E3779B97F4A7C15ull)
                bad++;
        sweeps++;
        printf("{\"t\":%.3f,\"event\":\"sweep\",\"sweep\":%" PRIu64 ",\"sweep_ms\":%.0f,\"bad\":%" PRIu64 "}\n", now_s(), sweeps, (now_s() - t0) * 1e3, bad);
    }
    printf("{\"t\":%.3f,\"event\":\"done\",\"sweeps\":%" PRIu64 ",\"bad\":%" PRIu64 "}\n", now_s(), sweeps, bad);
    return bad ? 3 : 0;
}
