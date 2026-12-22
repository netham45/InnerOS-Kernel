/*
 * bridge_pool_client.c - guest client of fixtures/bridge_pool_peer.c: REGULAR files as wl_shm-style pools over the socket bridge.  Static Linux binary in the guest.  Stock
 * Wine's wayland driver hands wl_shm.create_pool an unlinked regular file (wineserver's tmpmap), mmaps it MAP_SHARED and keeps writing into it; this client does the same and
 * the peer (a FreeBSD process) must see the writes: the bridge gives it a shadow object and refreshes it from the file before every later message.
 *
 *   bridge_pool_client PATH MODE [--dir D] [--tmpfs] [--size N] [--hold-ms MS] [--idle-ms MS]      --tmpfs: mount a tmpfs on D unless it is one (D is created when missing)
 *
 * MODE
 *   main    two pools on one connection, in D (default /tmp: pass /dev/shm for tmpfs or a directory of the root file system):
 *           pool 0  an unlinked file, ftruncate(--size), MAP_SHARED|PROT_WRITE, pattern A written through the mapping, then "POOL1 + fd"; the peer checks it ("initial")
 *           pool 1  an unlinked file written with pwrite only (never mapped), pattern P, 200 ms of quiet before it is sent: its refresh is skipped while nothing changes
 *           then CHK of A (a later message re-syncs), a middle region rewritten through the mapping WITHOUT sending anything and checked by the very next message ("commit_mmap"),
 *           the regions around it unchanged ("edges"), a pwrite into pool 1 checked the same way ("commit_pwrite"), the file grown with ftruncate + mremap and pattern C written
 *           at the new tail ("grow": the peer sees the larger object and C; "grow_keeps": B is still there), the same file sent again ("dedupe": the same pool), event row
 *           "dedupe" and --hold-ms of silence (the gate samples the bridge counters), then munmap + close of file 0 and "CLOSE 0" ("released": the pool ends, event row "released"
 *           and --hold-ms), QUIT.
 *   basic   one pool of 1 MiB, created, sent, checked.
 *   refuse KIND   a descriptor the pool right refuses must reset the connection (and only that), the next connection must work ("next_ok").  KIND:
 *           big (a sparse file over 256 MiB), dev (/dev/null), fifo (a named FIFO), proc (/proc/version), wronly (a regular file opened O_WRONLY),
 *           count (33 pools: the 33rd is refused), total (three sparse files of 200 MiB: the third passes the 512 MiB per-connection total)
 *   hot     a pool, event row "hot_ready", then PING/PONG with a write into the mapping every round until the connection breaks (the gate kills the peer): "ok" iff the error
 *           is ECONNRESET / EPIPE / end of stream, within --idle-ms.
 *   memfd VARIANT   memfd_create("wine-mapping", MFD_EXEC ...) as a pool (what Proton-GE / Arch Wine use): exec, exec-sealed, exec-wseal, exec-grow, noexec (MFD_NOEXEC_SEAL, the hostshm control), private (a plain memfd with a private mapping: it cannot cross);
 *           pattern, stores through the mapping, a store followed by munmap, growth (exec-grow), seals, all checked by the peer; event row "memfd_held" and --hold-ms.
 * One JSON row per run (fixture bridge_pool_client); event rows (fixture bridge_pool_event) while it runs.  Never hangs: every wait has --idle-ms (default 30000).
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/un.h>
#include <sys/vfs.h>
#include <sys/syscall.h>
#include <fcntl.h>
#include <time.h>
#include <unistd.h>

#define SEED_A 3u
#define SEED_B 5u
#define SEED_C 7u
#define SEED_P 11u
#define SEED_Q 13u
#define SEED_R 17u

#ifndef MFD_CLOEXEC
#define MFD_CLOEXEC 1u
#endif
#ifndef MFD_ALLOW_SEALING
#define MFD_ALLOW_SEALING 2u
#endif
#ifndef MFD_NOEXEC_SEAL
#define MFD_NOEXEC_SEAL 8u
#endif
#ifndef MFD_EXEC
#define MFD_EXEC 0x10u
#endif
#ifndef F_ADD_SEALS
#define F_ADD_SEALS 1033
#define F_SEAL_SHRINK 2
#define F_SEAL_GROW 4
#define F_SEAL_WRITE 8
#endif

static int opt_idle_ms = 30000;
static int opt_hold_ms = 0;
static long long opt_size = 4ll << 20;
static const char *opt_dir = "/tmp";
static int opt_tmpfs;
static const char *opt_path;

static unsigned char pat(uint32_t seed, uint64_t i) { return (unsigned char)(((i + seed) * 0x9e3779b97f4a7c15ull) >> 53); }

static void fill(unsigned char *m, uint32_t seed, uint64_t from, uint64_t len)
{
    uint64_t i;

    for (i = from; i < from + len; i++)
        m[i] = pat(seed, i);
}

static void sleep_ms(int ms)
{
    struct timespec ts = { ms / 1000, (long)(ms % 1000) * 1000000L };

    while (nanosleep(&ts, &ts) != 0 && errno == EINTR)
        ;
}

static void event(const char *name)
{
    printf("{\"fixture\":\"bridge_pool_event\",\"event\":\"%s\"}\n", name);
    fflush(stdout);
}

/* ---- the connection ---- */

