/*
 * bridge_pool_peer.c - FreeBSD-side stand-in server for the regular-file pool right of the socket bridge.  A guest client (fixtures/bridge_pool_client.c) hands over a
 * REGULAR file (what stock Wine's wayland driver does for every wl_shm pool: an unlinked file it mmaps and keeps writing); the bridge gives this process a shadow
 * shared-memory object instead, refreshed from the guest's file before every later message.  This process maps the object read-only and proves what the bridge
 * promises: the pattern written before the descriptor was sent is there, and every later change the client made (through its writable mapping, with pwrite, by growing
 * the file) is visible by the time the message that follows the change is read.
 *
 *   bridge_pool_peer DIR NAME
 *
 * Line protocol, one connection at a time, any number of lines; the descriptor of POOL1 travels with the first byte of its line (read one byte at a time):
 *   C -> S  "POOL1 <size> <seed|N>\n" + fd   map `size` bytes of the object read-only; <seed>: check pat(seed, i) over all of it, N: do not look at the content
 *   S -> C  "POOLED <idx> <object size> <first bad offset or -1> <same>\n"   idx = slot of this pool; same = 1 + the slot holding the SAME object (st_ino, when the system
 *           numbers shm objects), 0 = a different object or unknown;  "ERR <why>\n"
 *   C -> S  "CHK <idx> <seed> <from> <len>\n"    the object is re-examined NOW: if it grew, the mapping is replaced by one of the new size; bytes [from, from+len) must be
 *                                                pat(seed, i) for the absolute index i
 *   S -> C  "OK <object size>\n" | "BAD <first bad offset>\n" | "SHORT <object size>\n" (the range lies beyond the object)
 *   C -> S  "CLOSE <idx>\n"  -> "OK\n"      unmap and close the slot
 *   C -> S  "EXEC <idx>\n"   -> "EXEC <errno>\n"   try to map the object read-execute (0 = it was mapped): reported, never judged here
 *   C -> S  "PING\n"         -> "PONG\n"
 *   C -> S  "QUIT\n"         end of the connection
 * One JSON row per connection when it ends (fixture bridge_pool_peer, event "served"): pools / chk / bad counts and how it ended (quit, eof, timeout).  SIGTERM unlinks the
 * socket and exits 0.  FreeBSD 11.0 / 11.4 / 14.4 (and any POSIX system: the object is whatever descriptor arrives).
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <stdarg.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/un.h>
#include <unistd.h>

#define MAXP 40
#define IDLE_MS 60000

struct pool {
    int fd;
    unsigned char *m;
    size_t msz;
    unsigned long long ino;
    int used;
};

static volatile sig_atomic_t stop;
static void on_term(int s) { (void)s; stop = 1; }

static unsigned char pat(uint32_t seed, uint64_t i) { return (unsigned char)(((i + seed) * 0x9e3779b97f4a7c15ull) >> 53); }

/* One line, byte by byte so that a descriptor arrives with the byte it was sent with.  Returns the length, -1 on end of stream, -2 on idle timeout. */
static int read_line(int s, char *b, size_t cap, int *fd_out)
{
    size_t n = 0;

    while (n + 1 < cap) {
        struct pollfd p = { s, POLLIN, 0 };
        char c, cb[CMSG_SPACE(sizeof(int) * 4)];
        struct iovec v = { &c, 1 };
        struct msghdr mh;
        struct cmsghdr *cm;
        ssize_t r;
        int pr = poll(&p, 1, IDLE_MS);

        if (pr == 0)
            return -2;
        if (pr < 0) {
            if (errno == EINTR && !stop)
                continue;
            return -1;
        }
        memset(&mh, 0, sizeof(mh));
        mh.msg_iov = &v;
        mh.msg_iovlen = 1;
        mh.msg_control = cb;
        mh.msg_controllen = sizeof(cb);
        r = recvmsg(s, &mh, 0);
        if (r < 0 && errno == EINTR)
            continue;
        if (r <= 0)
            return -1;
        for (cm = CMSG_FIRSTHDR(&mh); cm; cm = CMSG_NXTHDR(&mh, cm)) {
            if (cm->cmsg_level == SOL_SOCKET && cm->cmsg_type == SCM_RIGHTS) {
                int k, nfd = (int)((cm->cmsg_len - CMSG_LEN(0)) / sizeof(int));

                for (k = 0; k < nfd; k++) {
                    int f;

                    memcpy(&f, CMSG_DATA(cm) + k * sizeof(int), sizeof(int));
                    if (fd_out && *fd_out < 0)
                        *fd_out = f;
                    else
                        close(f);
                }
            }
        }
        if (c == '\n')
            break;
        b[n++] = c;
    }
    b[n] = 0;
    return (int)n;
}

