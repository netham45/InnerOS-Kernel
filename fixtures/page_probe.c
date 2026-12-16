/* page_probe.c: guest-visible semantics of independent 4 KiB pages: no operation on one page may change a neighbour inside the same aligned 16 KiB group (the 16 KiB native granule of the Sony host is gone; the guest, the projection ABI and the PS5 user tables are 4 KiB, docs/PS5_OWNED_PAGE_TABLES.md).  Pure Linux ABI, deterministic, self-checking: it must pass on a stock
 * Linux host, on the FreeBSD tiers and on the PS5.  A violated invariant shows up as a wrong byte, a missing or
 * spurious fault, or a SIGBUS.  usage: page_probe [--shared] ; prints one line per scenario ("ok <name>" / "FAIL <name>: why"), exit 0 = all ok.
 * Scenarios: per-page permissions inside a 16 KiB group; partial munmap and re-mmap of a hole; single-page COW after fork (both directions); mremap by a non-16 KiB shift;
 * different private file sources + anonymous memory inside one group; brk growth in 4 KiB steps; downward stack growth; a light fork storm; vDSO clock reads;
 * --shared: MAP_SHARED write visibility between two mappings and a forked child. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <setjmp.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define PG 4096UL
#define GR (4 * PG)

static int failures;
static char why[256];
#define FAILF(...) do { snprintf(why, sizeof why, __VA_ARGS__); return -1; } while (0)

static sigjmp_buf jb;
static volatile int last_code, last_sig;
static void on_fault(int sig, siginfo_t *si, void *uc)
{
    (void)uc;
    last_sig = sig;
    last_code = si->si_code;
    siglongjmp(jb, 1);
}
static void install(void)
{
    struct sigaction sa;

    memset(&sa, 0, sizeof sa);
    sa.sa_sigaction = on_fault;
    sa.sa_flags = SA_SIGINFO | SA_NODEFER;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGSEGV, &sa, NULL);
    sigaction(SIGBUS, &sa, NULL);
}
/* returns 0 when the access completed, else the fault's si_code (SEGV_MAPERR 1, SEGV_ACCERR 2) | signal << 8 */
static int touch(volatile unsigned char *p, int write)
{
    last_sig = 0;
    if (sigsetjmp(jb, 1))
        return last_code | (last_sig << 8);
    if (write)
        *p = (unsigned char)(*p + 1), *p = (unsigned char)(*p - 1), *p = *p;      /* a real store (value preserved) */
    else
        (void)*p;
    return 0;
}
static int store(volatile unsigned char *p, unsigned char v)
{
    last_sig = 0;
    if (sigsetjmp(jb, 1))
        return last_code | (last_sig << 8);
    *p = v;
    return 0;
}

static unsigned char *granule(size_t granules)
{
    unsigned char *m = mmap(NULL, (granules + 1) * GR, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);

    if (m == MAP_FAILED)
        return NULL;
    return (unsigned char *)(((uintptr_t)m + GR - 1) & ~(GR - 1));
}
static void fill(unsigned char *p, size_t n, unsigned char seed)
{
    for (size_t i = 0; i < n; i++)
        p[i] = (unsigned char)(seed + i * 7 + (i >> 8));
}
static int check(const unsigned char *p, size_t n, unsigned char seed)
{
    for (size_t i = 0; i < n; i++)
        if (p[i] != (unsigned char)(seed + i * 7 + (i >> 8)))
            return (int)i + 1;
    return 0;
}

static int s_perms(void)
{
    unsigned char *g = granule(2);
    int r;

    if (!g)
        FAILF("mmap");
    for (int s = 0; s < 4; s++)
        fill(g + s * PG, PG, (unsigned char)(10 + s));
    if (mprotect(g + 1 * PG, PG, PROT_READ) || mprotect(g + 2 * PG, PG, PROT_NONE))
        FAILF("mprotect");
    if ((r = check(g, PG, 10)) || (r = check(g + 3 * PG, PG, 13)))
        FAILF("neighbour data changed at %d", r);
    if (store(g + 5, 0x42) || store(g + 3 * PG + 5, 0x43))
        FAILF("neighbour not writable");
    fill(g, PG, 10);
    fill(g + 3 * PG, PG, 13);
    r = store(g + 1 * PG, 9);
    if ((r & 0xff) != 2 || (r >> 8) != SIGSEGV)
        FAILF("write to the RO slot: code %x (want SEGV_ACCERR)", r);
    r = touch(g + 2 * PG, 0);
    if ((r & 0xff) != 2 || (r >> 8) != SIGSEGV)
        FAILF("read of the PROT_NONE slot: code %x (want SEGV_ACCERR)", r);
    if (check(g + PG, PG, 11))
        FAILF("RO slot data changed");
    if (mprotect(g + 1 * PG, PG, PROT_READ | PROT_WRITE) || mprotect(g + 2 * PG, PG, PROT_READ | PROT_WRITE))
        FAILF("mprotect back");
    if (check(g + 2 * PG, PG, 12))
        FAILF("slot 2 data lost across PROT_NONE");
    return 0;
}