static int dial(void)
{
    struct sockaddr_un un;
    int s = socket(AF_UNIX, SOCK_STREAM, 0);

    if (s < 0)
        return -1;
    memset(&un, 0, sizeof(un));
    un.sun_family = AF_UNIX;
    if (strlen(opt_path) >= sizeof(un.sun_path)) {
        close(s);
        errno = ENAMETOOLONG;
        return -1;
    }
    memcpy(un.sun_path, opt_path, strlen(opt_path) + 1);
    if (connect(s, (struct sockaddr *)&un, sizeof(un)) != 0) {
        int e = errno;

        close(s);
        errno = e;
        return -1;
    }
    return s;
}

/* One line, with `fd` (when >= 0) in its SCM_RIGHTS.  0, or -errno. */
static int send_line(int s, int fd, const char *fmt, ...)
{
    char line[200], cb[CMSG_SPACE(sizeof(int))];
    struct iovec v = { line, 0 };
    struct msghdr mh;
    va_list ap;
    int n;
    ssize_t r;

    va_start(ap, fmt);
    n = vsnprintf(line, sizeof(line) - 1, fmt, ap);
    va_end(ap);
    line[n++] = '\n';
    v.iov_len = (size_t)n;
    memset(&mh, 0, sizeof(mh));
    mh.msg_iov = &v;
    mh.msg_iovlen = 1;
    if (fd >= 0) {
        struct cmsghdr *cm = (struct cmsghdr *)cb;

        memset(cb, 0, sizeof(cb));
        mh.msg_control = cb;
        mh.msg_controllen = sizeof(cb);
        cm->cmsg_level = SOL_SOCKET;
        cm->cmsg_type = SCM_RIGHTS;
        cm->cmsg_len = CMSG_LEN(sizeof(int));
        memcpy(CMSG_DATA(cm), &fd, sizeof(int));
    }
    do
        r = sendmsg(s, &mh, MSG_NOSIGNAL);
    while (r < 0 && errno == EINTR);
    return r == n ? 0 : (r < 0 ? -errno : -EIO);
}

/* One reply line.  Length, 0 = end of stream, -errno otherwise (-ETIMEDOUT: nothing within --idle-ms). */
static int recv_line(int s, char *b, size_t cap)
{
    size_t n = 0;

    while (n + 1 < cap) {
        struct pollfd p = { s, POLLIN, 0 };
        char c;
        ssize_t r;
        int pr = poll(&p, 1, opt_idle_ms);

        if (pr == 0)
            return -ETIMEDOUT;
        if (pr < 0) {
            if (errno == EINTR)
                continue;
            return -errno;
        }
        r = recv(s, &c, 1, 0);
        if (r < 0 && errno == EINTR)
            continue;
        if (r < 0)
            return -errno;
        if (r == 0)
            return 0;
        if (c == '\n')
            break;
        b[n++] = c;
    }
    b[n] = 0;
    return (int)n + 1;
}

/* A request and its reply: 0, or the failure (send errno, -ECONNRESET, 0 for a clean end of stream is reported as -ECONNABORTED). */
static int ask(int s, int fd, char *reply, size_t cap, const char *fmt, ...)
{
    char line[200];
    va_list ap;
    int e, n;

    va_start(ap, fmt);
    n = vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);
    (void)n;
    e = send_line(s, fd, "%s", line);
    if (e)
        return e;
    n = recv_line(s, reply, cap);
    if (n == 0)
        return -ECONNABORTED;
    return n < 0 ? n : 0;
}

static int is_break(int e)
{
    return e == -ECONNRESET || e == -EPIPE || e == -ECONNABORTED;
}

/* ---- files ---- */

