#define _GNU_SOURCE
#include <errno.h>
#include <inttypes.h>
#include <linux/filter.h>
#include <linux/seccomp.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/auxv.h>
#include <sys/syscall.h>
#include <unistd.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/wait.h>
#include <unistd.h>

/*
 * Raw-syscall fast path fixture (core/vec/vec_fast.c).  Static Linux child of the blocking PID 1 fixture; every measured call is a raw
 * `syscall` instruction (libc and its vDSO are never involved).  Two processes share the same Linux clocks:
 *
 *   P  the fast process: nothing installed, so every call it makes is eligible for the core's fast table;
 *   C  its child: PR_SET_SECCOMP with an allow-everything filter.  TIF_SECCOMP makes the Linux-side admission refuse, so every call C
 *      makes takes the ordinary Linux entry: the reference for the fast answers.
 *
 * Bracketing orders the two through pipes (happens-before): P reads a clock (fast) -> asks C -> C reads the same clock (slow) -> P reads
 * again; a fast/slow disagreement shows as before <= slow <= after failing.  Exact quantities (timezone, getcpu, clock_getres, every
 * errno of the clock-id and EFAULT matrices) must be identical in both.  Then the raw-call latency of each call in P, TSC bracketed
 * (the same fixture on a blob booted without --fastcall measures the ordinary path).
 *
 * Usage: fast_time_probe TSC_HZ [ITER]      Output: one JSON object per line, "fixture":"fast_time_probe"; "ok":false fails the run.
 */

#define NR_GETTIMEOFDAY 96
#define NR_TIME 201
#define NR_CLOCK_GETTIME 228
#define NR_CLOCK_GETRES 229
#define NR_GETCPU 309

static long sc(long n, long a, long b, long c)
{
    long r;

    __asm__ volatile("syscall" : "=a"(r) : "0"(n), "D"(a), "S"(b), "d"(c) : "rcx", "r11", "memory");
    return r;
}

static uint64_t tsc(void)
{
    unsigned lo, hi;

    __asm__ volatile("lfence; rdtsc" : "=a"(lo), "=d"(hi) : : "memory");
    return ((uint64_t)hi << 32) | lo;
}

static int g_ok = 1;
static char *g_lazy, *g_ro, *g_cross;                  /* mapped BEFORE fork: the reference process sees the same addresses */

static void emit(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void emit(const char *fmt, ...)
{
    char buf[1024];
    va_list ap;
    int n;

    va_start(ap, fmt);
    n = vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    if (n > 0)
        (void)!write(1, buf, (size_t)n);
}

#define FAIL(what) do { g_ok = 0; emit("{\"fixture\":\"fast_time_probe\",\"ok\":false,\"what\":\"%s\"}\n", what); } while (0)

/* One call.  mask bit 0: first output pointer = the local buffer; bit 1: second output pointer = local buffer + 16 (else a0/a1 are
 * passed literally, so the EFAULT matrix can name its own addresses).  Result layout in the local buffer: first output at +0, second at +16. */
struct req {
    int32_t op, mask;
    int64_t clock;                  /* passed to the syscall as a full 64-bit register: the kernel narrows it to clockid_t */
    uint64_t a0, a1;
};
struct rsp {
    int64_t rax;
    uint8_t buf[32];
};

static long do_req(const struct req *q, uint8_t *out)
{
    long p0 = (q->mask & 1) ? (long)out : (long)q->a0;
    long p1 = (q->mask & 2) ? (long)(out + 16) : (long)q->a1;

    switch (q->op) {
    case NR_CLOCK_GETTIME: return sc(NR_CLOCK_GETTIME, q->clock, p0, 0);
    case NR_CLOCK_GETRES: return sc(NR_CLOCK_GETRES, q->clock, p0, 0);
    case NR_GETTIMEOFDAY: return sc(NR_GETTIMEOFDAY, p0, p1, 0);
    case NR_TIME: return sc(NR_TIME, p0, 0, 0);
    case NR_GETCPU: return sc(NR_GETCPU, p0, p1, 0);
    default: return -ENOSYS;
    }
}

static int to_child[2], from_child[2];

static int rd_full(int fd, void *p, size_t n)
{
    size_t got = 0;

    while (got < n) {
        ssize_t r = read(fd, (char *)p + got, n - got);

        if (r <= 0)
            return -1;
        got += (size_t)r;
    }
    return 0;
}

static void child_main(void)
{
    struct sock_filter f[1] = { BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ALLOW) };
    struct sock_fprog p = { 1, f };
    struct req q;
    struct rsp r;

    if (prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) != 0 || prctl(PR_SET_SECCOMP, SECCOMP_MODE_FILTER, &p, 0, 0) != 0) {
        FAIL("child-seccomp-install");
        _exit(3);
    }
    for (;;) {
        if (rd_full(to_child[0], &q, sizeof(q)) != 0 || q.op < 0)
            _exit(0);
        memset(&r, 0, sizeof(r));
        r.rax = do_req(&q, r.buf);
        if (write(from_child[1], &r, sizeof(r)) != (ssize_t)sizeof(r))
            _exit(0);
    }
}