static int s_partial_munmap(void)
{
    unsigned char *g = granule(2);
    int r;

    if (!g)
        FAILF("mmap");
    for (int s = 0; s < 8; s++)
        fill(g + s * PG, PG, (unsigned char)(40 + s));
    if (munmap(g + 1 * PG, PG))
        FAILF("munmap");
    r = touch(g + 1 * PG, 0);
    if ((r & 0xff) != 1 || (r >> 8) != SIGSEGV)
        FAILF("access to the hole: code %x (want SEGV_MAPERR)", r);
    for (int s = 0; s < 8; s++) {
        if (s == 1)
            continue;
        if (check(g + s * PG, PG, (unsigned char)(40 + s)))
            FAILF("slot %d data changed by the munmap of slot 1", s);
    }
    if (mmap(g + 1 * PG, PG, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0) == MAP_FAILED)
        FAILF("re-mmap of the hole");
    for (size_t i = 0; i < PG; i++)
        if (g[PG + i])
            FAILF("re-mapped hole not zero at %zu", i);
    fill(g + PG, PG, 41);
    for (int s = 0; s < 8; s++)
        if (check(g + s * PG, PG, (unsigned char)(40 + s)))
            FAILF("slot %d wrong after the hole was refilled", s);
    return 0;
}

static int s_cow(void)
{
    unsigned char *g = granule(2);
    int up[2], down[2], status;
    pid_t pid;
    char c;

    if (!g)
        FAILF("mmap");
    for (int s = 0; s < 8; s++)
        fill(g + s * PG, PG, (unsigned char)(70 + s));
    if (pipe(up) || pipe(down))
        FAILF("pipe");
    pid = fork();
    if (pid < 0)
        FAILF("fork");
    if (pid == 0) {
        for (size_t i = 0; i < PG; i += 64)
            g[2 * PG + i] ^= 0x5a;                         /* single-slot write in the child */
        for (int s = 0; s < 8; s++) {
            if (s == 2)
                continue;
            if (check(g + s * PG, PG, (unsigned char)(70 + s)))
                _exit(10 + s);
        }
        c = 1;
        write(up[1], &c, 1);
        read(down[0], &c, 1);                              /* the parent has written slot 0 meanwhile */
        for (int s = 1; s < 8; s++)
            if (s != 2 && check(g + s * PG, PG, (unsigned char)(70 + s)))
                _exit(30 + s);
        if (check(g, PG, 70))
            _exit(40);                                     /* the parent's write must not leak into the child */
        _exit(0);
    }
    read(up[0], &c, 1);
    for (size_t i = 0; i < PG; i += 64)
        g[0 * PG + i] ^= 0xa5;                             /* the parent writes slot 0 after the child's COW */
    for (int s = 1; s < 8; s++)
        if (check(g + s * PG, PG, (unsigned char)(70 + s)))
            FAILF("parent slot %d changed by the child's write", s);
    c = 2;
    write(down[1], &c, 1);
    if (waitpid(pid, &status, 0) != pid || !WIFEXITED(status) || WEXITSTATUS(status))
        FAILF("child status %x", status);
    return 0;
}

static int s_mremap_shift(void)
{
    unsigned char *g = granule(3), *n;

    if (!g)
        FAILF("mmap");
    fill(g + PG, PG, 91);
    fill(g + 2 * PG, PG, 92);
    /* move two pages by 8 KiB + 4 KiB (a non-16 KiB shift) to a fixed address inside the same region */
    n = mremap(g + PG, 2 * PG, 2 * PG, MREMAP_MAYMOVE | MREMAP_FIXED, g + 8 * PG + PG);
    if (n == MAP_FAILED)
        FAILF("mremap: %s", strerror(errno));
    if (check(n, PG, 91) || check(n + PG, PG, 92))
        FAILF("data wrong after the shifted mremap");
    if (store(n + 1, 1) || store(n + PG + 5, 2))
        FAILF("moved pages not writable");
    return 0;
}

