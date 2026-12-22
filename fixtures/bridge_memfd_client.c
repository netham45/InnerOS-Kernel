/*
 * bridge_memfd_client.c - guest side of the memfd-over-FreeBSD-shared-memory checks (docs/PS5_WAYLAND_VENUS_PULSE_PLAN.md 3.7).  Portable Linux code
 * (a static binary in the guest; it also runs natively on a stock Linux as the control: the same checks over an ordinary shmem memfd).
 *
 *   bridge_memfd_client local                 memfd semantics without any server: create/truncate/map/rw/pread/reopen/fork/seals/shrink/fallocate/many
 *   bridge_memfd_client PATH fill|sparse|grow|exec|survive [--size N]
 *                                             send a memfd to bridge_memfd_peer over the bridge socket PATH and prove the sharing
 *   bridge_memfd_client PATH cross            a memfd in use (mappings, racing stores and writes, seals, a futex waiter) is sent: it moves to a host object under its users
 *   bridge_memfd_client PATH short            faults and writes into a crossed memfd while the host has no page (test blob knobs): the CPU stays free
 *   bridge_memfd_client heavy N               N populated 1 MiB memfds held open: the host's wired pages must not grow
 *
 * Every check is a JSON field; "ok" is the conjunction of the checks that must hold on EVERY Linux.  Fields that legitimately differ between a stock memfd
 * and a FreeBSD-backed one (PROT_EXEC refused, MAP_PRIVATE|PROT_WRITE refused, hole punching) are reported as "diff_*" and asserted by the driver only
 * in LKL mode.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <setjmp.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include <linux/falloc.h>
#include <linux/futex.h>

#ifndef MFD_CLOEXEC
#define MFD_CLOEXEC 1u
#define MFD_ALLOW_SEALING 2u
#endif
#ifndef MFD_EXEC
#define MFD_EXEC 0x10u
#endif
#ifndef F_ADD_SEALS
#define F_ADD_SEALS 1033
#define F_GET_SEALS 1034
#define F_SEAL_SEAL 1
#define F_SEAL_SHRINK 2
#define F_SEAL_GROW 4
#define F_SEAL_WRITE 8
#endif
#ifndef F_SEAL_FUTURE_WRITE
#define F_SEAL_FUTURE_WRITE 0x10
#endif

static sigjmp_buf jb;
static volatile sig_atomic_t in_probe;
static const char *where = "start";
static long dbg_trunc = -2, dbg_trunc_errno, dbg_size = -2, dbg_fd = -2;
static void on_bus(int s)
{
    char b[160];
    int n;

    (void)s;
    if (in_probe)
        siglongjmp(jb, 1);
    n = snprintf(b, sizeof(b), "{\"fixture\":\"bridge_memfd_client\",\"sigbus_at\":\"%s\",\"trunc\":%ld,\"trunc_errno\":%ld,\"size\":%ld,\"fd\":%ld}\n", where, dbg_trunc, dbg_trunc_errno, dbg_size, dbg_fd);
    (void)!write(1, b, n);
    _exit(99);
}
#define STAGE(x) (where = (x))

static int memfd(const char *name, unsigned flags) { return (int)syscall(__NR_memfd_create, name, flags); }
static unsigned char pat(uint32_t seed, uint64_t i) { return (unsigned char)(((i + seed) * 0x9e3779b97f4a7c15ull) >> 53); }

static int check_fill(const unsigned char *m, size_t size, uint32_t seed)
{
    size_t i;

    for (i = 0; i < size; i++)
        if (m[i] != pat(seed, i))
            return 0;
    return 1;
}

static int probe_read(volatile unsigned char *p)
{
    int bus = 0;

    in_probe = 1;
    if (sigsetjmp(jb, 1) == 0) {
        volatile unsigned char x = *p;

        (void)x;
    } else {
        bus = 1;
    }
    in_probe = 0;
    return bus;
}

static int probe_zero(const unsigned char *p, size_t n)
{
    size_t i;

    for (i = 0; i < n; i++)
        if (p[i] != 0)
            return 0;
    return 1;
}

/* ---- local semantics ---- */