/* An unlinked regular file in `dir`, opened read-write: what wineserver's tmpmap is. */
static int tmp_file(const char *dir, const char *tag)
{
    char path[200];
    int fd;

    snprintf(path, sizeof(path), "%s/lklpool-%s-XXXXXX", dir, tag);
    fd = mkstemp(path);
    if (fd < 0 && errno == ENOENT && mkdir(dir, 0777) == 0) {      /* a scratch directory of our own (/mnt/lklpool) or a missing /dev/shm */
        snprintf(path, sizeof(path), "%s/lklpool-%s-XXXXXX", dir, tag);
        fd = mkstemp(path);
    }
    if (fd >= 0)
        unlink(path);
    return fd;
}

static long fs_type(int fd)
{
    struct statfs sf;

    return fstatfs(fd, &sf) == 0 ? (long)sf.f_type : -1;
}

static int pwrite_all(int fd, const unsigned char *b, size_t n, off_t off)
{
    while (n) {
        ssize_t w = pwrite(fd, b, n, off);

        if (w <= 0)
            return -1;
        b += w;
        n -= (size_t)w;
        off += w;
    }
    return 0;
}

/* pat(seed, ..) over [from, from+len) into the file by pwrite (never mapped). */
static int pwrite_pat(int fd, uint32_t seed, uint64_t from, uint64_t len)
{
    unsigned char *b = malloc(65536);
    uint64_t done = 0;
    int rc = 0;

    if (!b)
        return -1;
    while (done < len && !rc) {
        uint64_t n = len - done < 65536 ? len - done : 65536, k;

        for (k = 0; k < n; k++)
            b[k] = pat(seed, from + done + k);
        rc = pwrite_all(fd, b, (size_t)n, (off_t)(from + done));
        done += n;
    }
    free(b);
    return rc;
}

/* ---- checks ---- */

/* "OK <object size>": 1 and *st; 0 otherwise. */
static int reply_ok(const char *r, long long *st)
{
    long long v = 0;

    if (strncmp(r, "OK", 2) != 0)
        return 0;
    if (sscanf(r, "OK %lld", &v) == 1 && st)
        *st = v;
    return 1;
}

static int chk(int s, unsigned idx, uint32_t seed, uint64_t from, uint64_t len, long long *st)
{
    char r[96];

    return ask(s, -1, r, sizeof(r), "CHK %u %u %llu %llu", idx, seed, (unsigned long long)from, (unsigned long long)len) == 0 && reply_ok(r, st);
}

struct pool_reply { int idx; long long st, bad; int same; };

/* Send the pool: "POOL1 <size> <seed|N>" + fd.  0 when the peer answered POOLED (filled in), else the failure (-errno, or 1 = an ERR line). */
static int send_pool(int s, int fd, long long size, const char *seed, struct pool_reply *pr)
{
    char r[96];
    int e = ask(s, fd, r, sizeof(r), "POOL1 %lld %s", size, seed);

    memset(pr, 0, sizeof(*pr));
    pr->bad = -2;
    if (e)
        return e;
    if (sscanf(r, "POOLED %d %lld %lld %d", &pr->idx, &pr->st, &pr->bad, &pr->same) != 4)
        return 1;
    return 0;
}

/* ---- the rows ---- */

static char row[2048];
static size_t rowlen;

static void add(const char *fmt, ...)
{
    va_list ap;
    int n;

    va_start(ap, fmt);
    n = vsnprintf(row + rowlen, sizeof(row) - rowlen, fmt, ap);
    va_end(ap);
    if (n > 0 && rowlen + (size_t)n < sizeof(row))
        rowlen += (size_t)n;
}

static void row_begin(const char *mode)
{
    rowlen = 0;
    add("{\"fixture\":\"bridge_pool_client\",\"mode\":\"%s\"", mode);
}

static int row_end(int ok)
{
    add(",\"ok\":%s}\n", ok ? "true" : "false");
    fputs(row, stdout);
    fflush(stdout);
    return ok ? 0 : 1;
}

/* ---- modes ---- */