static struct rsp slow(int op, long clock, int mask, uint64_t a0, uint64_t a1)
{
    struct req q = { op, mask, clock, a0, a1 };
    struct rsp r;

    memset(&r, 0, sizeof(r));
    if (write(to_child[1], &q, sizeof(q)) != (ssize_t)sizeof(q) || rd_full(from_child[0], &r, sizeof(r)) != 0)
        r.rax = -9999;
    return r;
}

static long fast(int op, long clock, int mask, uint64_t a0, uint64_t a1, uint8_t *out)
{
    struct req q = { op, mask, clock, a0, a1 };

    return do_req(&q, out);
}

static int64_t ts_ns(const uint8_t *b)
{
    int64_t s, n;

    memcpy(&s, b, 8);
    memcpy(&n, b + 8, 8);
    return s * 1000000000ll + n;
}

static int64_t tv_us(const uint8_t *b)
{
    int64_t s, u;

    memcpy(&s, b, 8);
    memcpy(&u, b + 8, 8);
    return s * 1000000ll + u;
}

/* ---- A: bracketing ---- */
static void phase_bracket(unsigned iterations)
{
    static const int clocks[] = { 0, 1, 4, 5, 6, 7, 11 };
    unsigned c, i, viol, tzbad = 0, timeviol = 0, cpubad = 0;

    for (c = 0; c < sizeof(clocks) / sizeof(clocks[0]); c++) {
        int64_t worst_before = 0, worst_after = 0, max_gap = 0;

        viol = 0;
        for (i = 0; i < iterations; i++) {
            uint8_t a[32], b[32];
            struct rsp s;
            int64_t t0, tm, t1;
            long ra, rb;

            ra = fast(NR_CLOCK_GETTIME, clocks[c], 1, 0, 0, a);
            s = slow(NR_CLOCK_GETTIME, clocks[c], 1, 0, 0);
            rb = fast(NR_CLOCK_GETTIME, clocks[c], 1, 0, 0, b);
            if (ra != 0 || rb != 0 || s.rax != 0) {
                emit("{\"fixture\":\"fast_time_probe\",\"ok\":false,\"what\":\"bracket-errno\",\"clock\":%d,\"fast\":%ld,\"slow\":%ld}\n", clocks[c], ra, (long)s.rax);
                g_ok = 0;
                return;
            }
            t0 = ts_ns(a); tm = ts_ns(s.buf); t1 = ts_ns(b);
            if (tm < t0 && t0 - tm > worst_before) worst_before = t0 - tm;
            if (tm > t1 && tm - t1 > worst_after) worst_after = tm - t1;
            if (t1 - t0 > max_gap) max_gap = t1 - t0;
            if (tm < t0 || tm > t1) viol++;
        }
        emit("{\"fixture\":\"fast_time_probe\",\"event\":\"clock-bracket\",\"clock_id\":%d,\"iterations\":%u,\"violations\":%u,"
             "\"worst_before_ns\":%" PRId64 ",\"worst_after_ns\":%" PRId64 ",\"max_gap_ns\":%" PRId64 ",\"ok\":%s}\n",
             clocks[c], iterations, viol, worst_before, worst_after, max_gap, viol == 0 ? "true" : "false");
        if (viol)
            g_ok = 0;
    }
    viol = 0;
    for (i = 0; i < iterations; i++) {
        uint8_t a[32], b[32];
        struct rsp s;
        long r0, r1, ta, tb;

        r0 = fast(NR_GETTIMEOFDAY, 0, 3, 0, 0, a);
        s = slow(NR_GETTIMEOFDAY, 0, 3, 0, 0);
        r1 = fast(NR_GETTIMEOFDAY, 0, 3, 0, 0, b);
        if (r0 != 0 || r1 != 0 || s.rax != 0) {
            emit("{\"fixture\":\"fast_time_probe\",\"ok\":false,\"what\":\"gettimeofday-errno\",\"fast\":%ld,\"slow\":%ld}\n", r0, (long)s.rax);
            g_ok = 0;
            return;
        }
        if (tv_us(s.buf) < tv_us(a) || tv_us(s.buf) > tv_us(b))
            viol++;
        if (memcmp(a + 16, s.buf + 16, 8) != 0)
            tzbad++;                                                    /* timezone words: exact */
        ta = fast(NR_TIME, 0, 0, 0, 0, a);
        s = slow(NR_TIME, 0, 0, 0, 0);
        tb = fast(NR_TIME, 0, 0, 0, 0, b);
        if (s.rax < ta || s.rax > tb || ta < 0)
            timeviol++;
        r0 = fast(NR_GETCPU, 0, 3, 0, 0, a);
        s = slow(NR_GETCPU, 0, 3, 0, 0);
        if (r0 != 0 || s.rax != 0 || memcmp(a, s.buf, 4) != 0 || memcmp(a + 16, s.buf + 16, 4) != 0) {
            if (cpubad == 0) {
                uint32_t fc, fn, sc_, sn;

                memcpy(&fc, a, 4); memcpy(&fn, a + 16, 4); memcpy(&sc_, s.buf, 4); memcpy(&sn, s.buf + 16, 4);
                emit("{\"fixture\":\"fast_time_probe\",\"event\":\"getcpu-first-mismatch\",\"fast_ret\":%ld,\"slow_ret\":%ld,\"fast_cpu\":%u,\"slow_cpu\":%u,\"fast_node\":%u,\"slow_node\":%u}\n",
                     r0, (long)s.rax, fc, sc_, fn, sn);
            }
            cpubad++;
        }
    }
    emit("{\"fixture\":\"fast_time_probe\",\"event\":\"gettimeofday-bracket\",\"iterations\":%u,\"violations\":%u,\"tz_mismatch\":%u,\"ok\":%s}\n",
         iterations, viol, tzbad, (viol || tzbad) ? "false" : "true");
    emit("{\"fixture\":\"fast_time_probe\",\"event\":\"time-bracket\",\"iterations\":%u,\"violations\":%u,\"ok\":%s}\n", iterations, timeviol, timeviol ? "false" : "true");
    emit("{\"fixture\":\"fast_time_probe\",\"event\":\"getcpu-exact\",\"iterations\":%u,\"mismatch\":%u,\"ok\":%s}\n", iterations, cpubad, cpubad ? "false" : "true");
    if (viol || tzbad || timeviol || cpubad)
        g_ok = 0;
}