static int s_file_sources(void)
{
    char a[] = "/tmp/qpA.XXXXXX", b[] = "/tmp/qpB.XXXXXX";
    int fa = mkstemp(a), fb = mkstemp(b);
    unsigned char buf[2 * PG], *g, back[PG];
    int r = 0;

    if (fa < 0 || fb < 0)
        FAILF("mkstemp");
    unlink(a);
    unlink(b);
    fill(buf, sizeof buf, 3);
    if (write(fa, buf, sizeof buf) != (ssize_t)sizeof buf)
        FAILF("write A");
    fill(buf, sizeof buf, 100);
    if (write(fb, buf, sizeof buf) != (ssize_t)sizeof buf)
        FAILF("write B");
    g = granule(1);
    if (!g)
        FAILF("mmap");
    /* one granule: file A page 0, file B page 1, anonymous page 2, file A page 1 (all private, fixed, adjacent) */
    if (mmap(g, PG, PROT_READ, MAP_PRIVATE | MAP_FIXED, fa, 0) == MAP_FAILED ||
        mmap(g + PG, PG, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_FIXED, fb, PG) == MAP_FAILED ||
        mmap(g + 2 * PG, PG, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0) == MAP_FAILED ||
        mmap(g + 3 * PG, PG, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_FIXED, fa, PG) == MAP_FAILED)
        FAILF("mmap fixed: %s", strerror(errno));
    fill(buf, sizeof buf, 3);
    if (memcmp(g, buf, PG) || memcmp(g + 3 * PG, buf + PG, PG))
        FAILF("file A contents wrong");
    fill(buf, sizeof buf, 100);
    if (memcmp(g + PG, buf + PG, PG))
        FAILF("file B contents wrong");
    for (size_t i = 0; i < PG; i++)
        if (g[2 * PG + i])
            FAILF("anonymous slot not zero");
    /* private writes: file B slot and file A slot 3 diverge from the files, neighbours stay */
    memset(g + PG, 0x77, 64);
    memset(g + 3 * PG, 0x66, 64);
    if (pread(fb, back, PG, PG) != (ssize_t)PG || memcmp(back, buf + PG, PG))
        FAILF("a private write reached file B");
    fill(buf, sizeof buf, 3);
    if (pread(fa, back, PG, PG) != (ssize_t)PG || memcmp(back, buf + PG, PG))
        FAILF("a private write reached file A");
    if (memcmp(g, buf, PG))
        FAILF("slot 0 (file A) changed by writes to its neighbours");
    if (g[PG] != 0x77 || g[PG + 63] != 0x77 || g[3 * PG] != 0x66)
        FAILF("private writes lost");
    (void)r;
    close(fa);
    close(fb);
    return 0;
}

static int s_brk(void)
{
    unsigned char *base = sbrk(0);
    unsigned char *p;

    for (int i = 0; i < 300; i++) {
        p = sbrk((intptr_t)PG);
        if (p == (void *)-1)
            FAILF("sbrk at step %d", i);
        memset(p, (unsigned char)i, PG);
    }
    for (int i = 0; i < 300; i++) {
        for (size_t o = 0; o < PG; o += 509)
            if (base[(size_t)i * PG + o] != (unsigned char)i)
                FAILF("brk page %d byte %zu", i, o);
    }
    return 0;
}

static __attribute__((noinline)) int deep(int n)
{
    volatile unsigned char buf[PG - 64];

    memset((void *)buf, n, sizeof buf);
    if (n)
        deep(n - 1);
    for (size_t i = 0; i < sizeof buf; i += 331)
        if (buf[i] != (unsigned char)n)
            return 1;
    return 0;
}
static int s_stack(void)
{
    if (deep(900))
        FAILF("stack data lost");
    return 0;
}

