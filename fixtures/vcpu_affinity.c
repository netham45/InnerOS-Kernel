/*
 * vcpu_affinity.c - the CPUs the guest reports, sched_{get,set}affinity and getcpu agree with where threads really run (native Linux passes too).
 *
 *   count      sched_getaffinity mask size == /sys/devices/system/cpu/online == nproc == sysconf(_SC_NPROCESSORS_ONLN) == /proc/cpuinfo processor lines
 *   getcpu     sched_getcpu() is inside [0, N) in every sample
 *   pin        for every CPU k in the mask: sched_setaffinity(0, {k}) then 200 samples of sched_getcpu() are all k (the thread REALLY runs there)
 *   getback    sched_getaffinity after the pin returns exactly {k}
 *   invalid    an empty mask and a mask with only bits >= N are EINVAL
 *   inherit    a pthread created after the pin inherits {k}; a fork()ed child inherits {k}
 *   other      pinning ANOTHER thread by tid works (the target then runs on that CPU)
 *   restore    restoring the full mask makes getaffinity report all N again
 * Exit 0 = all ok (a single CPU only runs count/getcpu/invalid).   gcc -O2 -pthread -o vcpu_affinity vcpu_affinity.c
 */
#define _GNU_SOURCE
#include <errno.h>
#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static int failures;
static void check(const char *name, int ok, const char *fmt, ...) __attribute__((format(printf, 3, 4)));
static void check(const char *name, int ok, const char *fmt, ...)
{
    char d[200];
    va_list ap;
    __builtin_va_start(ap, fmt);
    vsnprintf(d, sizeof d, fmt, ap);
    __builtin_va_end(ap);
    printf("%-10s %-4s  %s\n", name, ok ? "ok" : "FAIL", d);
    if (!ok) failures++;
}
#include <stdarg.h>

static int count_list(const char *path)
{
    FILE *f = fopen(path, "r");
    char b[256] = "";
    int n = 0;
    char *p;

    if (!f) return -1;
    if (!fgets(b, sizeof b, f)) { fclose(f); return -1; }
    fclose(f);
    for (p = b; *p && *p != '\n';) {
        int a = (int)strtol(p, &p, 10), z = a;
        if (*p == '-') { p++; z = (int)strtol(p, &p, 10); }
        n += z - a + 1;
        if (*p == ',') p++; else break;
    }
    return n;
}

static int cpuinfo_processors(void)
{
    FILE *f = fopen("/proc/cpuinfo", "r");
    char l[512];
    int n = 0;

    if (!f) return -1;
    while (fgets(l, sizeof l, f)) if (!strncmp(l, "processor", 9)) n++;
    fclose(f);
    return n;
}

static int samples_all_on(int k, int n)
{
    int i;
    for (i = 0; i < n; i++) {
        volatile unsigned long x = 0;
        unsigned long j;
        for (j = 0; j < 200000; j++) x += j;      /* give the scheduler a chance to move us */
        if (sched_getcpu() != k) return 0;
    }
    return 1;
}

static int mask_is_only(const cpu_set_t *m, int k)
{
    return CPU_COUNT(m) == 1 && CPU_ISSET(k, m);
}

struct targ { int tid; int cpu_seen; volatile int stop; cpu_set_t inherited; int inh_rc; };

static void *worker(void *a)
{
    struct targ *t = a;
    t->tid = (int)syscall(SYS_gettid);
    t->inh_rc = sched_getaffinity(0, sizeof t->inherited, &t->inherited);
    while (!t->stop) {
        volatile unsigned long x = 0;
        unsigned long j;
        for (j = 0; j < 100000; j++) x += j;
        t->cpu_seen = sched_getcpu();
    }
    return NULL;
}

