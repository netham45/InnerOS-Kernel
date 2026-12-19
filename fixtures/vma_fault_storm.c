/*
 * vma_fault_storm: multi-threaded page-fault storm with concurrent mmap/munmap/mprotect churn, for the per-VMA-lock first step of the guest's page-fault handler
 * (kernel ext_user/mm_fault.inc, CONFIG_PER_VMA_LOCK, kill switch lkl_vma_lock; scripts/core-vmastorm.py).  Also runnable on any Linux.
 *
 *   vma_fault_storm run <secs> <fault_threads> <churn_threads> <MiB> [file]
 *
 * Fault threads own disjoint pages of three regions and verify every byte they read:
 *   anon   zero-fill: read (must be 0: the zero page after a zap, never a stale mapping), write a stamp, read it back, then madvise(MADV_DONTNEED) half of the time
 *   file   MAP_PRIVATE of a pattern file: read (page-cache pattern), write half of the time (COW, then stamp readback), MADV_DONTNEED to refault
 *   victim a region the churn threads mprotect(PROT_NONE / RW) and split; a SEGV (siglongjmp) is expected while protected, content is verified when readable
 * Churn threads loop mmap -> touch -> mprotect split/merge -> verify -> munmap of random small anonymous regions next to the others (VMA merges, splits and the mmap_lock writers
 * the faulting threads race), and flip the victim's protection.
 *
 * One JSON object per line: {"fixture":"vma_fault_storm","event":"result",...} with fault counts and per-first-touch latency (microseconds: mean, p50, p90, p99, p99.9, max), churn ops, bad (corruption)
 * count and segv count.  ok is true only with bad == 0 and every thread finished.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <pthread.h>
#include <setjmp.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#define PG 4096UL
#define LB 4                            /* latency buckets: 4 per power of two of nanoseconds */
#define NB (40 * LB)