static int s_forks(void)
{
    unsigned char *g = granule(16);
    pid_t pids[24];

    if (!g)
        FAILF("mmap");
    for (int s = 0; s < 64; s++)
        fill(g + s * PG, PG, (unsigned char)s);
    for (int i = 0; i < 24; i++) {
        pids[i] = fork();
        if (pids[i] < 0)
            FAILF("fork %d", i);
        if (pids[i] == 0) {
            for (int s = 0; s < 64; s++)
                if (((s + i) % 5) == 0)
                    g[s * PG + 17] ^= 0xff;
            for (int s = 0; s < 64; s++) {
                unsigned char want = (unsigned char)(s + 17 * 7 + 0);
                unsigned char v = g[s * PG + 17];

                if (((s + i) % 5) == 0)
                    want ^= 0xff;
                if (v != want)
                    _exit(2);
            }
            _exit(0);
        }
    }
    for (int i = 0; i < 24; i++) {
        int st;

        if (waitpid(pids[i], &st, 0) != pids[i] || !WIFEXITED(st) || WEXITSTATUS(st))
            FAILF("child %d status %x", i, st);
    }
    for (int s = 0; s < 64; s++)
        if (check(g + s * PG, PG, (unsigned char)s))
            FAILF("parent slot %d changed by 24 children", s);
    return 0;
}

static int s_vdso(void)
{
    struct timespec a, b;

    clock_gettime(CLOCK_MONOTONIC, &a);
    for (int i = 0; i < 2000; i++)
        clock_gettime(CLOCK_MONOTONIC, &b);
    if (b.tv_sec < a.tv_sec || (b.tv_sec == a.tv_sec && b.tv_nsec < a.tv_nsec))
        FAILF("monotonic clock went backwards");
    return 0;
}

#define STEP(m) do { fprintf(stderr, "page_probe: shared step: %s\n", m); } while (0)