int main(void)
{
    cpu_set_t all, cur, one;
    int n, sys_on, nproc_on, cinfo, k, ok, i;
    int cpus[64], ncpu = 0;

    CPU_ZERO(&all);
    if (sched_getaffinity(0, sizeof all, &all) != 0) { perror("sched_getaffinity"); return 1; }
    n = CPU_COUNT(&all);
    sys_on = count_list("/sys/devices/system/cpu/online");
    nproc_on = (int)sysconf(_SC_NPROCESSORS_ONLN);
    cinfo = cpuinfo_processors();
    check("count", n >= 1 && sys_on == n && nproc_on == n && cinfo == n,
          "sched_getaffinity=%d sys_cpu_online=%d sysconf_online=%d cpuinfo_processors=%d", n, sys_on, nproc_on, cinfo);
    for (k = 0; k < CPU_SETSIZE && ncpu < 64; k++) if (CPU_ISSET(k, &all)) cpus[ncpu++] = k;

    ok = 1;
    for (i = 0; i < 200; i++) { int c = sched_getcpu(); if (c < 0 || !CPU_ISSET(c, &all)) ok = 0; }
    check("getcpu", ok, "200 samples of sched_getcpu() inside the %d reported CPUs", n);

    CPU_ZERO(&one);
    errno = 0;
    ok = sched_setaffinity(0, sizeof one, &one) == -1 && errno == EINVAL;
    check("invalid", ok, "empty mask -> EINVAL (errno %d)", errno);
    if (n < 64) {
        CPU_SET(n + 1, &one);
        errno = 0;
        ok = sched_setaffinity(0, sizeof one, &one) == -1 && errno == EINVAL;
        check("invalid", ok, "mask with only CPU %d (>= N) -> EINVAL (errno %d)", n + 1, errno);
    }
    {   /* the raw syscall (glibc hides the kernel's return value) on a bad buffer: -EFAULT, never a huge positive length */
        long r = syscall(SYS_sched_getaffinity, 0, (unsigned)sizeof all, (void *)1);
        check("badptr", r == -1 && errno == EFAULT, "sched_getaffinity(bad pointer) raw return %ld errno %d (want -1/EFAULT)", r, errno);
    }
    if (getuid() == 0) {    /* Linux check_same_owner(): only the caller's euid is compared with the target's euid/uid */
        pid_t c = fork();
        if (c == 0) {
            cpu_set_t m;
            int e;
            CPU_ZERO(&m); CPU_SET(0, &m);
            if (seteuid(65534) != 0) _exit(2);
            errno = 0;
            e = sched_setaffinity(1, sizeof m, &m) == -1 ? errno : 0;     /* pid 1 is root-owned: EPERM (the caller still has real uid 0 and a saved uid of 0) */
            _exit(e == EPERM ? 0 : 1);
        } else {
            int st = 0;
            waitpid(c, &st, 0);
            check("owner", WIFEXITED(st) && WEXITSTATUS(st) == 0, "seteuid(nobody) then sched_setaffinity(root task) -> EPERM (child status 0x%x)", st);
        }
    }
    if (n < 2) {
        puts(failures ? "vcpu_affinity: FAIL" : "vcpu_affinity: ok (1 CPU: pin/inherit/other not applicable)");
        return failures != 0;
    }

    for (i = 0; i < ncpu; i++) {
        k = cpus[i];
        CPU_ZERO(&one); CPU_SET(k, &one);
        if (sched_setaffinity(0, sizeof one, &one) != 0) { check("pin", 0, "sched_setaffinity({%d}): %s", k, strerror(errno)); continue; }
        check("pin", samples_all_on(k, 200), "200 samples of sched_getcpu() all == %d", k);
        CPU_ZERO(&cur);
        check("getback", sched_getaffinity(0, sizeof cur, &cur) == 0 && mask_is_only(&cur, k), "getaffinity after pinning to %d = {%d}", k, k);
    }

    /* inheritance: pin to the LAST cpu, then thread + child */
    k = cpus[ncpu - 1];
    CPU_ZERO(&one); CPU_SET(k, &one);
    sched_setaffinity(0, sizeof one, &one);
    {
        struct targ t;
        pthread_t th;
        pid_t c;
        int st = 0;

        memset(&t, 0, sizeof t);
        pthread_create(&th, NULL, worker, &t);
        usleep(100000);
        check("inherit", t.inh_rc == 0 && mask_is_only(&t.inherited, k) && t.cpu_seen == k, "a pthread created after the pin starts with {%d} and runs there (sched_getcpu %d)", k, t.cpu_seen);
        c = fork();
        if (c == 0) {
            CPU_ZERO(&cur);
            if (!(sched_getaffinity(0, sizeof cur, &cur) == 0 && mask_is_only(&cur, k))) _exit(1);
            _exit(samples_all_on(k, 200) ? 0 : 2);          /* and its native thread REALLY runs there, not only reports it */
        }
        waitpid(c, &st, 0);
        check("inherit", WIFEXITED(st) && WEXITSTATUS(st) == 0, "a fork()ed child starts with {%d} and runs there (child status 0x%x)", k, st);

        /* another thread by tid */
        k = cpus[0];
        CPU_ZERO(&one); CPU_SET(k, &one);
        if (sched_setaffinity(t.tid, sizeof one, &one) != 0) check("other", 0, "sched_setaffinity(tid, {%d}): %s", k, strerror(errno));
        else {
            usleep(200000);
            check("other", t.cpu_seen == k, "the other thread (tid %d) runs on %d (sched_getcpu %d)", t.tid, k, t.cpu_seen);
        }
        t.stop = 1;
        pthread_join(th, NULL);
    }

    ok = sched_setaffinity(0, sizeof all, &all) == 0 && sched_getaffinity(0, sizeof cur, &cur) == 0;
    i = CPU_COUNT(&cur);
    check("restore", ok && i == n, "full mask restored: %d CPUs", i);
    puts(failures ? "vcpu_affinity: FAIL" : "vcpu_affinity: ok");
    return failures != 0;
}