/* ---- B: every clock id, fast process vs slow reference: identical result codes; exact clock_getres values ---- */
static void phase_matrix(void)
{
    static const long ids[] = { 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17, 31, 32, 100, -1, -2, 0x7fffffffl, -0x80000000l, 0x100000001l, 0x100000007l, -0x100000000l };
    unsigned i, bad = 0;

    for (i = 0; i < sizeof(ids) / sizeof(ids[0]); i++) {
        int op;

        for (op = 0; op < 2; op++) {
            int o = op ? NR_CLOCK_GETRES : NR_CLOCK_GETTIME;
            uint8_t a[32];
            struct rsp s;
            long rf;

            memset(a, 0, sizeof(a));
            rf = fast(o, ids[i], 1, 0, 0, a);
            s = slow(o, ids[i], 1, 0, 0);
            if (rf != s.rax) {
                bad++;
                g_ok = 0;
                emit("{\"fixture\":\"fast_time_probe\",\"ok\":false,\"what\":\"matrix-result\",\"op\":%d,\"clock\":%ld,\"fast\":%ld,\"slow\":%ld}\n", o, ids[i], rf, (long)s.rax);
            } else if (op && rf == 0 && memcmp(a, s.buf, 16) != 0) {
                bad++;
                g_ok = 0;
                emit("{\"fixture\":\"fast_time_probe\",\"ok\":false,\"what\":\"getres-value\",\"clock\":%ld}\n", ids[i]);
            }
        }
    }
    emit("{\"fixture\":\"fast_time_probe\",\"event\":\"clock-matrix\",\"ids\":%zu,\"mismatches\":%u,\"ok\":%s}\n", sizeof(ids) / sizeof(ids[0]), bad, bad ? "false" : "true");
}

