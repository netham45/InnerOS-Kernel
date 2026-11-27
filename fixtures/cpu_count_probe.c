/* UP-detection probe: does the number of CPUs the guest REPORTS cover the number of CPUs its threads actually RUN on?
 * T busy threads run for a fixed wall time; each thread's CLOCK_THREAD_CPUTIME_ID is summed.  A machine with R usable CPUs cannot deliver more than R x wall of
 * CPU time, so  parallelism = sum(thread cputime) / wall  must be <= R.  R is taken from every interface software uses: sched_getaffinity (CPU_COUNT),
 * sysconf(_SC_NPROCESSORS_ONLN/CONF), /sys/devices/system/cpu/online, /proc/cpuinfo "processor" lines, nproc-equivalent; sched_getcpu() is sampled by all threads (distinct ids).
 * FAIL when parallelism > 1.3 x reported (e.g. nproc=1 while two threads run concurrently: CoreCLR, JVM, glibc/jemalloc/libgcc heuristics then pick UP paths).
 * usage: cpu_count_probe [threads=4] [seconds=2]    build: gcc -O2 -pthread -o cpu_count_probe cpu_count_probe.c   prints CPUCOUNT_RESULT PASS|FAIL */
#define _GNU_SOURCE
#include <pthread.h>
#include <sched.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
static volatile int go, stop;
static double cpu_s[64], t_start[64], t_end[64]; static int cpu_ids[256];
static double now_thread(void) { struct timespec t; clock_gettime(CLOCK_THREAD_CPUTIME_ID, &t); return t.tv_sec + t.tv_nsec * 1e-9; }
static double now_wall(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec + t.tv_nsec * 1e-9; }
static void *spin(void *a)
{
    int i = (int)(intptr_t)a; volatile uint64_t x = 0; while (!go) ;
    double c0 = now_thread(); unsigned n = 0; t_start[i] = now_wall();
    while (!stop) { for (int k = 0; k < 20000; k++) x += k; if ((++n & 63) == 0) { int c = sched_getcpu(); if (c >= 0 && c < 256) cpu_ids[c] = 1; } }
    cpu_s[i] = now_thread() - c0; t_end[i] = now_wall(); return NULL;
}
static int count_list(const char *path)
{
    FILE *f = fopen(path, "r"); if (!f) return -1; char b[256] = ""; if (!fgets(b, sizeof b, f)) { fclose(f); return -1; } fclose(f);
    int n = 0; for (char *p = b; *p && *p != '\n';) { int a = (int)strtol(p, &p, 10), z = a; if (*p == '-') { p++; z = (int)strtol(p, &p, 10); } n += z - a + 1; if (*p == ',') p++; else break; }
    return n;
}
static int count_cpuinfo(void)
{
    FILE *f = fopen("/proc/cpuinfo", "r"); if (!f) return -1; char l[512]; int n = 0; while (fgets(l, sizeof l, f)) if (!strncmp(l, "processor", 9)) n++; fclose(f); return n;
}
int main(int argc, char **argv)
{
    int T = argc > 1 ? atoi(argv[1]) : 4; double secs = argc > 2 ? atof(argv[2]) : 2.0; if (T > 64) T = 64;
    cpu_set_t set; CPU_ZERO(&set); sched_getaffinity(0, sizeof set, &set); int aff = CPU_COUNT(&set);
    int onl = (int)sysconf(_SC_NPROCESSORS_ONLN), conf = (int)sysconf(_SC_NPROCESSORS_CONF), sysonl = count_list("/sys/devices/system/cpu/online"), cinfo = count_cpuinfo();
    pthread_t th[64]; for (int i = 0; i < T; i++) pthread_create(&th[i], NULL, spin, (void *)(intptr_t)i);
    usleep(100000); double w0 = now_wall(); go = 1; struct timespec ts = {(time_t)secs, (long)((secs - (long)secs) * 1e9)}; nanosleep(&ts, NULL); stop = 1; double wall = now_wall() - w0;
    double sum = 0, ws = 1e18, we = 0; for (int i = 0; i < T; i++) { pthread_join(th[i], NULL); sum += cpu_s[i]; if (t_start[i] < ws) ws = t_start[i]; if (t_end[i] > we) we = t_end[i]; }
    wall = we - ws;
    int distinct = 0; for (int c = 0; c < 256; c++) distinct += cpu_ids[c];
    double par = sum / wall; int reported = aff; if (onl > 0 && onl < reported) reported = onl; if (sysonl > 0 && sysonl < reported) reported = sysonl;
    printf("reported: sched_getaffinity=%d sysconf_online=%d sysconf_conf=%d sys_cpu_online=%d cpuinfo_processors=%d distinct_sched_getcpu=%d\n", aff, onl, conf, sysonl, cinfo, distinct);
    printf("measured: %d spinning threads, wall %.2fs, summed thread cpu time %.2fs => parallelism %.2f CPUs\n", T, wall, sum, par);
    int fail = par > reported * 1.3;   /* 1.3: CLOCK_THREAD_CPUTIME vs MONOTONIC skew seen up to ~1.11 on a pinned single CPU under WSL2 */
    printf("CPUCOUNT_RESULT %s (parallelism %.2f vs reported %d)\n", fail ? "FAIL" : "PASS", par, reported); return fail;
}
