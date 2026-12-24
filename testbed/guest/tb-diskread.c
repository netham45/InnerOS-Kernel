/* Guest disk-read latency probe for the memory test bed (design R4: no host read may sleep for seconds).
 *
 *   tb-diskread --file PATH [--mib N] [--seconds D] [--name NAME]
 *
 * Makes PATH N MiB long (written once, synced), then reads random 4 KiB blocks of it with O_DIRECT for D seconds,
 * one at a time, as a program faulting its pages back in does. JSON line every second (reads, max ms), one per read over
 * 100 ms (its start time, so it lines up with the host's evidence) and at the end (count, p50, p99, max, reads over 100 ms). */
#define _GNU_SOURCE
#include <fcntl.h>
#include <inttypes.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define MAX_SAMPLES 2000000

static double lat[MAX_SAMPLES];
static volatile sig_atomic_t stop;
static void on_signal(int sig) { (void)sig; stop = 1; }

static double mono_ms(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1e3 + t.tv_nsec / 1e6;
}

static double now_s(void)
{
    struct timespec t;
    clock_gettime(CLOCK_REALTIME, &t);
    return t.tv_sec + t.tv_nsec / 1e9;
}

static int cmp(const void *a, const void *b)
{
    double x = *(const double *)a, y = *(const double *)b;
    return x < y ? -1 : x > y;
}

int main(int argc, char **argv)
{
    const char *path = NULL, *name = "tb-diskread";
    long mib = 1024;
    int seconds = 60;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--file") && i + 1 < argc) path = argv[++i];
        else if (!strcmp(argv[i], "--mib") && i + 1 < argc) mib = atol(argv[++i]);
        else if (!strcmp(argv[i], "--seconds") && i + 1 < argc) seconds = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--name") && i + 1 < argc) name = argv[++i];
        else { fprintf(stderr, "usage: %s --file PATH [--mib N] [--seconds D] [--name NAME]\n", argv[0]); return 2; }
    }
    if (!path) { fprintf(stderr, "--file is required\n"); return 2; }
    signal(SIGTERM, on_signal);
    signal(SIGINT, on_signal);
    off_t bytes = (off_t)mib << 20;
    struct stat st;
    if (stat(path, &st) || st.st_size < bytes) {
        int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
        char *block = malloc(1 << 20);
        for (int i = 0; i < (1 << 20); i++)
            block[i] = (char)(i * 31 + 7);
        for (long m = 0; fd >= 0 && m < mib; m++)
            if (write(fd, block, 1 << 20) != (1 << 20))
                break;
        if (fd < 0 || fsync(fd)) { printf("{\"event\":\"fatal\",\"step\":\"write\"}\n"); return 1; }
        close(fd);
        free(block);
    }
    int fd = open(path, O_RDONLY | O_DIRECT);
    if (fd < 0) { printf("{\"event\":\"fatal\",\"step\":\"open\"}\n"); return 1; }
    void *buffer;
    if (posix_memalign(&buffer, 4096, 4096)) return 1;
    unsigned seed = (unsigned)getpid();
    long blocks = (long)(bytes / 4096);
    int n = 0, slow = 0;
    double start = mono_ms(), second = start, second_max = 0;
    printf("{\"t\":%.3f,\"name\":\"%s\",\"event\":\"start\",\"mib\":%ld}\n", now_s(), name, mib);
    fflush(stdout);
    while (!stop && mono_ms() - start < seconds * 1e3 && n < MAX_SAMPLES) {
        off_t off = (off_t)(((long)rand_r(&seed) * 65536L + rand_r(&seed)) % blocks) * 4096;
        double t0 = mono_ms();
        if (pread(fd, buffer, 4096, off) != 4096) { printf("{\"event\":\"fatal\",\"step\":\"pread\"}\n"); return 1; }
        lat[n] = mono_ms() - t0;
        if (lat[n] > 100) {
            slow++;
            printf("{\"t\":%.3f,\"name\":\"%s\",\"event\":\"slow\",\"ms\":%.1f,\"off\":%lld}\n", now_s() - lat[n] / 1e3, name, lat[n], (long long)off);
            fflush(stdout);
        }
        if (lat[n] > second_max)
            second_max = lat[n];
        n++;
        if (mono_ms() - second >= 1000) {
            printf("{\"t\":%.3f,\"name\":\"%s\",\"event\":\"progress\",\"reads\":%d,\"max_ms\":%.1f,\"over_100ms\":%d}\n", now_s(), name, n, second_max, slow);
            fflush(stdout);
            second = mono_ms();
            second_max = 0;
        }
    }
    qsort(lat, (size_t)n, sizeof(*lat), cmp);
    printf("{\"t\":%.3f,\"name\":\"%s\",\"event\":\"done\",\"reads\":%d,\"p50_ms\":%.2f,\"p99_ms\":%.2f,\"max_ms\":%.1f,\"over_100ms\":%d}\n",
           now_s(), name, n, n ? lat[n / 2] : 0, n ? lat[(int)((n - 1) * .99)] : 0, n ? lat[n - 1] : 0, slow);
    return 0;
}