static int mode_main(void)
{
    const unsigned long long S = (unsigned long long)opt_size, S2 = (1ull << 20) + 12345, G = 3 * 65536 + 777, FROM_B = S / 4 + 17, LEN_B = 300000, FROM_Q = S2 / 2 + 5, LEN_Q = 65536 + 100;
    int fd1 = -1, fd2 = -1, s = -1, ok = 0, e;
    unsigned char *m1 = MAP_FAILED;
    struct pool_reply p0 = { 0, 0, -2, 0 }, p1 = { 0, 0, -2, 0 }, p2 = { 0, 0, -2, 0 };
    long long st1 = 0, st2 = 0;
    char r[96] = "";
    int initial = 0, initial2 = 0, chk_a = 0, commit_mmap = 0, edges = 0, chk_p = 0, commit_pwrite = 0, pwrite_edges = 0, grow = 0, grow_keeps = 0, dedupe_ok = 0, closed_ok = 0;
    int err_at = 0;
    long fst = -1;

    row_begin("main");
    fd1 = tmp_file(opt_dir, "mmap");
    fd2 = tmp_file(opt_dir, "pwrite");
    if (fd1 < 0 || fd2 < 0 || ftruncate(fd1, (off_t)S) != 0 || ftruncate(fd2, (off_t)S2) != 0) {
        add(",\"error\":\"file\",\"errno\":%d", errno);
        goto out;
    }
    fst = fs_type(fd1);
    m1 = mmap(NULL, S, PROT_READ | PROT_WRITE, MAP_SHARED, fd1, 0);
    if (m1 == MAP_FAILED) {
        add(",\"error\":\"mmap\",\"errno\":%d", errno);
        goto out;
    }
    fill(m1, SEED_A, 0, S);
    if (pwrite_pat(fd2, SEED_P, 0, S2) != 0) {
        add(",\"error\":\"pwrite\",\"errno\":%d", errno);
        goto out;
    }
    sleep_ms(200);                  /* pool 1's stamps are then old enough to be trusted: its refreshes are skipped while nothing changes */
    s = dial();
    if (s < 0) {
        add(",\"error\":\"connect\",\"errno\":%d", errno);
        goto out;
    }
    err_at = 1;
    e = send_pool(s, fd1, (long long)S, "3", &p0);
    initial = e == 0 && p0.idx == 0 && p0.bad == -1 && p0.st >= (long long)S;
    if (e)
        goto fail;
    err_at = 2;
    e = send_pool(s, fd2, (long long)S2, "11", &p1);
    initial2 = e == 0 && p1.idx == 1 && p1.bad == -1 && p1.st >= (long long)S2;
    if (e)
        goto fail;
    err_at = 3;
    chk_a = chk(s, 0, SEED_A, 0, S, &st1);                  /* a later message: the refresh finds nothing new */
    chk_p = chk(s, 1, SEED_P, 0, S2, NULL);                 /* pool 1: skipped, still right */
    /* the commit order: store through the mapping, send nothing, the very next message is checked */
    fill(m1, SEED_B, FROM_B, LEN_B);
    commit_mmap = chk(s, 0, SEED_B, FROM_B, LEN_B, NULL);
    edges = chk(s, 0, SEED_A, 0, FROM_B, NULL) && chk(s, 0, SEED_A, FROM_B + LEN_B, S - FROM_B - LEN_B, NULL);
    /* the same with pwrite on a file nobody has mapped (mtime tells) */
    sleep_ms(50);
    if (pwrite_pat(fd2, SEED_Q, FROM_Q, LEN_Q) != 0) {
        add(",\"error\":\"pwrite2\",\"errno\":%d", errno);
        goto out;
    }
    commit_pwrite = chk(s, 1, SEED_Q, FROM_Q, LEN_Q, NULL);
    pwrite_edges = chk(s, 1, SEED_P, 0, FROM_Q, NULL) && chk(s, 1, SEED_P, FROM_Q + LEN_Q, S2 - FROM_Q - LEN_Q, NULL);
    /* growth: ftruncate + mremap, pattern C at the new tail; the peer must see the bigger object and C, and the old content */
    err_at = 4;
    if (ftruncate(fd1, (off_t)(S + G)) != 0) {
        add(",\"error\":\"grow\",\"errno\":%d", errno);
        goto out;
    }
    m1 = mremap(m1, S, S + G, MREMAP_MAYMOVE);
    if (m1 == MAP_FAILED) {
        add(",\"error\":\"mremap\",\"errno\":%d", errno);
        goto out;
    }
    fill(m1, SEED_C, S, G);
    grow = chk(s, 0, SEED_C, S, G, &st2) && st2 > st1;
    grow_keeps = chk(s, 0, SEED_B, FROM_B, LEN_B, NULL) && chk(s, 0, SEED_A, 0, FROM_B, NULL);
    /* the same file once more: the same pool (no new object, no copy) */
    err_at = 5;
    e = send_pool(s, fd1, (long long)(S + G), "N", &p2);
    dedupe_ok = e == 0 && p2.idx == 2 && p2.st == st2;
    if (e)
        goto fail;
    event("dedupe");
    sleep_ms(opt_hold_ms);
    if (ask(s, -1, r, sizeof(r), "CLOSE 2") != 0 || strcmp(r, "OK") != 0)
        goto fail;
    /* the client is done with file 0: after munmap + close our reference is the file's last, the next message ends the pool */
    err_at = 6;
    munmap(m1, S + G);
    m1 = MAP_FAILED;
    close(fd1);
    fd1 = -1;
    closed_ok = ask(s, -1, r, sizeof(r), "CLOSE 0") == 0 && strcmp(r, "OK") == 0;
    event("released");
    sleep_ms(opt_hold_ms);
    ok = initial && initial2 && chk_a && chk_p && commit_mmap && edges && commit_pwrite && pwrite_edges && grow && grow_keeps && dedupe_ok && closed_ok;
    add(",\"dir\":\"%s\",\"fstype\":\"0x%lx\",\"size\":%llu,\"size2\":%llu,\"initial\":%d,\"initial_st\":%lld,\"initial2\":%d,\"chk_a\":%d,\"chk_p\":%d,\"commit_mmap\":%d,\"edges\":%d,"
        "\"commit_pwrite\":%d,\"pwrite_edges\":%d,\"grow\":%d,\"grow_st\":%lld,\"grow_keeps\":%d,\"dedupe_ok\":%d,\"dedupe_same\":%d,\"closed_ok\":%d,\"len_b\":%llu,\"len_q\":%llu,\"grow_len\":%llu",
        opt_dir, fst, S, S2, initial, p0.st, initial2, chk_a, chk_p, commit_mmap, edges, commit_pwrite, pwrite_edges, grow, st2, grow_keeps, dedupe_ok, p2.same, closed_ok, LEN_B, LEN_Q, G);
    (void)send_line(s, -1, "QUIT");
    goto out;
fail:
    add(",\"error\":\"protocol\",\"at\":%d,\"errno\":%d,\"initial\":%d,\"initial_bad\":%lld,\"reply\":\"%s\"", err_at, -e, initial, p0.bad, r);
out:
    if (s >= 0)
        close(s);
    if (m1 != MAP_FAILED)
        munmap(m1, S + G);
    if (fd1 >= 0)
        close(fd1);
    if (fd2 >= 0)
        close(fd2);
    return row_end(ok);
}