static int run_local(void)
{
    int ok_create = 0, ok_size0 = 0, ok_trunc = 0, ok_map = 0, ok_rw = 0, ok_reopen = 0, ok_fork = 0, ok_private_ro = 0, ok_seals = 0, ok_shrink = 0, ok_regrow = 0;
    int ok_fallocate = 0, ok_many = 0, ok_append_ext = 0, ok_sealseal = 0, ok_noseal = 0, ok_write_seal = 0, ok_future = 0;
    int ok_mremap = 0, ok_mremap_edges = 0, diff_dontunmap = -1, ok_private_fresh = 0, diff_private_exec = -1;
    unsigned pf_bits = 0;
    int diff_exec_refused = -1, diff_mprotect_x = -1, diff_private_rw = -1, diff_punch = -1;
    size_t sz = 1 << 20;
    unsigned char *m = MAP_FAILED, *p2;
    int fd, fd2, i;
    struct stat st;

    STAGE("create");
    fd = memfd("lkl-test", MFD_CLOEXEC | MFD_ALLOW_SEALING);
    ok_create = fd >= 0;
    if (!ok_create)
        goto report;
    ok_size0 = fstat(fd, &st) == 0 && st.st_size == 0;
    dbg_fd = fd;
    dbg_trunc = ftruncate(fd, sz);
    dbg_trunc_errno = errno;
    ok_trunc = dbg_trunc == 0 && fstat(fd, &st) == 0 && (size_t)st.st_size == sz;
    dbg_size = st.st_size;
    STAGE("map");
    m = mmap(NULL, sz, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    ok_map = m != MAP_FAILED && probe_zero(m, sz);
    if (m == MAP_FAILED)
        goto report;
    STAGE("fill");
    for (i = 0; i < (int)sz; i++)
        m[i] = pat(7, i);
    ok_map = ok_map && check_fill(m, sz, 7);

    STAGE("rw");
    {   /* pread/pwrite/lseek/read/write across the 64 KiB chunk boundary and the end of file */
        unsigned char b[40], c[40];
        off_t off = 65536 - 17;
        int good = 1;

        for (i = 0; i < 40; i++)
            b[i] = (unsigned char)(0xa0 + i);
        good &= pwrite(fd, b, 40, off) == 40;
        good &= pread(fd, c, 40, off) == 40 && !memcmp(b, c, 40);
        good &= !memcmp(m + off, b, 40);                              /* the mapping sees the pwrite */
        good &= lseek(fd, off, SEEK_SET) == off && read(fd, c, 40) == 40 && !memcmp(b, c, 40);
        good &= lseek(fd, 0, SEEK_CUR) == off + 40;
        good &= lseek(fd, 0, SEEK_END) == (off_t)sz;
        good &= write(fd, "TAILDATA", 8) == 8 && fstat(fd, &st) == 0 && (size_t)st.st_size == sz + 8;   /* write at EOF extends the file */
        ok_append_ext = good;
        {
            char t[8];

            good &= pread(fd, t, 8, sz) == 8 && !memcmp(t, "TAILDATA", 8);
            good &= pread(fd, t, 8, sz + 8) == 0;                     /* EOF */
        }
        ok_rw = good;
        good = ftruncate(fd, sz) == 0 && fstat(fd, &st) == 0 && (size_t)st.st_size == sz;
        ok_rw = ok_rw && good;
    }
    STAGE("reopen");
    {   /* a /proc/self/fd reopen is the same object */
        char path[64];

        snprintf(path, sizeof(path), "/proc/self/fd/%d", fd);
        fd2 = open(path, O_RDWR);
        if (fd2 >= 0) {
            p2 = mmap(NULL, sz, PROT_READ | PROT_WRITE, MAP_SHARED, fd2, 0);
            if (p2 != MAP_FAILED) {
                m[5] = 0x5a;
                ok_reopen = p2[5] == 0x5a;
                p2[6] = 0x6b;
                ok_reopen = ok_reopen && m[6] == 0x6b;
                munmap(p2, sz);
            }
            close(fd2);
        }
        m[5] = pat(7, 5);
        m[6] = pat(7, 6);
    }
    STAGE("fork");
    {   /* fork: the child's stores in the shared mapping reach the parent */
        pid_t c = fork();

        if (c == 0) {
            m[100] = 0x11;
            m[sz - 1] = 0x22;
            _exit(0);
        }
        if (c > 0) {
            int w = 0;

            waitpid(c, &w, 0);
            ok_fork = WIFEXITED(w) && WEXITSTATUS(w) == 0 && m[100] == 0x11 && m[sz - 1] == 0x22;
            m[100] = pat(7, 100);
            m[sz - 1] = pat(7, sz - 1);
        }
    }
    STAGE("private");
    {   /* private read-only maps see the data; PROT_EXEC and private-writable are where a FreeBSD-backed memfd differs */
        unsigned char *pm = mmap(NULL, sz, PROT_READ, MAP_PRIVATE, fd, 0);

        ok_private_ro = pm != MAP_FAILED && check_fill(pm, 60000, 7);
        if (pm != MAP_FAILED)
            munmap(pm, sz);
        {
            void *x = mmap(NULL, 65536, PROT_READ | PROT_EXEC, MAP_SHARED, fd, 0);

            diff_exec_refused = x == MAP_FAILED;
            if (x != MAP_FAILED)
                munmap(x, 65536);
        }
        diff_mprotect_x = mprotect(m, 65536, PROT_READ | PROT_EXEC) != 0;
        if (!diff_mprotect_x)
            mprotect(m, 65536, PROT_READ | PROT_WRITE);
        {
            void *w = mmap(NULL, 65536, PROT_READ | PROT_WRITE, MAP_PRIVATE, fd, 0);

            diff_private_rw = w == MAP_FAILED;
            if (w != MAP_FAILED)
                munmap(w, 65536);
        }
    }
    STAGE("seals");
    {   /* seals */
        int s, g = 1;

        s = fcntl(fd, F_GET_SEALS);
        g &= s == 0;
        g &= fcntl(fd, F_ADD_SEALS, F_SEAL_SHRINK) == 0;
        g &= fcntl(fd, F_GET_SEALS) == F_SEAL_SHRINK;
        g &= ftruncate(fd, sz / 2) != 0 && errno == EPERM;
        g &= ftruncate(fd, sz * 2) == 0;                              /* grow still allowed */
        g &= ftruncate(fd, sz) != 0 && errno == EPERM;                /* ... but never back */
        ok_shrink = g;
        g = fcntl(fd, F_ADD_SEALS, F_SEAL_GROW) == 0 && ftruncate(fd, sz * 4) != 0 && errno == EPERM;
        g = g && write(fd, "x", 1) == 1;                              /* in range: allowed */
        ok_seals = g && (fcntl(fd, F_GET_SEALS) == (F_SEAL_SHRINK | F_SEAL_GROW));
        /* F_SEAL_WRITE with a live writable mapping: EBUSY; after unmapping: ok; then writes and writable maps are refused */
        g = fcntl(fd, F_ADD_SEALS, F_SEAL_WRITE) != 0 && errno == EBUSY;
        munmap(m, sz);
        m = MAP_FAILED;
        g = g && fcntl(fd, F_ADD_SEALS, F_SEAL_WRITE) == 0;
        g = g && write(fd, "x", 1) < 0 && errno == EPERM;
        {
            void *w = mmap(NULL, 65536, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
            void *r = mmap(NULL, 65536, PROT_READ, MAP_SHARED, fd, 0);

            g = g && w == MAP_FAILED && errno == EPERM && r != MAP_FAILED;
            if (r != MAP_FAILED)
                munmap(r, 65536);
        }
        ok_write_seal = g;
        g = fcntl(fd, F_ADD_SEALS, F_SEAL_SEAL) == 0 && fcntl(fd, F_ADD_SEALS, F_SEAL_FUTURE_WRITE) != 0 && errno == EPERM;
        ok_sealseal = g;
    }
    close(fd);
    STAGE("noseal");
    {   /* MFD_ALLOW_SEALING absent: sealed against sealing from the start */
        int f = memfd("noseal", MFD_CLOEXEC);

        ok_noseal = f >= 0 && fcntl(f, F_GET_SEALS) == F_SEAL_SEAL && fcntl(f, F_ADD_SEALS, F_SEAL_WRITE) != 0 && errno == EPERM;
        if (f >= 0)
            close(f);
    }
    STAGE("future");
    {   /* future-write: existing writable mappings stay writable, new ones cannot be */
        int f = memfd("future", MFD_CLOEXEC | MFD_ALLOW_SEALING);
        unsigned char *a;

        if (f >= 0 && ftruncate(f, 65536) == 0) {
            a = mmap(NULL, 65536, PROT_READ | PROT_WRITE, MAP_SHARED, f, 0);
            if (a != MAP_FAILED) {
                int g = fcntl(f, F_ADD_SEALS, F_SEAL_FUTURE_WRITE) == 0;
                void *w = mmap(NULL, 65536, PROT_READ | PROT_WRITE, MAP_SHARED, f, 0);

                a[1] = 9;
                g = g && a[1] == 9 && w == MAP_FAILED && write(f, "x", 1) < 0;
                ok_future = g;
                munmap(a, 65536);
            }
        }
        if (f >= 0)
            close(f);
    }
    STAGE("shrink");
    {   /* shrink then touch: SIGBUS; regrow: the hidden data is gone (zeros) */
        int f = memfd("shrink", MFD_CLOEXEC);
        unsigned char *a;

        if (f >= 0 && ftruncate(f, 262144) == 0) {
            a = mmap(NULL, 262144, PROT_READ | PROT_WRITE, MAP_SHARED, f, 0);
            if (a != MAP_FAILED) {
                memset(a, 0xcc, 262144);
                if (ftruncate(f, 4096) == 0) {
                    int bus1 = probe_read(a + 8192), bus2 = probe_read(a + 200000), alive = !probe_read(a + 100);

                    if (ftruncate(f, 262144) == 0)
                        ok_regrow = probe_zero(a + 4096, 262144 - 4096) && a[100] == 0xcc;
                    ok_shrink = ok_shrink && bus1 && bus2 && alive;
                }
                munmap(a, 262144);
            }
        }
        if (f >= 0)
            close(f);
    }
    STAGE("fallocate");
    {   /* fallocate: extends like ftruncate; hole punching is where the FreeBSD-backed one differs */
        int f = memfd("falloc", MFD_CLOEXEC);

        if (f >= 0) {
            int g = fallocate(f, 0, 0, 2 << 20) == 0 && fstat(f, &st) == 0 && st.st_size == (2 << 20);
            g = g && fallocate(f, FALLOC_FL_KEEP_SIZE, 0, 4 << 20) == 0 && fstat(f, &st) == 0 && st.st_size == (2 << 20);
            g = g && posix_fallocate(f, 0, 3 << 20) == 0 && fstat(f, &st) == 0 && st.st_size == (3 << 20);
            ok_fallocate = g;
            diff_punch = fallocate(f, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE, 0, 65536) != 0;
            close(f);
        }
    }
    STAGE("many");
    {   /* many memfds, each touched, all closed: nothing is left (the driver checks the counters) */
        int fds[300], n = 0, good = 1;

        for (n = 0; n < 300; n++) {
            unsigned char *a;

            fds[n] = memfd("many", MFD_CLOEXEC);
            if (fds[n] < 0 || ftruncate(fds[n], 100000) != 0) {
                good = 0;
                break;
            }
            a = mmap(NULL, 100000, PROT_READ | PROT_WRITE, MAP_SHARED, fds[n], 0);
            if (a == MAP_FAILED) {
                good = 0;
                break;
            }
            a[0] = (unsigned char)n;
            a[99999] = (unsigned char)(n + 1);
            good &= a[0] == (unsigned char)n && a[99999] == (unsigned char)(n + 1);
            munmap(a, 100000);
        }
        for (i = 0; i < n; i++)
            close(fds[i]);
        ok_many = good && n == 300;
    }
    STAGE("mremap");
    {   /* a compositor grows a wl_shm pool this way: the client ftruncates the file larger, the server mremaps its mapping of it (MAYMOVE); then shrink and a fixed move */
        int f = memfd("mremap", MFD_CLOEXEC);
        size_t small = 65536, big = 262144, k;
        unsigned char *a, *b2, *c;
        int g = 0;

        if (f >= 0 && ftruncate(f, small) == 0) {
            a = mmap(NULL, small, PROT_READ | PROT_WRITE, MAP_SHARED, f, 0);
            if (a != MAP_FAILED) {
                for (k = 0; k < small; k++)
                    a[k] = pat(21, k);
                if (ftruncate(f, big) == 0) {
                    b2 = mremap(a, small, big, MREMAP_MAYMOVE);
                    if (b2 != MAP_FAILED) {
                        g = check_fill(b2, small, 21);                  /* the old data survived the (possibly moving) grow */
                        for (k = small; k < big; k++)
                            b2[k] = pat(22, k);
                        c = mmap(NULL, big, PROT_READ | PROT_WRITE, MAP_SHARED, f, 0);
                        if (c != MAP_FAILED) {
                            g = g && !memcmp(c, b2, big - 0) && c[big - 1] == pat(22, big - 1);   /* a second mapping of the file sees the same bytes */
                            munmap(c, big);
                        } else {
                            g = 0;
                        }
                        b2 = mremap(b2, big, small, 0);              /* shrink in place */
                        g = g && b2 != MAP_FAILED && check_fill(b2, small, 21);
                        if (b2 != MAP_FAILED) {
                            void *dest = mmap(NULL, small, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);

                            if (dest != MAP_FAILED) {
                                void *moved = mremap(b2, small, small, MREMAP_MAYMOVE | MREMAP_FIXED, dest);

                                g = g && moved == dest && check_fill(moved, small, 21);
                                munmap(moved == MAP_FAILED ? b2 : moved, small);
                            } else {
                                g = 0;
                                munmap(b2, small);
                            }
                        }
                    } else {
                        munmap(a, small);
                    }
                } else {
                    munmap(a, small);
                }
            }
        }
        if (f >= 0)
            close(f);
        ok_mremap = g;
    }
    STAGE("mremap-edges");
    {   /* grow the mapping BEFORE the file: beyond i_size SIGBUS, after the ftruncate it works; fork after the grow; DONTUNMAP is refused; shrink the file and regrow: fresh zeros */
        int f = memfd("mremap2", MFD_CLOEXEC);
        size_t small = 65536, big = 262144, k;
        unsigned char *a, *b2 = MAP_FAILED;
        int g = 0, bus_beyond = 0, ok_after = 0, ok_fork2 = 0, dontunmap_refused = 0, fresh_zero = 0, keeps = 0;

        if (f >= 0 && ftruncate(f, small) == 0 && (a = mmap(NULL, small, PROT_READ | PROT_WRITE, MAP_SHARED, f, 0)) != MAP_FAILED) {
            for (k = 0; k < small; k++)
                a[k] = pat(31, k);
            b2 = mremap(a, small, big, MREMAP_MAYMOVE);                      /* the file is still small */
            if (b2 != MAP_FAILED) {
                keeps = check_fill(b2, small, 31);
                bus_beyond = probe_read(b2 + small + 4096) && probe_read(b2 + big - 1) && !probe_read(b2 + 100);
                if (ftruncate(f, big) == 0) {
                    b2[small + 4096] = 0x77;
                    b2[big - 1] = 0x78;
                    ok_after = !probe_read(b2 + small + 4096) && b2[small + 4096] == 0x77 && b2[big - 1] == 0x78 && check_fill(b2, small, 31);
                }
                {
                    pid_t c = fork();

                    if (c == 0) {
                        b2[small + 8192] = 0x5c;
                        b2[7] = 0x5d;
                        _exit(0);
                    }
                    if (c > 0) {
                        int w = 0;

                        waitpid(c, &w, 0);
                        ok_fork2 = WIFEXITED(w) && WEXITSTATUS(w) == 0 && b2[small + 8192] == 0x5c && b2[7] == 0x5d;
                    }
                }
                errno = 0;
                dontunmap_refused = mremap(b2, big, big, MREMAP_MAYMOVE | MREMAP_DONTUNMAP) == MAP_FAILED && errno == EINVAL;
                if (ftruncate(f, small) == 0 && ftruncate(f, big) == 0)
                    fresh_zero = probe_zero(b2 + small, big - small) && !probe_read(b2 + 100);
                g = keeps && bus_beyond && ok_after && ok_fork2 && fresh_zero;
                diff_dontunmap = dontunmap_refused;
                munmap(b2, big);
            } else {
                munmap(a, small);
            }
        }
        if (f >= 0)
            close(f);
        ok_mremap_edges = g;
    }
    STAGE("private-fresh");
    {   /* Qt 5's QML engine: memfd_create + ftruncate + mmap(MAP_PRIVATE, PROT_READ|PROT_WRITE) of a never-touched memfd must work; the writes stay private (the file and a shared mapping still read zeros).
         * private_fresh_bits: one bit per failed check (0 = all passed) */
        int f = memfd("jsvmstack", MFD_CLOEXEC);
        size_t len = 4464640, k;
        unsigned char *pm, *sm, *pm2, *gr, probe[8];
        int g = 1;

#define PF(bit, cond) do { if (!(cond)) { g = 0; pf_bits |= 1u << (bit); } } while (0)
        pf_bits = 0;
        PF(0, f >= 0 && ftruncate(f, len) == 0);
        if (g) {
            pm = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_PRIVATE, f, 0);
            PF(1, pm != MAP_FAILED);
            if (pm != MAP_FAILED) {
                PF(2, probe_zero(pm, len));
                pm2 = mmap(NULL, 65536, PROT_READ | PROT_WRITE, MAP_PRIVATE, f, 0);      /* a second private mapping of the same (still untouched) fd is independent */
                PF(8, pm2 != MAP_FAILED && probe_zero(pm2, 4096));
                if (pm2 != MAP_FAILED)
                    munmap(pm2, 65536);
                for (k = 0; k < len; k += 4096)
                    pm[k] = pat(41, k);
                for (k = 0; k < len; k += 4096)
                    if (pm[k] != pat(41, k)) {
                        PF(3, 0);
                        break;
                    }
                sm = mmap(NULL, len, PROT_READ, MAP_SHARED, f, 0);
                PF(4, sm != MAP_FAILED);
                PF(5, sm != MAP_FAILED && probe_zero(sm, len));
                PF(6, pread(f, probe, 8, 0) == 8 && !memcmp(probe, "\0\0\0\0\0\0\0\0", 8));
                if (sm != MAP_FAILED)
                    munmap(sm, len);
                {   /* a child's private copy stays the child's */
                    pid_t c = fork();

                    if (c == 0) {
                        pm[0] = 0x66;
                        _exit(0);
                    }
                    if (c > 0) {
                        int w = 0;

                        waitpid(c, &w, 0);
                        PF(7, WIFEXITED(w) && pm[0] == pat(41, 0));
                    }
                }
                PF(9, ftruncate(f, len + 65536) == 0);                /* the file grows first: beyond i_size a native private shmem mapping SIGBUSes, ours (anonymous) would not */
                gr = mremap(pm, len, len + 65536, MREMAP_MAYMOVE);
                PF(10, gr != MAP_FAILED);
                if (gr != MAP_FAILED) {
                    pm = gr;
                    len += 65536;
                    PF(11, pm[0] == pat(41, 0) && pm[4096 * 7] == pat(41, 4096 * 7) && pm[len - 1] == 0);
                }
                close(f);
                f = -1;
                PF(12, madvise(pm, 8192, MADV_DONTNEED) == 0 && pm[0] == 0 && pm[4096] == 0 && pm[8192] == pat(41, 8192));
                PF(13, munmap(pm + 4096 * 4, 4096) == 0 && pm[4096 * 3] == pat(41, 4096 * 3) && pm[4096 * 5] == pat(41, 4096 * 5));
                {   /* the QML GC heap: PROT_NONE + MAP_NORESERVE reservation, madvise(DONTNEED), later mprotect(RW) and use; mprotect(+X) works (a JIT's code pages: the private pages are anonymous) */
                    int f2 = memfd("jsgcheap", MFD_CLOEXEC);
                    unsigned char *hp = MAP_FAILED;

                    PF(14, f2 >= 0 && ftruncate(f2, 4194304) == 0);
                    if (f2 >= 0) {
                        hp = mmap(NULL, 4194304, PROT_NONE, MAP_PRIVATE | MAP_NORESERVE, f2, 0);
                        PF(15, hp != MAP_FAILED && madvise(hp, 4194304, MADV_DONTNEED) == 0 && mprotect(hp, 65536, PROT_READ | PROT_WRITE) == 0);
                        if (hp != MAP_FAILED) {
                            hp[100] = 0x5a;
                            PF(16, hp[100] == 0x5a);
#if defined(__x86_64__) || defined(__i386__)
                            hp[200] = 0xc3;                                                                  /* `ret`: a JIT's code page */
#endif
                            diff_private_exec = mprotect(hp, 65536, PROT_READ | PROT_EXEC) != 0;     /* native Linux: allowed, and so here (an anonymous private mapping is not the FreeBSD object; hostshm_policy.h): 0 */
                            if (!diff_private_exec) {
#if defined(__x86_64__) || defined(__i386__)
                                ((void (*)(void))(hp + 200))();                                              /* executes (a refused execute would fault: the run ends) */
#endif
                                mprotect(hp, 65536, PROT_READ | PROT_WRITE);
                            }
                            PF(17, mprotect(hp + 2097152, 4096, PROT_READ | PROT_WRITE) == 0);              /* a middle page of the PROT_NONE reservation: the VMA splits both ways */
                            hp[2097152] = 0x77;
                            PF(18, hp[2097152] == 0x77 && hp[100] == 0x5a);
                            {
                                pid_t c2 = fork();

                                if (c2 == 0) {
                                    hp[100] = 0x11;
                                    hp[2097152] = 0x22;
                                    _exit(0);
                                }
                                if (c2 > 0) {
                                    int w2 = 0;

                                    waitpid(c2, &w2, 0);
                                    PF(19, WIFEXITED(w2) && hp[100] == 0x5a && hp[2097152] == 0x77);
                                }
                            }
                            PF(20, madvise(hp, 4194304, MADV_DONTNEED) == 0 && hp[100] == 0 && hp[2097152] == 0);
                            munmap(hp, 4194304);
                        }
                        close(f2);
                    }
                }
                munmap(pm, len);
            }
        }
#undef PF
        if (f >= 0)
            close(f);
        ok_private_fresh = g;
    }
report:
    if (m != MAP_FAILED)
        munmap(m, sz);
    printf("{\"fixture\":\"bridge_memfd_client\",\"mode\":\"local\",\"ok\":%s,\"create\":%d,\"size0\":%d,\"trunc\":%d,\"map\":%d,\"rw\":%d,\"append_ext\":%d,\"reopen\":%d,"
           "\"fork\":%d,\"private_ro\":%d,\"seals\":%d,\"shrink\":%d,\"regrow\":%d,\"fallocate\":%d,\"many\":%d,\"write_seal\":%d,\"sealseal\":%d,\"noseal\":%d,\"future\":%d,"
           "\"mremap\":%d,\"mremap_edges\":%d,\"private_fresh\":%d,\"private_fresh_bits\":%u,\"diff_dontunmap\":%d,\"diff_private_exec\":%d,\"diff_exec_refused\":%d,\"diff_mprotect_x\":%d,\"diff_private_rw\":%d,\"diff_punch\":%d}\n",
           ok_create && ok_size0 && ok_trunc && ok_map && ok_rw && ok_append_ext && ok_reopen && ok_fork && ok_private_ro && ok_seals && ok_shrink && ok_regrow &&
           ok_fallocate && ok_many && ok_write_seal && ok_sealseal && ok_noseal && ok_future && ok_mremap && ok_mremap_edges && ok_private_fresh ? "true" : "false",
           ok_create, ok_size0, ok_trunc, ok_map, ok_rw, ok_append_ext, ok_reopen, ok_fork, ok_private_ro, ok_seals, ok_shrink, ok_regrow, ok_fallocate, ok_many,
           ok_write_seal, ok_sealseal, ok_noseal, ok_future, ok_mremap, ok_mremap_edges, ok_private_fresh, pf_bits, diff_dontunmap, diff_private_exec, diff_exec_refused, diff_mprotect_x, diff_private_rw, diff_punch);
    return 0;
}

/* ---- over the bridge ---- */

static int send_fd(int s, const void *data, size_t n, int fd)
{
    struct iovec v = { (void *)data, n };
    char cb[CMSG_SPACE(sizeof(int))];
    struct msghdr mh;
    struct cmsghdr *cm;

    memset(&mh, 0, sizeof(mh));
    memset(cb, 0, sizeof(cb));
    mh.msg_iov = &v;
    mh.msg_iovlen = 1;
    mh.msg_control = cb;
    mh.msg_controllen = sizeof(cb);
    cm = CMSG_FIRSTHDR(&mh);
    cm->cmsg_level = SOL_SOCKET;
    cm->cmsg_type = SCM_RIGHTS;
    cm->cmsg_len = CMSG_LEN(sizeof(int));
    memcpy(CMSG_DATA(cm), &fd, sizeof(int));
    return sendmsg(s, &mh, MSG_NOSIGNAL) == (ssize_t)n ? 0 : -1;
}

static int read_line(int s, char *b, size_t cap)
{
    size_t n = 0;

    while (n + 1 < cap) {
        struct pollfd p = { s, POLLIN, 0 };
        char c;
        ssize_t r;

        if (poll(&p, 1, 15000) <= 0)
            return -1;
        r = read(s, &c, 1);
        if (r <= 0)
            return r == 0 ? -2 : -3;
        if (c == '\n')
            break;
        b[n++] = c;
    }
    b[n] = 0;
    return (int)n;
}

static int run_peer(const char *path, const char *scenario, size_t size)
{
    struct sockaddr_un un;
    int s = socket(AF_UNIX, SOCK_STREAM, 0), fd = -1, ok = 0, sent = 0, reply_ok = 0, c2s = 0, s2c = 0, reset = 0, sigbus = -1, touched = 0;
    unsigned char *m = MAP_FAILED;
    char l[160], hdr[96];
    unsigned seed = 11;
    int is_exec = !strcmp(scenario, "exec");
    int reply_errno = 0;

    l[0] = 0;

    memset(&un, 0, sizeof(un));
    un.sun_family = AF_UNIX;
    strncpy(un.sun_path, path, sizeof(un.sun_path) - 1);
    if (connect(s, (struct sockaddr *)&un, sizeof(un)) != 0) {
        printf("{\"fixture\":\"bridge_memfd_client\",\"mode\":\"%s\",\"ok\":false,\"stage\":\"connect\",\"errno\":%d}\n", scenario, errno);
        return 1;
    }
    if (read_line(s, l, sizeof(l)) < 0 || strcmp(l, "READY") != 0) {
        printf("{\"fixture\":\"bridge_memfd_client\",\"mode\":\"%s\",\"ok\":false,\"stage\":\"ready\",\"errno\":%d}\n", scenario, errno);
        return 1;
    }
    fd = memfd("lkl-peer", MFD_CLOEXEC | MFD_ALLOW_SEALING | (is_exec ? MFD_EXEC : 0));
    if (fd < 0 || ftruncate(fd, size) != 0) {
        printf("{\"fixture\":\"bridge_memfd_client\",\"mode\":\"%s\",\"ok\":false,\"stage\":\"memfd\",\"errno\":%d}\n", scenario, errno);
        return 1;
    }
    m = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (m == MAP_FAILED) {
        printf("{\"fixture\":\"bridge_memfd_client\",\"mode\":\"%s\",\"ok\":false,\"stage\":\"mmap\",\"errno\":%d}\n", scenario, errno);
        return 1;
    }
    if (!strcmp(scenario, "sparse")) {
        /* touch three pages in three different 64 KiB chunks of a large sparse file */
        size_t offs[3] = { 4096, 5 * 65536 + 12288, 100 * 65536 + 40960 };
        int k;

        for (k = 0; k < 3; k++)
            m[offs[k]] = (unsigned char)(0x40 + k);
        touched = 1;
    } else {
        size_t fillsz = size < (16u << 20) ? size : (16u << 20);
        size_t i;

        for (i = 0; i < fillsz; i++)
            m[i] = pat(seed, i);
    }
    snprintf(hdr, sizeof(hdr), "MFD %zu %u %s\n", size, seed, scenario);
    sent = send_fd(s, hdr, strlen(hdr), fd) == 0;
    if (is_exec) {
        /* the memfd is an ordinary Linux file: it cannot cross; the bridge resets the connection */
        int r = read_line(s, l, sizeof(l));

        reply_errno = errno;
        reset = (!sent && (errno == ECONNRESET || errno == EPIPE)) || (r == -3 && errno == ECONNRESET);
        ok = reset;
        goto report;
    }
    if (!sent || read_line(s, l, sizeof(l)) < 0) {
        goto report;
    }
    reply_ok = !strncmp(l, "OK1", 3) || !strncmp(l, "SPARSE", 6) || !strncmp(l, "GROWN", 5);
    if (!strcmp(scenario, "fill") || !strcmp(scenario, "survive")) {
        size_t fillsz = size < (16u << 20) ? size : (16u << 20);
        int i;

        for (i = 0; i < 2000 && !s2c; i++) {                              /* the server's store appears in our mapping without a syscall */
            s2c = check_fill(m, fillsz, seed + 1);
            if (!s2c)
                usleep(1000);
        }
        {
            size_t k;

            for (k = 0; k < fillsz; k++)
                m[k] = pat(seed + 2, k);
        }
        (void)!write(s, "WROTE\n", 6);
        c2s = read_line(s, l, sizeof(l)) >= 0 && !strncmp(l, "OK2", 3);
        if (!strcmp(scenario, "survive")) {
            /* the server is going away: a memfd is not an import, nothing revokes it */
            struct pollfd p = { s, POLLIN, 0 };
            char b[8];
            int i2, end = 0;

            for (i2 = 0; i2 < 50 && !end; i2++)
                if (poll(&p, 1, 100) > 0)
                    end = recv(s, b, sizeof(b), 0) <= 0;
            usleep(500000);
            m[0] = 0x77;
            sigbus = probe_read(m) || probe_read(m + fillsz - 1);
            c2s = c2s && end && m[0] == 0x77;
            sigbus = sigbus ? 1 : 0;
        }
        ok = reply_ok && s2c && c2s && (strcmp(scenario, "survive") != 0 || sigbus == 0);
    } else if (!strcmp(scenario, "sparse")) {
        ok = reply_ok && touched;
    } else if (!strcmp(scenario, "grow")) {
        /* grow the file after the server mapped it: the extension and the old data are both visible to the server */
        size_t big = size * 4, i;

        if (ftruncate(fd, big) != 0)
            goto report;
        munmap(m, size);
        m = mmap(NULL, big, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        if (m == MAP_FAILED)
            goto report;
        for (i = size; i < big; i++)
            m[i] = pat(seed + 3, i);
        snprintf(hdr, sizeof(hdr), "GROWN %zu\n", big);
        (void)!write(s, hdr, strlen(hdr));
        c2s = read_line(s, l, sizeof(l)) >= 0 && !strncmp(l, "OK2", 3);
        ok = reply_ok && c2s;
    }
report:
    printf("{\"fixture\":\"bridge_memfd_client\",\"mode\":\"%s\",\"ok\":%s,\"size\":%zu,\"sent\":%d,\"reply_ok\":%d,\"s2c\":%d,\"c2s\":%d,\"reset\":%d,\"sigbus\":%d,\"reply\":\"%s\",\"reply_errno\":%d}\n",
           scenario, ok ? "true" : "false", size, sent, reply_ok, s2c, c2s, reset, sigbus, l, reply_errno);
    return 0;
}

/* ---- the crossing: a memfd is ordinary guest RAM until it is sent; everything that held before must hold after ---- */

#define KIB(n) ((size_t)(n) << 10)
#define CROSS_SIZE KIB(1024)
#define W_PRE KIB(400)                 /* futex word waited on before the crossing (never touched until then) */
#define W_POST KIB(404)

static int dial_peer(const char *path, const char *who)
{
    struct sockaddr_un un;
    char l[64];
    int s = socket(AF_UNIX, SOCK_STREAM, 0);

    memset(&un, 0, sizeof(un));
    un.sun_family = AF_UNIX;
    strncpy(un.sun_path, path, sizeof(un.sun_path) - 1);
    if (connect(s, (struct sockaddr *)&un, sizeof(un)) != 0 || read_line(s, l, sizeof(l)) < 0 || strcmp(l, "READY") != 0) {
        printf("{\"fixture\":\"bridge_memfd_client\",\"mode\":\"%s\",\"ok\":false,\"stage\":\"dial\",\"errno\":%d}\n", who, errno);
        exit(1);
    }
    return s;
}

static int send_memfd(int s, const char *scen, size_t size, unsigned seed, int fd)
{
    char hdr[96], l[64];

    snprintf(hdr, sizeof(hdr), "MFD %zu %u %s\n", size, seed, scen);
    return send_fd(s, hdr, strlen(hdr), fd) == 0 && read_line(s, l, sizeof(l)) >= 0 && !strcmp(l, "OK1");
}

/* A process that sleeps in FUTEX_WAIT on a shared word: 0 = woken with the word set, 1 = the wake never came. */
static pid_t futex_child(volatile uint32_t *w)
{
    pid_t c = fork();

    if (c == 0) {
        struct timespec to = { 20, 0 };

        while (__atomic_load_n(w, __ATOMIC_ACQUIRE) == 0)
            if (syscall(SYS_futex, w, FUTEX_WAIT, 0, &to, NULL, 0) != 0 && errno == ETIMEDOUT)
                _exit(1);
        _exit(0);
    }
    return c;
}

static int futex_release(volatile uint32_t *w, pid_t child)
{
    int st = 0, woken;

    __atomic_store_n(w, 1, __ATOMIC_RELEASE);
    woken = (int)syscall(SYS_futex, w, FUTEX_WAKE, 1, NULL, NULL, 0);
    return waitpid(child, &st, 0) == child && WIFEXITED(st) && WEXITSTATUS(st) == 0 && woken == 1;
}

/* Stores that race the crossing: every one that returned must still be there.  Each slot is written once, so a lost store cannot be healed by a later one. */
struct racer {
    volatile uint32_t *slot;           /* NULL: pwrite() into fd at off instead */
    int fd;
    off_t off;
    volatile int stop;
    unsigned n, cap, failed;
};

static void *racer_main(void *p)
{
    struct racer *r = p;

    while (!r->stop && r->n < r->cap) {
        uint32_t v = r->n + 1;

        if (r->slot)
            r->slot[r->n] = v;
        else if (pwrite(r->fd, &v, sizeof(v), r->off + (off_t)r->n * 4) != 4)
            r->failed++;
        r->n++;
        if (!(r->n & 15))
            usleep(1000);
    }
    return NULL;
}

static int racer_holds(const struct racer *r, const uint32_t *at)
{
    unsigned i;

    for (i = 0; i < r->n; i++)
        if (at[i] != i + 1)
            return 0;
    return r->n > 0 && !r->failed;
}

static int range_is(const unsigned char *m, size_t from, size_t to, uint32_t seed)
{
    size_t i;

    for (i = from; i < to; i++)
        if (m[i] != pat(seed, i))
            return 0;
    return 1;
}

static void put_range(unsigned char *m, size_t from, size_t to, uint32_t seed)
{
    size_t i;

    for (i = from; i < to; i++)
        m[i] = pat(seed, i);
}

static int run_cross(const char *path)
{
    static unsigned char whole[CROSS_SIZE];
    struct racer ra = { .cap = KIB(128) / 4 }, rw = { .cap = KIB(64) / 4, .off = KIB(256) };
    pthread_t ta, tw;
    unsigned char *m1, *m2, *m3, *wide, *tail, *ro;
    unsigned seed = 51;
    int fd, s, st = 0, pre, before_ok, sent, racing, s2c, c2s, meta, futex_pre, futex_post, forked, moved, views, refused, sealed, grown;
    pid_t c, c2;

    STAGE("cross-setup");
    fd = memfd("cross", MFD_CLOEXEC | MFD_ALLOW_SEALING);
    if (fd < 0 || ftruncate(fd, CROSS_SIZE) != 0)
        return 1;
    m1 = mmap(NULL, CROSS_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    m2 = mmap(NULL, KIB(64), PROT_READ | PROT_WRITE, MAP_SHARED, fd, KIB(64));
    if (m1 == MAP_FAILED || m2 == MAP_FAILED)
        return 1;
    put_range(m1, 0, KIB(128), seed);
    before_ok = pwrite(fd, "FARAWAY", 7, KIB(768) + 100) == 7 && mlock(m1 + 4096, 4096) == 0 && fcntl(fd, F_ADD_SEALS, F_SEAL_SHRINK) == 0;

    c = futex_child((volatile uint32_t *)(m1 + W_PRE));
    usleep(100000);                                                  /* asleep on the word */
    ra.slot = (volatile uint32_t *)(m1 + KIB(128));
    rw.fd = fd;
    pthread_create(&ta, NULL, racer_main, &ra);
    pthread_create(&tw, NULL, racer_main, &rw);
    usleep(20000);

    STAGE("cross-send");
    s = dial_peer(path, "cross");
    sent = send_memfd(s, "cross", CROSS_SIZE, seed, fd);
    usleep(20000);                                                   /* and more stores after it */
    ra.stop = rw.stop = 1;
    pthread_join(ta, NULL);
    pthread_join(tw, NULL);
    STAGE("cross-check");
    racing = racer_holds(&ra, (const uint32_t *)(m1 + KIB(128))) && pread(fd, whole, KIB(64), KIB(256)) == KIB(64) && racer_holds(&rw, (const uint32_t *)whole);
    pre = before_ok && range_is(m1, 0, 4096, seed) && range_is(m1, 8192, KIB(128), seed) && !memcmp(m1 + KIB(768) + 100, "FARAWAY", 7) && probe_zero(m1 + KIB(600), 4096);
    /* the server's stores reach the old mappings, ours reach the server: through a mapping and through pwrite */
    s2c = range_is(m1, 4096, 8192, seed + 1) && !memcmp(m2, m1 + KIB(64), KIB(64));
    m2[100] = 0x33;
    s2c = s2c && m1[KIB(64) + 100] == 0x33;
    m2[100] = pat(seed, KIB(64) + 100);
    put_range(m1, 8192, 12288, seed + 2);
    put_range(whole, 12288, 16384, seed + 3);
    c2s = pwrite(fd, whole + 12288, 4096, 12288) == 4096;
    (void)!write(s, "WROTE\n", 6);
    {
        char l[64];

        c2s = c2s && read_line(s, l, sizeof(l)) >= 0 && !strcmp(l, "OK2");
    }
    /* size and seals */
    {
        struct stat sb;

        errno = 0;
        meta = fstat(fd, &sb) == 0 && sb.st_size == (off_t)CROSS_SIZE && fcntl(fd, F_GET_SEALS) == F_SEAL_SHRINK && ftruncate(fd, KIB(512)) != 0 && errno == EPERM &&
               pread(fd, whole, 7, KIB(768) + 100) == 7 && !memcmp(whole, "FARAWAY", 7);
    }
    STAGE("cross-futex");
    futex_pre = futex_release((volatile uint32_t *)(m1 + W_PRE), c);
    c2 = fork();
    if (c2 == 0) {                                                   /* a waiter on its own, fresh mapping */
        unsigned char *n = mmap(NULL, CROSS_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        struct timespec to = { 20, 0 };

        if (n == MAP_FAILED)
            _exit(2);
        while (__atomic_load_n((uint32_t *)(n + W_POST), __ATOMIC_ACQUIRE) == 0)
            if (syscall(SYS_futex, n + W_POST, FUTEX_WAIT, 0, &to, NULL, 0) != 0 && errno == ETIMEDOUT)
                _exit(1);
        _exit(0);
    }
    usleep(100000);
    futex_post = futex_release((volatile uint32_t *)(m1 + W_POST), c2);
    STAGE("cross-fork");
    c = fork();
    if (c == 0) {                                                    /* the inherited mappings */
        m1[KIB(900)] = 0x3c;
        m2[0] = 0x4d;
        _exit(0);
    }
    forked = c > 0 && waitpid(c, &st, 0) == c && WIFEXITED(st) && WEXITSTATUS(st) == 0 && m1[KIB(900)] == 0x3c && m1[KIB(64)] == 0x4d;
    STAGE("cross-views");
    wide = mremap(m2, KIB(64), KIB(128), MREMAP_MAYMOVE);
    moved = wide != MAP_FAILED && !memcmp(wide, m1 + KIB(64), KIB(128));
    m3 = mmap(NULL, CROSS_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    views = m3 != MAP_FAILED && !memcmp(m3, m1, CROSS_SIZE) && pread(fd, whole, CROSS_SIZE, 0) == (ssize_t)CROSS_SIZE && !memcmp(whole, m1, CROSS_SIZE);
    /* what a mapping of a host object cannot do */
    refused = 0;
    {
        void *p = mmap(NULL, KIB(64), PROT_READ | PROT_EXEC, MAP_SHARED, fd, 0);

        refused += p == MAP_FAILED;
        p = mmap(NULL, KIB(64), PROT_READ | PROT_WRITE, MAP_PRIVATE, fd, 0);
        refused += p == MAP_FAILED;
        refused += mprotect(m1, KIB(64), PROT_READ | PROT_EXEC) != 0;
        refused += fallocate(fd, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE, 0, KIB(64)) != 0;
        p = mmap(NULL, KIB(64), PROT_READ, MAP_PRIVATE, fd, 0);
        refused += p != MAP_FAILED && range_is(p, 0, 4096, seed);
        if (p != MAP_FAILED)
            munmap(p, KIB(64));
        refused += mremap(m1 + KIB(512), KIB(64), KIB(64), MREMAP_MAYMOVE | MREMAP_DONTUNMAP) == MAP_FAILED;
    }
    STAGE("cross-grow");
    grown = ftruncate(fd, CROSS_SIZE * 2) == 0;
    tail = grown ? mmap(NULL, CROSS_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, fd, CROSS_SIZE) : MAP_FAILED;
    grown = tail != MAP_FAILED && probe_zero(tail, CROSS_SIZE) && !memcmp(m1, whole, CROSS_SIZE);
    if (tail != MAP_FAILED)
        munmap(tail, CROSS_SIZE);
    STAGE("cross-seal-write");
    errno = 0;
    sealed = fcntl(fd, F_ADD_SEALS, F_SEAL_WRITE) != 0 && errno == EBUSY;           /* writable mappings are left */
    munlock(m1 + 4096, 4096);
    munmap(m1, CROSS_SIZE);
    if (m3 != MAP_FAILED)
        munmap(m3, CROSS_SIZE);
    if (wide != MAP_FAILED)
        munmap(wide, KIB(128));
    sealed = sealed && fcntl(fd, F_ADD_SEALS, F_SEAL_WRITE) == 0;                   /* ... and now none */
    errno = 0;
    sealed = sealed && mmap(NULL, KIB(64), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0) == MAP_FAILED && errno == EPERM;
    errno = 0;
    sealed = sealed && pwrite(fd, "x", 1, 0) < 0 && errno == EPERM;
    ro = mmap(NULL, KIB(64), PROT_READ, MAP_SHARED, fd, KIB(64));
    sealed = sealed && ro != MAP_FAILED && !memcmp(ro, whole + KIB(64), KIB(64));
    close(s);
    printf("{\"fixture\":\"bridge_memfd_client\",\"mode\":\"cross\",\"sent\":%d,\"before\":%d,\"racing\":%d,\"store_count\":%u,\"write_count\":%u,\"s2c\":%d,\"c2s\":%d,\"meta\":%d,"
           "\"futex_pre\":%d,\"futex_post\":%d,\"fork\":%d,\"mremap\":%d,\"views\":%d,\"refused\":%d,\"grown\":%d,\"sealed\":%d,\"ok\":%s}\n",
           sent, pre, racing, ra.n, rw.n, s2c, c2s, meta, futex_pre, futex_post, forked, moved, views, refused, grown, sealed,
           sent && pre && racing && s2c && c2s && meta && futex_pre && futex_post && forked && moved && views && refused == 6 && grown && sealed ? "true" : "false");
    return 0;
}

/* Many memfds, all populated (through a mapping and through write()), held: the driver reads the host's wired pages meanwhile. */
static int run_heavy(int count, size_t size)
{
    static unsigned char block[65536];
    int *fds = calloc((size_t)count, sizeof(*fds));
    unsigned char **maps = calloc((size_t)count, sizeof(*maps));
    int i, ok = fds && maps;
    size_t k;

    for (i = 0; ok && i < count; i++) {
        fds[i] = memfd("heavy", MFD_CLOEXEC | MFD_ALLOW_SEALING);
        ok = fds[i] >= 0 && ftruncate(fds[i], size) == 0;
        if (!ok)
            break;
        if (i & 1) {
            for (k = 0; ok && k < size; k += sizeof(block)) {
                memset(block, i, sizeof(block));
                ok = pwrite(fds[i], block, sizeof(block), k) == sizeof(block);
            }
        }
        maps[i] = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fds[i], 0);
        ok = ok && maps[i] != MAP_FAILED;
        if (ok && !(i & 1))
            memset(maps[i], i, size);
    }
    printf("{\"fixture\":\"bridge_memfd_client\",\"mode\":\"heavy-ready\",\"ok\":%s,\"count\":%d,\"bytes\":%zu}\n", ok ? "true" : "false", i, (size_t)i * size);
    fflush(stdout);
    sleep(12);
    for (i = 0; ok && i < count; i++)
        for (k = 0; ok && k < size; k += 4096)
            ok = maps[i][k] == (unsigned char)i;
    printf("{\"fixture\":\"bridge_memfd_client\",\"mode\":\"heavy\",\"ok\":%s}\n", ok ? "true" : "false");
    return 0;
}

static double mono_ms(void)
{
    struct timespec t;

    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1e3 + t.tv_nsec / 1e6;
}

static volatile int tick_stop;
static double tick_gap;                      /* the longest time another thread did not run */
static void *ticker(void *unused)
{
    double last = mono_ms();

    (void)unused;
    while (!tick_stop) {
        struct timespec one = { 0, 1000000 };
        double now;

        nanosleep(&one, NULL);
        now = mono_ms();
        if (now - last > tick_gap)
            tick_gap = now - last;
        last = now;
    }
    return NULL;
}

struct copier { int fd; double ms; int ok; };
static void *copier_main(void *p)
{
    struct copier *c = p;
    char b[8] = "COPIED", back[8] = "";
    double t0;

    usleep(200000);
    t0 = mono_ms();
    c->ok = pwrite(c->fd, b, 6, KIB(6144)) == 6 && pread(c->fd, back, 6, KIB(6144)) == 6 && !memcmp(b, back, 6);
    c->ms = mono_ms() - t0;
    return NULL;
}

/* A page fault, and a write(), into a memfd that crossed while the host has no page for the new chunk (core boot knobs win_short_ms / win_short_off_kib=4096): both wait it out in Linux,
 * so the CPU stays free for the other threads (one LKL CPU: a waiter that kept it would stop them all). */
static int run_short(const char *path)
{
    struct copier cp = { 0 };
    pthread_t tt, tc;
    unsigned char *m;
    size_t size = KIB(8192);
    double t0, fault_ms;
    int fd, s, sent, ok;

    fd = memfd("short", MFD_CLOEXEC);
    if (fd < 0 || ftruncate(fd, size) != 0 || (m = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0)) == MAP_FAILED)
        return 1;
    put_range(m, 0, 4096, 61);
    s = dial_peer(path, "short");
    sent = send_memfd(s, "keep", size, 61, fd);
    cp.fd = fd;
    pthread_create(&tt, NULL, ticker, NULL);
    pthread_create(&tc, NULL, copier_main, &cp);
    usleep(50000);
    t0 = mono_ms();
    m[KIB(4096)] = 0x5a;                                             /* the first map at 4 MiB starts the shortage */
    fault_ms = mono_ms() - t0;
    pthread_join(tc, NULL);
    tick_stop = 1;
    pthread_join(tt, NULL);
    ok = sent && m[KIB(4096)] == 0x5a && range_is(m, 0, 4096, 61) && cp.ok;
    close(s);
    printf("{\"fixture\":\"bridge_memfd_client\",\"mode\":\"short\",\"ok\":%s,\"sent\":%d,\"fault_ms\":%.0f,\"copy_ms\":%.0f,\"max_gap_ms\":%.0f}\n", ok ? "true" : "false", sent, fault_ms, cp.ms, tick_gap);
    return 0;
}

int main(int argc, char **argv)
{
    struct sigaction sa;
    size_t size = 1 << 20;

    signal(SIGPIPE, SIG_IGN);
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_bus;
    sigaction(SIGBUS, &sa, NULL);
    if (argc >= 2 && !strcmp(argv[1], "local"))
        return run_local();
    if (argc >= 3 && !strcmp(argv[1], "heavy"))
        return run_heavy(atoi(argv[2]), size);
    if (argc < 3)
        return 2;
    if (argc >= 5 && !strcmp(argv[3], "--size"))
        size = strtoull(argv[4], NULL, 0);
    if (!strcmp(argv[2], "cross"))
        return run_cross(argv[1]);
    if (!strcmp(argv[2], "short"))
        return run_short(argv[1]);
    return run_peer(argv[1], argv[2], size);
}