static uint64_t now_ns(void)
{
    struct timespec ts;

    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static unsigned bucket(uint64_t ns)
{
    unsigned lg, sub, i;

    if (ns < 4)
        return (unsigned)ns;
    lg = 63 - (unsigned)__builtin_clzll(ns);
    sub = (unsigned)((ns >> (lg - 2)) & 3);
    i = lg * LB + sub;
    return i < NB ? i : NB - 1;
}

static uint64_t bucket_hi(unsigned i)
{
    unsigned lg = i / LB, sub = i % LB;

    return lg >= 2 ? ((uint64_t)(4 + sub + 1) << (lg - 2)) : ((uint64_t)1 << (lg + 1));
}

struct hist { uint64_t n, sum, max, b[NB]; };

static void hadd(struct hist *h, uint64_t ns)
{
    h->n++;
    h->sum += ns;
    if (ns > h->max)
        h->max = ns;
    h->b[bucket(ns)]++;
}

static uint64_t hq(const struct hist *h, double q)
{
    uint64_t want = (uint64_t)(h->n * q), seen = 0;
    unsigned i;

    for (i = 0; i < NB; i++) {
        seen += h->b[i];
        if (seen > want)
            return bucket_hi(i);
    }
    return h->max;
}

static char *R, *F, *V;                 /* anon, file, victim regions */
static size_t rpages, fpages, vpages;
static unsigned nfault, nchurn;
static volatile int stop;
static uint64_t bad, segv, churn_ops, churn_bad, faults;
static pthread_barrier_t go;

static __thread sigjmp_buf jb;
static __thread volatile int armed;

static void on_segv(int sig, siginfo_t *si, void *uc)
{
    (void)si; (void)uc;
    if (armed)
        siglongjmp(jb, 1);
    signal(sig, SIG_DFL);
    raise(sig);
}

static uint64_t rnd(uint64_t *s)
{
    *s ^= *s << 13; *s ^= *s >> 7; *s ^= *s << 17;
    return *s;
}

static uint64_t stamp(unsigned t, size_t page, uint64_t gen)
{
    return ((uint64_t)(t + 1) << 56) ^ ((uint64_t)page << 20) ^ gen ^ 0x5a5a5a5a5a5a5a5aull;
}

static uint64_t file_word(size_t page, unsigned w)
{
    return ((uint64_t)page << 8) ^ w ^ 0xf11ef11ef11e0000ull;
}

struct ft { unsigned t; uint64_t seed, ok_ops, bad, segv, faults; struct hist lat; };

static inline uint64_t tsc_ns_start(void) { return now_ns(); }

static void note(struct ft *f, uint64_t t0)
{
    hadd(&f->lat, now_ns() - t0);
    f->faults++;
}

static void *fault_main(void *arg)
{
    struct ft *f = arg;
    struct sigaction sa;
    volatile uint64_t gen = 1;
    uint64_t *last = calloc(rpages / nfault + 1, sizeof(uint64_t));          /* the generation each of my anon pages holds (0 = zero) */
    unsigned w;

    memset(&sa, 0, sizeof(sa));
    sa.sa_sigaction = on_segv;
    sa.sa_flags = SA_SIGINFO | SA_NODEFER;
    sigaction(SIGSEGV, &sa, NULL);
    pthread_barrier_wait(&go);
    while (!stop) {
        uint64_t r = rnd(&f->seed), t0;
        size_t p;
        volatile uint64_t *a;

        /* anon: my pages are p % nfault == t */
        p = (r % (rpages / nfault)) * nfault + f->t;
        a = (volatile uint64_t *)(R + p * PG);
        t0 = tsc_ns_start();
        if (a[3] != (last[p / nfault] ? stamp(f->t, p, last[p / nfault]) + 3 : 0))     /* a zapped / never-touched page reads zero, a written one its stamp */
            f->bad++;
        note(f, t0);
        gen++;
        t0 = tsc_ns_start();
        for (w = 0; w < 8; w++)
            a[w] = stamp(f->t, p, gen) + w;
        note(f, t0);                            /* the write to the zero page: COW fault */
        for (w = 0; w < 8; w++)
            if (a[w] != stamp(f->t, p, gen) + w)
                f->bad++;
        last[p / nfault] = gen;
        if (r & 0x100) {
            madvise((void *)a, PG, MADV_DONTNEED);
            last[p / nfault] = 0;
        } else {
            for (w = 0; w < 8; w++)
                if (a[w] != stamp(f->t, p, gen) + w)
                    f->bad++;
        }

        /* file: private mapping of the pattern file */
        if (fpages) {
            p = ((r >> 17) % (fpages / nfault)) * nfault + f->t;
            a = (volatile uint64_t *)(F + p * PG);
            t0 = tsc_ns_start();
            if (a[5] != file_word(p, 5))
                f->bad++;
            note(f, t0);
            if (r & 0x200) {
                t0 = tsc_ns_start();
                a[1] = stamp(f->t, p, gen);
                note(f, t0);
                if (a[1] != stamp(f->t, p, gen) || a[5] != file_word(p, 5))
                    f->bad++;
            }
            if (r & 0x400)
                madvise((void *)a, PG, MADV_DONTNEED);
        }

        /* victim: the churn threads flip its protection; SEGV is allowed, wrong content is not */
        if (vpages) {
            p = ((r >> 29) % (vpages / nfault)) * nfault + f->t;
            a = (volatile uint64_t *)(V + p * PG);
            if (sigsetjmp(jb, 1) == 0) {
                armed = 1;
                t0 = tsc_ns_start();
                a[0] = stamp(f->t, p, gen);
                note(f, t0);
                if (a[0] != stamp(f->t, p, gen))
                    f->bad++;
                armed = 0;
            } else {
                armed = 0;
                f->segv++;
            }
            if (r & 0x800)
                madvise((void *)a, PG, MADV_DONTNEED);
        }
        f->ok_ops++;
    }
    return NULL;
}

struct cs { unsigned t; uint64_t seed, ops, bad; };

static void *churn_main(void *arg)
{
    struct cs *c = arg;

    pthread_barrier_wait(&go);
    while (!stop) {
        uint64_t r = rnd(&c->seed);
        size_t n = 1 + r % 64, i;
        volatile uint64_t *m = mmap(NULL, n * PG, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);

        if (m == MAP_FAILED)
            continue;
        for (i = 0; i < n; i++)
            m[i * PG / 8] = stamp(c->t, i, r);
        if (n > 1) {
            mprotect((void *)m, (n / 2) * PG, PROT_READ);               /* splits the VMA */
            mprotect((void *)m, (n / 2) * PG, PROT_READ | PROT_WRITE);  /* and merges it again */
        }
        for (i = 0; i < n; i++)
            if (m[i * PG / 8] != stamp(c->t, i, r))
                c->bad++;
        if (r & 0x1000)
            madvise((void *)m, n * PG, MADV_DONTNEED);
        munmap((void *)m, n * PG);
        c->ops++;
        if (vpages && (r & 0x7) == 0) {                                 /* flip the victim region */
            size_t off = (r >> 8) % vpages, len = 1 + (r >> 24) % (vpages - off);

            mprotect(V + off * PG, len * PG, (r & 0x8) ? PROT_NONE : PROT_READ | PROT_WRITE);
            mprotect(V + off * PG, len * PG, PROT_READ | PROT_WRITE);
        }
    }
    return NULL;
}

#define NSPLIT 40

/* The numbers of /proc/lkl_fsplit in file order (kernel mm_fault.inc lkl_fsplit_show); returns how many. */
static int read_split(uint64_t *out)
{
    char buf[2048], *p, *e;
    int fd = open("/proc/lkl_fsplit", O_RDONLY), n = 0;
    ssize_t len;

    if (fd < 0)
        return 0;
    len = read(fd, buf, sizeof(buf) - 1);
    close(fd);
    if (len <= 0)
        return 0;
    buf[len] = 0;
    for (p = buf; *p && n < NSPLIT; ) {
        if (*p >= '0' && *p <= '9') {
            out[n++] = strtoull(p, &e, 10);
            p = e;
        } else {
            p++;
        }
    }
    return n;
}

static const char *set_vma_lock(const char *want)
{
    static char cur[8];
    int fd = open("/sys/module/kernel/parameters/lkl_vma_lock", O_RDWR);
    ssize_t n;

    if (fd < 0)
        return "absent";
    if (want && *want) {
        if (write(fd, *want == '0' ? "N" : "Y", 1) != 1)
            snprintf(cur, sizeof(cur), "werr");
    }
    lseek(fd, 0, SEEK_SET);
    n = read(fd, cur, sizeof(cur) - 1);
    close(fd);
    cur[n > 0 ? n : 0] = 0;
    if (n > 0 && cur[n - 1] == '\n')
        cur[n - 1] = 0;
    return cur;
}

/* sys mode: `vma_fault_storm sys <secs> <threads> [knob value]`: every thread loops over cheap real syscalls (getpgid, times, getrusage, sched_yield; no device nodes), each of which takes the lease
 * and ends it again, for <secs>; optionally first sets /sys/module/kernel/parameters/<knob> to value (0 / 1).  Prints ops/s and the knob state.  The knobs of docs/PS5_SYSCALL_TIMING.md 13.2 (lkl_park_fast,
 * lkl_lend_once) and the per-VMA lock (lkl_vma_lock) are the ones this is used with. */
#include <sys/resource.h>
#include <sched.h>
#include <sys/times.h>
#include <sys/syscall.h>
struct sysw { uint64_t ops; };
static void *sys_main_thread(void *arg)
{
    struct sysw *w = arg;
    struct rusage ru;
    struct tms tb;

    pthread_barrier_wait(&go);
    while (!stop) {
        if (syscall(SYS_getpgid, 0) < 0) { w->ops = ~0ull; return NULL; }
        (void)times(&tb);
        getrusage(RUSAGE_SELF, &ru);
        sched_yield();
        w->ops += 4;
    }
    return NULL;
}

static int sys_main(int argc, char **argv)
{
    unsigned secs = (unsigned)atoi(argv[2]), n = (unsigned)atoi(argv[3]), i;
    char path[160], cur[8] = "absent";
    uint64_t t0, total = 0;
    struct sysw *w = calloc(n, sizeof(*w));
    pthread_t *th = calloc(n, sizeof(*th));
    int bad = 0;

    if (argc > 5) {
        int fd;

        snprintf(path, sizeof(path), "/sys/module/kernel/parameters/%s", argv[4]);
        fd = open(path, O_RDWR);
        if (fd >= 0) {
            ssize_t k;

            if (write(fd, *argv[5] == '0' ? "N" : "Y", 1) != 1)
                snprintf(cur, sizeof(cur), "werr");
            lseek(fd, 0, SEEK_SET);
            k = read(fd, cur, sizeof(cur) - 1);
            cur[k > 0 ? k : 0] = 0;
            if (k > 0 && cur[k - 1] == '\n')
                cur[k - 1] = 0;
            close(fd);
        }
    }
    pthread_barrier_init(&go, NULL, n + 1);
    for (i = 0; i < n; i++) {
        w[i].ops = 0;
        pthread_create(&th[i], NULL, sys_main_thread, &w[i]);
    }
    pthread_barrier_wait(&go);
    t0 = now_ns();
    sleep(secs);
    stop = 1;
    for (i = 0; i < n; i++)
        pthread_join(th[i], NULL);
    for (i = 0; i < n; i++) {
        if (w[i].ops == ~0ull)
            bad++;
        else
            total += w[i].ops;
    }
    printf("{\"fixture\":\"vma_fault_storm\",\"event\":\"sysresult\",\"knob\":\"%s\",\"state\":\"%s\",\"threads\":%u,\"secs\":%.3f,\"ops\":%" PRIu64 ",\"ops_per_s\":%.0f,\"bad\":%d,\"ok\":%s}\n",
           argc > 5 ? argv[4] : "", cur, n, (now_ns() - t0) / 1e9, total, total / ((now_ns() - t0) / 1e9), bad, bad ? "false" : "true");
    return bad ? 1 : 0;
}

int main(int argc, char **argv)
{
    unsigned secs, i, mib;
    const char *file;
    struct ft *fts;
    struct cs *css;
    pthread_t *th;
    struct sigaction sa;
    uint64_t t0, t1, ops = 0, flt = 0;
    struct hist all;
    int fd = -1, nsplit0 = 0, nsplit1 = 0;
    uint64_t split0[NSPLIT], split1[NSPLIT];
    char vlock_state[16];

    if (argc >= 4 && !strcmp(argv[1], "sys"))
        return sys_main(argc, argv);
    if (argc < 6 || strcmp(argv[1], "run")) {
        fprintf(stderr, "usage: %s run <secs> <fault_threads> <churn_threads> <MiB> [file]\n", argv[0]);
        return 2;
    }
    secs = (unsigned)atoi(argv[2]);
    nfault = (unsigned)atoi(argv[3]);
    nchurn = (unsigned)atoi(argv[4]);
    mib = (unsigned)atoi(argv[5]);
    file = argc > 6 && argv[6][0] ? argv[6] : "/tmp/vma_fault_storm.dat";
    if (!nfault || !secs || !mib) {
        fprintf(stderr, "bad arguments\n");
        return 2;
    }
    memset(&sa, 0, sizeof(sa));
    sa.sa_sigaction = on_segv;
    sa.sa_flags = SA_SIGINFO | SA_NODEFER;
    sigaction(SIGSEGV, &sa, NULL);
    rpages = (size_t)mib * 256 / nfault * nfault;
    fpages = (size_t)mib * 64 / nfault * nfault;
    vpages = nchurn ? (size_t)mib * 16 / nfault * nfault : 0;
    R = mmap(NULL, rpages * PG, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (R == MAP_FAILED) { printf("{\"fixture\":\"vma_fault_storm\",\"event\":\"error\",\"what\":\"mmap anon\",\"errno\":%d}\n", errno); return 1; }
    if (vpages) {
        V = mmap(NULL, vpages * PG, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (V == MAP_FAILED) { printf("{\"fixture\":\"vma_fault_storm\",\"event\":\"error\",\"what\":\"mmap victim\",\"errno\":%d}\n", errno); return 1; }
    }
    fd = open(file, O_RDWR | O_CREAT | O_TRUNC, 0600);
    if (fd < 0 || ftruncate(fd, (off_t)fpages * PG) != 0) {
        printf("{\"fixture\":\"vma_fault_storm\",\"event\":\"error\",\"what\":\"file\",\"errno\":%d}\n", errno);
        return 1;
    }
    for (i = 0; i < fpages; i++) {
        uint64_t buf[PG / 8];
        unsigned w;

        for (w = 0; w < PG / 8; w++)
            buf[w] = file_word(i, w);
        if (pwrite(fd, buf, PG, (off_t)i * PG) != (ssize_t)PG) {
            printf("{\"fixture\":\"vma_fault_storm\",\"event\":\"error\",\"what\":\"pwrite\",\"errno\":%d}\n", errno);
            return 1;
        }
    }
    fsync(fd);
    F = mmap(NULL, fpages * PG, PROT_READ | PROT_WRITE, MAP_PRIVATE, fd, 0);
    if (F == MAP_FAILED) { printf("{\"fixture\":\"vma_fault_storm\",\"event\":\"error\",\"what\":\"mmap file\",\"errno\":%d}\n", errno); return 1; }
    fts = calloc(nfault, sizeof(*fts));
    css = calloc(nchurn ? nchurn : 1, sizeof(*css));
    th = calloc(nfault + nchurn, sizeof(*th));
    pthread_barrier_init(&go, NULL, nfault + nchurn + 1);
    for (i = 0; i < nfault; i++) {
        fts[i].t = i;
        fts[i].seed = 0x9e3779b97f4a7c15ull * (i + 1);
        pthread_create(&th[i], NULL, fault_main, &fts[i]);
    }
    for (i = 0; i < nchurn; i++) {
        css[i].t = nfault + i;
        css[i].seed = 0xc2b2ae3d27d4eb4full * (i + 1);
        pthread_create(&th[nfault + i], NULL, churn_main, &css[i]);
    }
    {
        const char *vl = set_vma_lock(argc > 7 ? argv[7] : NULL);       /* optional 7th argument: 0 / 1 sets the kill switch (lkl_vma_lock) */

        nsplit0 = read_split(split0);
        snprintf(vlock_state, sizeof(vlock_state), "%s", vl);
    }
    pthread_barrier_wait(&go);
    t0 = now_ns();
    sleep(secs);
    stop = 1;
    for (i = 0; i < nfault + nchurn; i++)
        pthread_join(th[i], NULL);
    t1 = now_ns();
    nsplit1 = read_split(split1);
    memset(&all, 0, sizeof(all));
    for (i = 0; i < nfault; i++) {
        unsigned b;

        bad += fts[i].bad; segv += fts[i].segv; flt += fts[i].faults; ops += fts[i].ok_ops;
        all.n += fts[i].lat.n; all.sum += fts[i].lat.sum;
        if (fts[i].lat.max > all.max)
            all.max = fts[i].lat.max;
        for (b = 0; b < NB; b++)
            all.b[b] += fts[i].lat.b[b];
    }
    for (i = 0; i < nchurn; i++) {
        churn_ops += css[i].ops;
        churn_bad += css[i].bad;
    }
    faults = flt;
    printf("{\"fixture\":\"vma_fault_storm\",\"event\":\"result\",\"secs\":%.3f,\"fault_threads\":%u,\"churn_threads\":%u,\"mib\":%u,\"loops\":%" PRIu64 ",\"touches\":%" PRIu64
           ",\"touches_per_s\":%.0f,\"churn_ops\":%" PRIu64 ",\"churn_ops_per_s\":%.0f,\"bad\":%" PRIu64 ",\"churn_bad\":%" PRIu64 ",\"segv\":%" PRIu64
           ",\"mean_us\":%.2f,\"p50_us\":%.2f,\"p90_us\":%.2f,\"p99_us\":%.2f,\"p999_us\":%.2f,\"max_us\":%.2f,\"ok\":%s}\n",
           (t1 - t0) / 1e9, nfault, nchurn, mib, ops, faults, faults / ((t1 - t0) / 1e9), churn_ops, churn_ops / ((t1 - t0) / 1e9), bad, churn_bad, segv,
           all.n ? all.sum / 1e3 / all.n : 0.0, hq(&all, 0.5) / 1e3, hq(&all, 0.9) / 1e3, hq(&all, 0.99) / 1e3, hq(&all, 0.999) / 1e3, all.max / 1e3,
           (bad == 0 && churn_bad == 0 && ops > 0) ? "true" : "false");
    printf("{\"fixture\":\"vma_fault_storm\",\"event\":\"fsplit\",\"vma_lock\":\"%s\",\"n\":%d,\"delta\":[", vlock_state, nsplit1 < nsplit0 ? nsplit1 : nsplit0);
    for (i = 0; i < (unsigned)(nsplit1 < nsplit0 ? nsplit1 : nsplit0); i++)
        printf("%s%" PRIu64, i ? "," : "", split1[i] - split0[i]);
    printf("]}\n");
    unlink(file);
    return (bad || churn_bad) ? 1 : 0;
}