/* One pool of `size` bytes in a fresh file, sent and checked on connection `s`.  Returns 1 when the peer saw the pattern. */
static int basic_on(int s, size_t size, uint32_t seed, unsigned char **keep_map, int *keep_fd)
{
    int fd = tmp_file(opt_dir, "basic");
    unsigned char *m;
    struct pool_reply pr;
    char sd[16];
    int e, good;

    if (fd < 0 || ftruncate(fd, (off_t)size) != 0)
        return 0;
    m = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (m == MAP_FAILED) {
        close(fd);
        return 0;
    }
    fill(m, seed, 0, size);
    snprintf(sd, sizeof(sd), "%u", seed);
    e = send_pool(s, fd, (long long)size, sd, &pr);
    good = e == 0 && pr.bad == -1 && chk(s, (unsigned)pr.idx, seed, 0, size, NULL);
    if (keep_map) {
        *keep_map = m;
        *keep_fd = fd;
    } else {
        munmap(m, size);
        close(fd);
    }
    return good;
}

static int mode_basic(void)
{
    int s = dial(), good = 0;

    row_begin("basic");
    if (s >= 0) {
        good = basic_on(s, 1 << 20, 9, NULL, NULL);
        (void)send_line(s, -1, "QUIT");
        close(s);
    }
    add(",\"connected\":%d,\"good\":%d", s >= 0, good);
    return row_end(good);
}