static int s_shared(void)
{
    char t[] = "/tmp/qpS.XXXXXX";
    int fd = mkstemp(t);
    unsigned char *a, *b;
    pid_t pid;
    int st;

    if (fd < 0)
        FAILF("mkstemp");
    unlink(t);
    STEP("mkstemp+unlink done");
    if (ftruncate(fd, 4 * GR))
        FAILF("ftruncate");
    STEP("ftruncate done");
    a = mmap(NULL, 4 * GR, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    b = mmap(NULL, 4 * GR, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (a == MAP_FAILED || b == MAP_FAILED)
        FAILF("shared mmap: %s", strerror(errno));
    STEP("two shared mmaps done");
    for (size_t i = 0; i < 4 * GR; i += 997)
        a[i] = (unsigned char)(i >> 3);
    STEP("writes through A done");
    for (size_t i = 0; i < 4 * GR; i += 997)
        if (b[i] != (unsigned char)(i >> 3))
            FAILF("write through mapping A not visible through B at %zu", i);
    STEP("reads through B done, forking");
    pid = fork();
    if (pid == 0) {
        STEP("child: writing");
        for (size_t i = 5; i < 4 * GR; i += 1013)
            a[i] = 0xee;
        STEP("child: done");
        _exit(0);
    }
    STEP("parent: waiting for child");
    if (waitpid(pid, &st, 0) != pid || !WIFEXITED(st) || WEXITSTATUS(st))
        FAILF("shared child status %x", st);
    STEP("parent: child reaped, verifying");
    for (size_t i = 5; i < 4 * GR; i += 1013)
        if (b[i] != 0xee)
            FAILF("child write not visible at %zu", i);
    return 0;
}

/* MAP_SHARED regular-file pages that did not come from one aligned cache owner: a 1-byte file (page 0 present, page 1 beyond EOF must SIGBUS), and a file written one
 * page at a time then mapped shared and written through the mapping.  usage: page_probe --file-shared DIR */
static int s_file_shared(const char *dir)
{
    char a[200], b[200];
    unsigned char page[PG], *m;
    int fa, fb, r;

    snprintf(a, sizeof a, "%s/qpFA.XXXXXX", dir);
    snprintf(b, sizeof b, "%s/qpFB.XXXXXX", dir);
    fa = mkstemp(a);
    fb = mkstemp(b);
    if (fa < 0 || fb < 0)
        FAILF("mkstemp in %s: %s", dir, strerror(errno));
    unlink(a);
    unlink(b);
    if (write(fa, "x", 1) != 1)
        FAILF("write 1 byte");
    m = mmap(NULL, 2 * PG, PROT_READ, MAP_SHARED, fa, 0);
    if (m == MAP_FAILED)
        FAILF("mmap 1-byte file: %s", strerror(errno));
    if (touch(m, 0))
        FAILF("read of page 0 of a 1-byte file failed (fault %x)", last_sig << 8 | last_code);
    if (m[0] != 'x')
        FAILF("page 0 content %d", m[0]);
    r = touch(m + PG, 0);
    if (r != (2 | (SIGBUS << 8)))
        FAILF("page 1 beyond EOF gave %x, wanted SIGBUS/BUS_ADRERR", r);
    munmap(m, 2 * PG);

    /* a MAP_SHARED file page and an ANONYMOUS page in ONE granule (P3-9: the 2-page file mapping ends inside a granule whose slot 2 belongs to an anonymous neighbour) */
    {
        unsigned char *g = granule(1);

        if (!g)
            FAILF("granule");
        if (store(g + 2 * PG + 5, 0x5a))
            FAILF("anonymous slot 2 not writable");
        munmap(g, 2 * PG);
        m = mmap(g, 2 * PG, PROT_READ, MAP_SHARED | MAP_FIXED, fa, 0);
        if (m == MAP_FAILED)
            FAILF("mmap shared over slots 0-1: %s", strerror(errno));
        if (touch(m, 0) || m[0] != 'x')
            FAILF("mixed granule: shared file page 0 unreadable (fault %x)", last_sig << 8 | last_code);
        if (touch(g + 2 * PG + 5, 0) || g[2 * PG + 5] != 0x5a)
            FAILF("mixed granule: anonymous page lost or unreadable");
        if (store(g + 2 * PG + 6, 0x6b) || g[2 * PG + 6] != 0x6b)
            FAILF("mixed granule: anonymous slot not writable afterwards");
        munmap(g, 4 * PG);
    }

    for (size_t i = 0; i < 6; i++) {                /* written one page at a time */
        memset(page, (int)(0x30 + i), sizeof page);
        if (write(fb, page, sizeof page) != (ssize_t)sizeof page)
            FAILF("write page %zu", i);
    }
    m = mmap(NULL, 6 * PG, PROT_READ | PROT_WRITE, MAP_SHARED, fb, 0);
    if (m == MAP_FAILED)
        FAILF("mmap 6-page file: %s", strerror(errno));
    for (size_t i = 0; i < 6; i++) {
        if (touch(m + i * PG, 0))
            FAILF("read fault of file page %zu (%x)", i, last_sig << 8 | last_code);
        if (m[i * PG] != 0x30 + i || m[i * PG + PG - 1] != 0x30 + i)
            FAILF("page %zu content wrong (%02x)", i, m[i * PG]);
    }
    for (size_t i = 0; i < 6; i++)
        if (store(m + i * PG + 7, (unsigned char)(0x60 + i)))
            FAILF("write fault of file page %zu (%x)", i, last_sig << 8 | last_code);
    if (msync(m, 6 * PG, MS_SYNC))
        FAILF("msync");
    for (size_t i = 0; i < 6; i++) {
        unsigned char c;

        if (pread(fb, &c, 1, (off_t)(i * PG + 7)) != 1 || c != 0x60 + i)
            FAILF("page %zu store not visible through the file (%02x)", i, c);
    }
    munmap(m, 6 * PG);
    return 0;
}

int main(int argc, char **argv)
{
    int shared = argc > 1 && !strcmp(argv[1], "--shared");
    struct { const char *name; int (*fn)(void); } tests[] = {
        { "per-slot permissions inside a granule", s_perms }, { "partial munmap and re-mmap of a hole", s_partial_munmap },
        { "single-slot COW after fork (both directions)", s_cow }, { "mremap by a non-16 KiB shift", s_mremap_shift },
        { "private file sources + anonymous inside one granule", s_file_sources }, { "brk growth in 4 KiB steps", s_brk },
        { "downward stack growth", s_stack }, { "fork storm", s_forks }, { "vDSO clock reads", s_vdso },
    };

    install();
    setvbuf(stdout, NULL, _IOLBF, 0);
    for (size_t i = 0; i < sizeof tests / sizeof tests[0]; i++) {
        why[0] = 0;
        if (tests[i].fn()) {
            printf("FAIL %s: %s\n", tests[i].name, why);
            failures++;
        } else {
            printf("ok %s\n", tests[i].name);
        }
    }
    if (shared) {
        why[0] = 0;
        if (s_shared()) {
            printf("FAIL MAP_SHARED write visibility: %s\n", why);
            failures++;
        } else {
            printf("ok MAP_SHARED write visibility\n");
        }
    }
    if (argc > 2 && !strcmp(argv[1], "--file-shared")) {
        why[0] = 0;
        if (s_file_shared(argv[2])) {
            printf("FAIL MAP_SHARED regular-file pages: %s\n", why);
            failures++;
        } else {
            printf("ok MAP_SHARED regular-file pages\n");
        }
    }
    printf("page_probe: %s (%d failures)\n", failures ? "FAILED" : "PASSED", failures);
    return failures ? 1 : 0;
}