static int reply(int c, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static int reply(int c, const char *fmt, ...)
{
    char out[160];
    va_list ap;
    int n;

    va_start(ap, fmt);
    n = vsnprintf(out, sizeof(out), fmt, ap);
    va_end(ap);
    return write(c, out, (size_t)n) == (ssize_t)n ? 0 : -1;
}

/* First offset in [from, from+len) that differs from pat(seed, i), or -1. */
static long long first_bad(const unsigned char *m, uint32_t seed, uint64_t from, uint64_t len)
{
    uint64_t i;

    for (i = from; i < from + len; i++)
        if (m[i] != pat(seed, i))
            return (long long)i;
    return -1;
}

static void pool_close(struct pool *p)
{
    if (!p->used)
        return;
    if (p->m && p->m != MAP_FAILED)
        munmap(p->m, p->msz);
    close(p->fd);
    memset(p, 0, sizeof(*p));
}

static void serve(int c, int *pools_out, int *chk_out, int *bad_out, const char **end_out)
{
    struct pool pools[MAXP];
    char line[200];
    int pools_n = 0, chk = 0, bad = 0, i;

    memset(pools, 0, sizeof(pools));
    *end_out = "eof";
    for (;;) {
        int fd = -1, n = read_line(c, line, sizeof(line), &fd);
        int consumed = 0;

        if (n < 0) {
            *end_out = n == -2 ? "timeout" : "eof";
            if (fd >= 0)
                close(fd);
            break;
        }
        if (!strncmp(line, "POOL1 ", 6)) {
            unsigned long long size = 0;
            char seed[32] = "";
            struct stat st;
            unsigned char *m;
            int idx, same = 0;
            long long bad_at = -1;

            if (sscanf(line, "POOL1 %llu %31s", &size, seed) != 2 || size == 0) {
                reply(c, "ERR parse\n");
            } else if (fd < 0) {
                reply(c, "ERR nofd\n");
            } else if (fstat(fd, &st) != 0) {
                reply(c, "ERR fstat %d\n", errno);
            } else if ((unsigned long long)st.st_size < size) {
                reply(c, "ERR small %lld\n", (long long)st.st_size);
            } else {
                for (idx = 0; idx < MAXP && pools[idx].used; idx++)
                    ;
                m = idx < MAXP ? mmap(NULL, size, PROT_READ, MAP_SHARED, fd, 0) : MAP_FAILED;
                if (m == MAP_FAILED) {
                    reply(c, "ERR mmap %d\n", errno);
                } else {
                    if (strcmp(seed, "N") != 0)
                        bad_at = first_bad(m, (uint32_t)strtoul(seed, NULL, 10), 0, size);
                    pools[idx].used = 1;
                    pools[idx].fd = fd;
                    pools[idx].m = m;
                    pools[idx].msz = size;
                    pools[idx].ino = (unsigned long long)st.st_ino;
                    for (i = 0; i < idx; i++)
                        if (pools[i].used && pools[i].ino != 0 && pools[i].ino == pools[idx].ino)
                            same = i + 1;
                    consumed = 1;
                    pools_n++;
                    if (bad_at >= 0)
                        bad++;
                    reply(c, "POOLED %d %lld %lld %d\n", idx, (long long)st.st_size, bad_at, same);
                }
            }
        } else if (!strncmp(line, "CHK ", 4)) {
            unsigned idx = 0;
            unsigned seed = 0;
            unsigned long long from = 0, len = 0;
            struct stat st;

            chk++;
            if (sscanf(line, "CHK %u %u %llu %llu", &idx, &seed, &from, &len) != 4 || idx >= MAXP || !pools[idx].used) {
                reply(c, "ERR chk\n");
            } else if (fstat(pools[idx].fd, &st) != 0) {
                reply(c, "ERR fstat %d\n", errno);
            } else {
                struct pool *p = &pools[idx];
                long long at;

                if ((size_t)st.st_size > p->msz) {      /* the object grew: map all of it, as a compositor would after wl_shm_pool.resize */
                    unsigned char *m = mmap(NULL, (size_t)st.st_size, PROT_READ, MAP_SHARED, p->fd, 0);

                    if (m != MAP_FAILED) {
                        munmap(p->m, p->msz);
                        p->m = m;
                        p->msz = (size_t)st.st_size;
                    }
                }
                if (from + len > p->msz) {
                    reply(c, "SHORT %lld\n", (long long)st.st_size);
                    bad++;
                } else if ((at = first_bad(p->m, seed, from, len)) >= 0) {
                    reply(c, "BAD %lld\n", at);
                    bad++;
                } else {
                    reply(c, "OK %lld\n", (long long)st.st_size);
                }
            }
        } else if (!strncmp(line, "CLOSE ", 6)) {
            unsigned idx = 0;

            if (sscanf(line, "CLOSE %u", &idx) == 1 && idx < MAXP && pools[idx].used) {
                pool_close(&pools[idx]);
                reply(c, "OK\n");
            } else {
                reply(c, "ERR close\n");
            }
        } else if (!strncmp(line, "EXEC ", 5)) {
            unsigned idx = 0;

            if (sscanf(line, "EXEC %u", &idx) == 1 && idx < MAXP && pools[idx].used) {
                void *x = mmap(NULL, pools[idx].msz, PROT_READ | PROT_EXEC, MAP_SHARED, pools[idx].fd, 0);
                int xe = x == MAP_FAILED ? errno : 0;

                if (x != MAP_FAILED)
                    munmap(x, pools[idx].msz);
                reply(c, "EXEC %d\n", xe);
            } else {
                reply(c, "ERR exec\n");
            }
        } else if (!strcmp(line, "PING")) {
            reply(c, "PONG\n");
        } else if (!strcmp(line, "QUIT")) {
            *end_out = "quit";
            break;
        } else {
            reply(c, "ERR cmd\n");
        }
        if (fd >= 0 && !consumed)
            close(fd);
    }
    for (i = 0; i < MAXP; i++)
        pool_close(&pools[i]);
    *pools_out = pools_n;
    *chk_out = chk;
    *bad_out = bad;
}

int main(int argc, char **argv)
{
    struct sockaddr_un un;
    char full[256];
    int lfd;

    if (argc != 3) {
        fprintf(stderr, "usage: bridge_pool_peer DIR NAME\n");
        return 2;
    }
    signal(SIGPIPE, SIG_IGN);
    signal(SIGTERM, on_term);
    signal(SIGINT, on_term);
    snprintf(full, sizeof(full), "%s/%s", argv[1], argv[2]);
    unlink(full);
    lfd = socket(AF_UNIX, SOCK_STREAM, 0);
    memset(&un, 0, sizeof(un));
    un.sun_family = AF_UNIX;
    if (strlen(full) >= sizeof(un.sun_path)) {
        fprintf(stderr, "path too long: %s\n", full);
        return 2;
    }
    memcpy(un.sun_path, full, strlen(full) + 1);
    if (bind(lfd, (struct sockaddr *)&un, sizeof(un)) != 0 || listen(lfd, 16) != 0) {
        perror(full);
        return 1;
    }
    chmod(full, 0666);
    printf("{\"fixture\":\"bridge_pool_peer\",\"event\":\"listening\",\"path\":\"%s\",\"pid\":%d}\n", full, (int)getpid());
    fflush(stdout);
    while (!stop) {
        struct pollfd p = { lfd, POLLIN, 0 };
        const char *end = "";
        int c, pools = 0, chk = 0, bad = 0;

        if (poll(&p, 1, 500) <= 0)
            continue;
        c = accept(lfd, NULL, NULL);
        if (c < 0)
            continue;
        serve(c, &pools, &chk, &bad, &end);
        printf("{\"fixture\":\"bridge_pool_peer\",\"event\":\"served\",\"pools\":%d,\"chk\":%d,\"bad\":%d,\"end\":\"%s\"}\n", pools, chk, bad, end);
        fflush(stdout);
        close(c);
    }
    close(lfd);
    unlink(full);
    return 0;
}