static int open_refused(const char *kind, long long *size_out, const char **seed_out)
{
    int fd = -1;

    *size_out = 4096;
    *seed_out = "N";
    if (!strcmp(kind, "big")) {
        fd = tmp_file(opt_dir, "big");
        *size_out = 257ll << 20;
        if (fd >= 0 && ftruncate(fd, (off_t)*size_out) != 0) {
            close(fd);
            fd = -1;
        }
    } else if (!strcmp(kind, "dev")) {
        fd = open("/dev/null", O_RDWR);
    } else if (!strcmp(kind, "fifo")) {
        char path[200];

        snprintf(path, sizeof(path), "%s/lklpool-fifo-%d", opt_dir, (int)getpid());
        unlink(path);
        if (mkfifo(path, 0600) == 0) {
            fd = open(path, O_RDWR | O_NONBLOCK);
            unlink(path);
        }
    } else if (!strcmp(kind, "proc")) {
        fd = open("/proc/version", O_RDONLY);
    } else if (!strcmp(kind, "wronly")) {
        char path[200];

        snprintf(path, sizeof(path), "%s/lklpool-wronly-%d", opt_dir, (int)getpid());
        unlink(path);
        fd = open(path, O_WRONLY | O_CREAT | O_EXCL, 0600);
        if (fd >= 0) {
            unlink(path);
            if (ftruncate(fd, 65536) != 0) {
                close(fd);
                fd = -1;
            }
            *size_out = 65536;
        }
    }
    return fd;
}

static int mode_refuse(const char *kind)
{
    int s = dial(), reset = 0, pooled = 0, next_ok = 0, sent = 0, e = 0, ok;
    struct pool_reply pr;
    int i, n_files = 1, total = !strcmp(kind, "total"), count = !strcmp(kind, "count"), keep[40], nkeep = 0;

    row_begin("refuse");
    add(",\"kind\":\"%s\"", kind);
    if (s < 0) {
        add(",\"error\":\"connect\",\"errno\":%d", errno);
        return row_end(0);
    }
    if (total)
        n_files = 3;
    if (count)
        n_files = 33;
    for (i = 0; i < n_files; i++) {
        long long size = 4096;
        const char *seed = "N";
        int fd = -1;

        if (total) {
            fd = tmp_file(opt_dir, "total");
            size = 200ll << 20;
            if (fd >= 0 && ftruncate(fd, (off_t)size) != 0) {
                close(fd);
                fd = -1;
            }
        } else if (count) {
            fd = tmp_file(opt_dir, "count");
            size = 65536;
            if (fd >= 0 && ftruncate(fd, (off_t)size) != 0) {
                close(fd);
                fd = -1;
            }
        } else {
            fd = open_refused(kind, &size, &seed);
        }
        if (fd < 0) {
            add(",\"error\":\"open\",\"errno\":%d", errno);
            close(s);
            return row_end(0);
        }
        sent++;
        e = send_pool(s, fd, size, seed, &pr);
        keep[nkeep++] = fd;             /* open until the end: a pool whose file the guest closed ends at the next message, and the limits count live pools */
        if (e == 0) {
            pooled++;
            continue;
        }
        reset = is_break(e);
        break;
    }
    while (nkeep)
        close(keep[--nkeep]);
    close(s);
    s = dial();                         /* the connection after the refusal: it must work */
    if (s >= 0) {
        next_ok = basic_on(s, 1 << 20, 15, NULL, NULL);
        (void)send_line(s, -1, "QUIT");
        close(s);
    }
    /* what the kind must produce: a reset at the first descriptor (count: after 32 pools, total: after two) */
    ok = reset && next_ok && pooled == (count ? 32 : total ? 2 : 0);
    add(",\"sent\":%d,\"pooled\":%d,\"reset\":%d,\"last_error\":%d,\"next_ok\":%d", sent, pooled, reset, e, next_ok);
    return row_end(ok);
}

/* memfd_create("wine-mapping", ...) as a pool: what recent Wine (Proton-GE, Arch) backs wl_shm with.  MFD_EXEC memfds are ordinary Linux files in the guest (they stay exec-capable there
 * for Wine's PE mappings), so the server gets a shadow object; a MFD_NOEXEC_SEAL memfd is a FreeBSD shared-memory object already and is sent as it is.  VARIANT:
 *   exec        MFD_EXEC: pattern, stores through the mapping, a store followed by munmap, all checked by the next message
 *   exec-sealed MFD_EXEC|MFD_ALLOW_SEALING with F_SEAL_SHRINK|F_SEAL_GROW added before the send, then the same stores
 *   exec-wseal  MFD_EXEC|MFD_ALLOW_SEALING, pattern written, unmapped, F_SEAL_WRITE|SHRINK|GROW: the sealed content must arrive
 *   exec-grow   MFD_EXEC: after the send the file grows (ftruncate + mremap, wl_shm_pool.resize) and a pattern is written at the new tail
 *   noexec      MFD_NOEXEC_SEAL: the control, a hostshm memfd (no pool)
 *   private     a plain memfd that also has a private mapping when it is sent: the object cannot replace its pages, the server gets a shadow
 * The peer is also asked to map the object PROT_EXEC ("EXEC"): the answer is reported, not judged here. */