/* ---- C: EFAULT / lazy page / read-only page / page-crossing / vvar outputs: the fast process and the reference agree ---- */
static void phase_efault(void)
{
    static const int ops[] = { NR_CLOCK_GETTIME, NR_CLOCK_GETRES, NR_GETTIMEOFDAY, NR_TIME, NR_GETCPU };
    struct { const char *name; uint64_t addr; } cases[8];
    unsigned n = 0, i, op, bad = 0;
    char *lazy = g_lazy, *ro = g_ro, *cross = g_cross;
    unsigned long vdso = getauxval(AT_SYSINFO_EHDR);

    cases[n].name = "null"; cases[n++].addr = 0;
    cases[n].name = "low"; cases[n++].addr = 16;
    cases[n].name = "kernel"; cases[n++].addr = 0xffff800000001000ull;
    cases[n].name = "lazy-anon"; cases[n++].addr = (uint64_t)(uintptr_t)(lazy + 4096);
    cases[n].name = "readonly"; cases[n++].addr = (uint64_t)(uintptr_t)ro;
    cases[n].name = "page-crossing"; cases[n++].addr = (uint64_t)(uintptr_t)(cross + 4096 - 8);
    cases[n].name = "vvar"; cases[n++].addr = vdso ? vdso - 4096 * 4 : 0x1000;
    for (i = 0; i < n; i++) {
        for (op = 0; op < 5; op++) {
            uint8_t out[32];
            struct rsp s;
            long rf;

            /* the address under test is the first output (tv / timespec / tloc / cpu); the second output stays NULL (valid) */
            rf = fast(ops[op], 1, 0, cases[i].addr, 0, out);
            s = slow(ops[op], 1, 0, cases[i].addr, 0);
            if ((rf >= 0) != (s.rax >= 0) || (rf < 0 && rf != s.rax)) {
                bad++;
                g_ok = 0;
                emit("{\"fixture\":\"fast_time_probe\",\"ok\":false,\"what\":\"efault-mismatch\",\"case\":\"%s\",\"op\":%d,\"fast\":%ld,\"slow\":%ld}\n",
                     cases[i].name, ops[op], rf, (long)s.rax);
            }
        }
    }
    emit("{\"fixture\":\"fast_time_probe\",\"event\":\"efault-matrix\",\"cases\":%u,\"mismatches\":%u,\"ok\":%s}\n", n, bad, bad ? "false" : "true");
}

/* ---- D: latency of the raw calls in P ---- */
static int cmp_u64(const void *a, const void *b)
{
    uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;

    return x < y ? -1 : x > y;
}

static void phase_latency(uint64_t hz, unsigned iterations)
{
    static const struct { const char *name; int nr; int clock; } calls[] = {
        { "clock_gettime-monotonic", NR_CLOCK_GETTIME, 1 }, { "clock_gettime-realtime", NR_CLOCK_GETTIME, 0 },
        { "clock_gettime-monotonic-coarse", NR_CLOCK_GETTIME, 6 }, { "gettimeofday", NR_GETTIMEOFDAY, 0 },
        { "time", NR_TIME, 0 }, { "getcpu", NR_GETCPU, 0 }, { "clock_getres", NR_CLOCK_GETRES, 1 },
    };
    uint64_t *s = malloc(iterations * sizeof(uint64_t));
    static uint64_t floor_s[10001];
    unsigned c, i;
    uint64_t f50;

    if (s == NULL) {
        FAIL("latency-malloc");
        return;
    }
    for (i = 0; i < 10001; i++) {
        uint64_t t0 = tsc();

        floor_s[i] = tsc() - t0;                                       /* the cost of the measurement itself */
    }
    qsort(floor_s, 10001, sizeof(uint64_t), cmp_u64);
    f50 = floor_s[5000];
    for (c = 0; c < sizeof(calls) / sizeof(calls[0]); c++) {
        uint8_t o[32];
        struct req q = { calls[c].nr, 3, calls[c].clock, 0, 0 };
        uint64_t p50, p99;

        for (i = 0; i < 2000; i++)
            (void)do_req(&q, o);
        for (i = 0; i < iterations; i++) {
            uint64_t t0 = tsc();

            (void)do_req(&q, o);
            s[i] = tsc() - t0;
        }
        qsort(s, iterations, sizeof(uint64_t), cmp_u64);
        p50 = s[iterations / 2];
        p99 = s[iterations * 99 / 100];
        emit("{\"fixture\":\"fast_time_probe\",\"event\":\"latency\",\"call\":\"%s\",\"process\":\"P\",\"iterations\":%u,\"p50_tsc\":%llu,"
             "\"p99_tsc\":%llu,\"floor_p50_tsc\":%llu,\"p50_ns\":%llu,\"p99_ns\":%llu,\"ok\":true}\n",
             calls[c].name, iterations, (unsigned long long)p50, (unsigned long long)p99, (unsigned long long)f50,
             (unsigned long long)(p50 * 1000000000ull / hz), (unsigned long long)(p99 * 1000000000ull / hz));
    }
    free(s);
}

/* getcpu names the host CPU the thread runs on (since fbe2bcdb; it used to be 0 on the one Linux CPU).  The fast answer (this process) and the slow answer
 * (the seccomp child) are only comparable on the same CPU: confine this process, before the fork that creates the child, to the CPU it starts on. */
static int pin_to_current_cpu(void)
{
    unsigned cpu = 0, node = 0;
    unsigned long mask;

    if (syscall(SYS_getcpu, &cpu, &node, NULL) != 0 || cpu >= 64)
        return -1;
    mask = 1UL << cpu;
    return syscall(SYS_sched_setaffinity, 0, sizeof mask, &mask) == 0 ? 0 : -1;
}

int main(int argc, char **argv)
{
    uint64_t hz = argc > 1 ? strtoull(argv[1], NULL, 10) : 0;
    unsigned iters = argc > 2 ? (unsigned)strtoul(argv[2], NULL, 10) : 200000;
    struct rsp warm;
    pid_t pid;
    int st = 0;

    if (hz == 0) {
        FAIL("tsc-frequency-argument");
        return 2;
    }
    if (pipe(to_child) || pipe(from_child)) {
        FAIL("pipe");
        return 2;
    }
    g_lazy = mmap(NULL, 3 * 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);   /* untouched: Linux faults it in */
    g_ro = mmap(NULL, 4096, PROT_READ, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    g_cross = mmap(NULL, 2 * 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (g_lazy == MAP_FAILED || g_ro == MAP_FAILED || g_cross == MAP_FAILED) {
        FAIL("efault-mmap");
        return 2;
    }
    munmap(g_cross + 4096, 4096);                                        /* the second page of the crossing buffer is gone */
    if (pin_to_current_cpu() != 0) {
        FAIL("getcpu-pin");
        return 1;
    }
    pid = fork();
    if (pid == 0) {
        child_main();
        _exit(0);
    }
    if (pid < 0) {
        FAIL("fork");
        return 2;
    }
    {
        uint8_t rt[32];
        long rr = fast(NR_CLOCK_GETTIME, 0, 1, 0, 0, rt);                 /* CLOCK_REALTIME in Unix seconds: the driver compares it with the host's date */
        long long sec;

        memcpy(&sec, rt, 8);
        emit("{\"fixture\":\"fast_time_probe\",\"event\":\"ready\",\"pid\":%d,\"child\":%d,\"iterations\":%u,\"realtime_sec\":%lld,\"realtime_rc\":%ld,\"ok\":true}\n",
             (int)getpid(), (int)pid, iters, sec, rr);
    }
    warm = slow(NR_CLOCK_GETTIME, 1, 1, 0, 0);
    if (warm.rax != 0) {
        FAIL("reference-process");
        return 2;
    }
    phase_bracket(2000);
    phase_matrix();
    phase_efault();
    phase_latency(hz, iters);
    {
        struct req q = { -1, 0, 0, 0, 0 };

        (void)!write(to_child[1], &q, sizeof(q));
    }
    waitpid(pid, &st, 0);
    {
        uint8_t rt[32];
        long long sec;

        (void)fast(NR_CLOCK_GETTIME, 0, 1, 0, 0, rt);
        memcpy(&sec, rt, 8);
        emit("{\"fixture\":\"fast_time_probe\",\"event\":\"done\",\"child_status\":%d,\"realtime_sec\":%lld,\"ok\":%s}\n", st, sec, g_ok && st == 0 ? "true" : "false");
    }
    return g_ok ? 0 : 1;
}