static int mode_memfd(const char *variant)
{
    const unsigned long long S = (unsigned long long)opt_size, G = 3 * 65536 + 777, FROM_B = S / 4 + 17, LEN_B = 300000, FROM_C = S / 2 + 3, LEN_C = 70000;
    int noexec = !strcmp(variant, "noexec"), sealed = !strcmp(variant, "exec-sealed"), wseal = !strcmp(variant, "exec-wseal"), grow_v = !strcmp(variant, "exec-grow");
    int priv = !strcmp(variant, "private");
    unsigned flags = MFD_CLOEXEC | (noexec ? MFD_NOEXEC_SEAL : priv ? 0 : MFD_EXEC) | (sealed || wseal ? MFD_ALLOW_SEALING : 0);
    int fd, s = -1, e, ok = 0, seal_ok = -1, initial = 0, chk_a = 0, commit_mmap = 1, edges = 1, munmap_store = 1, grow = 1, grow_keeps = 1, exec_errno = -1;
    unsigned char *m = MAP_FAILED;
    unsigned long long cur = S;
    struct pool_reply p0;
    long long st1 = 0, st2 = 0;
    char r[96] = "";

    row_begin("memfd");
    add(",\"variant\":\"%s\"", variant);
    fd = (int)syscall(SYS_memfd_create, "wine-mapping", flags);
    if (fd < 0 || ftruncate(fd, (off_t)S) != 0) {
        add(",\"error\":\"memfd\",\"errno\":%d", errno);
        return row_end(0);
    }
    if (sealed)
        seal_ok = fcntl(fd, F_ADD_SEALS, F_SEAL_SHRINK | F_SEAL_GROW) == 0;
    m = mmap(NULL, S, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (m == MAP_FAILED) {
        add(",\"error\":\"mmap\",\"errno\":%d", errno);
        return row_end(0);
    }
    fill(m, SEED_A, 0, S);
    if (priv && mmap(NULL, S, PROT_READ | PROT_WRITE, MAP_PRIVATE, fd, 0) == MAP_FAILED) {
        add(",\"error\":\"private\",\"errno\":%d", errno);
        return row_end(0);
    }
    if (wseal) {
        munmap(m, S);
        m = MAP_FAILED;
        seal_ok = fcntl(fd, F_ADD_SEALS, F_SEAL_WRITE | F_SEAL_SHRINK | F_SEAL_GROW) == 0;
    }
    add(",\"fstype\":\"0x%lx\"", fs_type(fd));
    s = dial();
    if (s < 0) {
        add(",\"error\":\"connect\",\"errno\":%d", errno);
        return row_end(0);
    }
    e = send_pool(s, fd, (long long)S, "3", &p0);
    initial = e == 0 && p0.idx == 0 && p0.bad == -1 && p0.st >= (long long)S;
    if (e)
        goto fail;
    chk_a = chk(s, 0, SEED_A, 0, S, &st1);
    if (!wseal) {
        fill(m, SEED_B, FROM_B, LEN_B);                 /* a store no message announced */
        commit_mmap = chk(s, 0, SEED_B, FROM_B, LEN_B, NULL);
        edges = chk(s, 0, SEED_A, 0, FROM_B, NULL) && chk(s, 0, SEED_A, FROM_B + LEN_B, S - FROM_B - LEN_B, NULL);
        if (grow_v) {
            if (ftruncate(fd, (off_t)(S + G)) != 0)
                goto fail;
            m = mremap(m, S, S + G, MREMAP_MAYMOVE);
            if (m == MAP_FAILED)
                goto fail;
            cur = S + G;
            fill(m, SEED_C, S, G);
            grow = chk(s, 0, SEED_C, S, G, &st2) && st2 > st1;
            grow_keeps = chk(s, 0, SEED_B, FROM_B, LEN_B, NULL);
        }
        fill(m, SEED_R, FROM_C, LEN_C);                 /* a store followed by munmap, still before any message */
        munmap(m, cur);
        m = MAP_FAILED;
        munmap_store = chk(s, 0, SEED_R, FROM_C, LEN_C, NULL) && chk(s, 0, SEED_B, FROM_B, LEN_B, NULL);
    }
    if (ask(s, -1, r, sizeof(r), "EXEC 0") == 0)
        sscanf(r, "EXEC %d", &exec_errno);
    event("memfd_held");
    sleep_ms(opt_hold_ms);
    ok = initial && chk_a && commit_mmap && edges && munmap_store && grow && grow_keeps && (seal_ok != 0);
    add(",\"initial\":%d,\"initial_st\":%lld,\"chk_a\":%d,\"commit_mmap\":%d,\"edges\":%d,\"munmap_store\":%d,\"seal_ok\":%d,\"grow\":%d,\"grow_st\":%lld,\"grow_keeps\":%d,\"exec_errno\":%d,"
        "\"size\":%llu,\"len_b\":%llu,\"len_c\":%llu,\"grow_len\":%llu", initial, p0.st, chk_a, commit_mmap, edges, munmap_store, seal_ok, grow, st2, grow_keeps, exec_errno, S, LEN_B, LEN_C, grow_v ? G : 0ull);
    (void)send_line(s, -1, "QUIT");
    goto out;
fail:
    add(",\"error\":\"protocol\",\"errno\":%d,\"initial\":%d,\"reply\":\"%s\"", -e, initial, r);
out:
    if (s >= 0)
        close(s);
    if (m != MAP_FAILED)
        munmap(m, cur);
    close(fd);
    return row_end(ok);
}

static int mode_hot(void)
{
    int s = dial(), rounds = 0, e = 0, broke = 0;
    unsigned char *m = NULL;
    int fd = -1, good = 0;
    char r[64];
    struct timespec t0, t1;

    row_begin("hot");
    if (s < 0) {
        add(",\"error\":\"connect\",\"errno\":%d", errno);
        return row_end(0);
    }
    good = basic_on(s, 1 << 20, 17, &m, &fd);
    if (!good) {
        add(",\"error\":\"pool\"");
        close(s);
        return row_end(0);
    }
    event("hot_ready");
    clock_gettime(CLOCK_MONOTONIC, &t0);
    for (;;) {
        m[(rounds * 4099) % (1 << 20)] ^= 1;      /* work for the refresh: the mapping is writable, every message copies */
        e = ask(s, -1, r, sizeof(r), "PING");
        if (e || strcmp(r, "PONG") != 0)
            break;
        rounds++;
        clock_gettime(CLOCK_MONOTONIC, &t1);
        if ((t1.tv_sec - t0.tv_sec) * 1000 + (t1.tv_nsec - t0.tv_nsec) / 1000000 > opt_idle_ms)
            break;
        sleep_ms(20);
    }
    broke = is_break(e);
    add(",\"rounds\":%d,\"error\":%d,\"broke\":%d", rounds, -e, broke);
    close(s);
    munmap(m, 1 << 20);
    close(fd);
    return row_end(broke);
}

int main(int argc, char **argv)
{
    int i;
    const char *kind = "";

    if (argc < 3) {
        fprintf(stderr, "usage: bridge_pool_client PATH main|basic|hot|refuse KIND|memfd VARIANT [--dir D] [--size N] [--hold-ms MS] [--idle-ms MS]\n");
        return 2;
    }
    opt_path = argv[1];
    i = 3;
    if (!strcmp(argv[2], "refuse") || !strcmp(argv[2], "memfd")) {
        if (argc < 4)
            return 2;
        kind = argv[3];
        i = 4;
    }
    for (; i < argc; i++) {
        if (!strcmp(argv[i], "--dir") && i + 1 < argc) opt_dir = argv[++i];
        else if (!strcmp(argv[i], "--size") && i + 1 < argc) opt_size = atoll(argv[++i]);
        else if (!strcmp(argv[i], "--hold-ms") && i + 1 < argc) opt_hold_ms = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--tmpfs")) opt_tmpfs = 1;
        else if (!strcmp(argv[i], "--idle-ms") && i + 1 < argc) opt_idle_ms = atoi(argv[++i]);
        else return 2;
    }
    if (opt_tmpfs) {                    /* D must be a tmpfs: mount one unless it already is */
        struct statfs sf;

        (void)mkdir(opt_dir, 0777);
        if (statfs(opt_dir, &sf) != 0 || sf.f_type != 0x01021994)
            (void)mount("tmpfs", opt_dir, "tmpfs", 0, "size=64m");
    }
    signal(SIGPIPE, SIG_IGN);
    if (!strcmp(argv[2], "main"))
        return mode_main();
    if (!strcmp(argv[2], "basic"))
        return mode_basic();
    if (!strcmp(argv[2], "hot"))
        return mode_hot();
    if (!strcmp(argv[2], "refuse"))
        return mode_refuse(kind);
    if (!strcmp(argv[2], "memfd"))
        return mode_memfd(kind);
    return 2;
}
