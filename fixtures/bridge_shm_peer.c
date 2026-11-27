/*
 * bridge_shm_peer.c - FreeBSD-side stand-in server for the shared-memory half of the socket bridge (phase (b)).  It hands every client a
 * FreeBSD shared-memory object (a descriptor in-protocol, like a Wayland keymap or a Venus blob) and checks the sharing is REAL: the client's
 * stores must appear in this process's own mapping and vice versa, with no copy in between.
 *
 *   bridge_shm_peer DIR NAME [--size BYTES] [--seed N]
 *
 * Per connection (line protocol, one SCM_RIGHTS descriptor on the first line):
 *   S -> C  "SHM1 <size> <seed> <rw|ro>\n" + fd          object filled with pat(seed, i)
 *   C -> S  "ACK1\n"                                      (client mapped it and verified the fill)
 *   S -> C  "UPD1\n"                                      S rewrote the object with pat(seed + 1, i)  (server -> client coherence)
 *   C -> S  "WROTE\n"                                     C stored pat(seed + 2, i) into its mapping  (client -> server coherence)
 *   S -> C  "OK\n" | "BAD <offset>\n"                    S verified its own mapping
 *   C -> S  "BYE\n" or EOF; with --die-after-ok the server closes the connection right after OK (the client then touches its mapping: SIGBUS expected)
 * Modes after the name: "ro" objects are handed over read-only (client must not be able to map them writable).  `--null`: per connection  S -> C "NULL1\n" + a
 * /dev/null descriptor (what wlroots sends in wl_keyboard.keymap NO_KEYMAP), then "ALIVE\n" (the connection was not reset); C -> S "BYE\n" or EOF.
 * SIGTERM unlinks the socket and exits 0.  Portable to FreeBSD 11.x/14.x (shm_open(SHM_ANON)); the Linux build only checks the protocol logic.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#ifndef SHM_ANON
#define SHM_ANON ((char *)1)
#endif

static volatile sig_atomic_t stop;
static void on_term(int s) { (void)s; stop = 1; }

static unsigned char pat(uint32_t seed, uint64_t i) { return (unsigned char)(((i + seed) * 0x9e3779b97f4a7c15ull) >> 53); }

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

        if (poll(&p, 1, 10000) <= 0)
            return -1;
        r = read(s, &c, 1);
        if (r <= 0)
            return -1;
        if (c == '\n')
            break;
        b[n++] = c;
    }
    b[n] = 0;
    return (int)n;
}

static void fill(unsigned char *m, size_t size, uint32_t seed)
{
    size_t i;

    for (i = 0; i < size; i++)
        m[i] = pat(seed, i);
}

static int serve_null(int c)
{
    char line[128];
    int nul = open("/dev/null", O_RDONLY), rc = 1;

    if (nul < 0)
        return 1;
    if (send_fd(c, "NULL1\n", 6, nul) == 0 && write(c, "ALIVE\n", 6) == 6) {
        rc = 0;
        (void)read_line(c, line, sizeof(line));          /* BYE or EOF */
    }
    close(nul);
    return rc;
}

static int serve(int c, size_t size, uint32_t seed, int ro, int die_after_ok)
{
    char line[128], hdr[96];
    int fd, mfd = -1, rc = 1;
    unsigned char *m;
    size_t i;

    fd = shm_open(SHM_ANON, O_RDWR, 0600);
    if (fd < 0 || ftruncate(fd, (off_t)size) != 0)
        return 1;
    m = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (m == MAP_FAILED)
        return 1;
    fill(m, size, seed);
    if (ro) {                                            /* a genuinely read-only descriptor: a named object reopened O_RDONLY */
        char name[64];

        snprintf(name, sizeof(name), "/lklbr-ro-%d", (int)getpid());
        mfd = shm_open(name, O_RDWR | O_CREAT | O_TRUNC, 0600);
        if (mfd < 0 || ftruncate(mfd, (off_t)size) != 0)
            return 1;
        {
            unsigned char *w = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, mfd, 0);

            if (w == MAP_FAILED)
                return 1;
            memcpy(w, m, size);
            munmap(m, size);
            m = w;                                      /* the server's later stores go to the object the client holds read-only */
        }
        close(mfd);
        mfd = shm_open(name, O_RDONLY, 0);
        shm_unlink(name);
        if (mfd < 0)
            return 1;
    }
    snprintf(hdr, sizeof(hdr), "SHM1 %zu %u %s\n", size, seed, ro ? "ro" : "rw");
    if (send_fd(c, hdr, strlen(hdr), ro ? mfd : fd) != 0)
        goto out;
    if (read_line(c, line, sizeof(line)) < 0 || strcmp(line, "ACK1") != 0)
        goto out;
    fill(m, size, seed + 1);
    if (write(c, "UPD1\n", 5) != 5)
        goto out;
    if (ro) {                                            /* nothing more to verify: the client cannot write */
        if (write(c, "OK\n", 3) != 3)
            goto out;
        rc = 0;
        if (die_after_ok)
            goto out;
        (void)read_line(c, line, sizeof(line));
        goto out;
    }
    if (read_line(c, line, sizeof(line)) < 0 || strcmp(line, "WROTE") != 0)
        goto out;
    for (i = 0; i < size; i++)
        if (m[i] != pat(seed + 2, i)) {
            snprintf(hdr, sizeof(hdr), "BAD %zu\n", i);
            (void)!write(c, hdr, strlen(hdr));
            goto out;
        }
    if (write(c, "OK\n", 3) != 3)
        goto out;
    rc = 0;
    if (!die_after_ok)
        (void)read_line(c, line, sizeof(line));          /* BYE or EOF */
out:
    munmap(m, size);
    close(fd);
    if (mfd >= 0)
        close(mfd);
    return rc;
}

int main(int argc, char **argv)
{
    struct sockaddr_un un;
    char full[256];
    size_t size = 1 << 20;
    uint32_t seed = 1;
    int lfd, i, ro = 0, die = 0, nul = 0;

    if (argc < 3) {
        fprintf(stderr, "usage: bridge_shm_peer DIR NAME [--size N] [--seed N] [ro] [--die-after-ok]\n");
        return 2;
    }
    for (i = 3; i < argc; i++) {
        if (!strcmp(argv[i], "--size") && i + 1 < argc) size = strtoull(argv[++i], NULL, 0);
        else if (!strcmp(argv[i], "--seed") && i + 1 < argc) seed = (uint32_t)strtoul(argv[++i], NULL, 0);
        else if (!strcmp(argv[i], "ro")) ro = 1;
        else if (!strcmp(argv[i], "--die-after-ok")) die = 1;
        else if (!strcmp(argv[i], "--null")) nul = 1;
        else return 2;
    }
    signal(SIGPIPE, SIG_IGN);
    signal(SIGTERM, on_term);
    signal(SIGINT, on_term);
    snprintf(full, sizeof(full), "%s/%s", argv[1], argv[2]);
    unlink(full);
    lfd = socket(AF_UNIX, SOCK_STREAM, 0);
    memset(&un, 0, sizeof(un));
    un.sun_family = AF_UNIX;
    strncpy(un.sun_path, full, sizeof(un.sun_path) - 1);
    if (bind(lfd, (struct sockaddr *)&un, sizeof(un)) != 0 || listen(lfd, 16) != 0) {
        perror(full);
        return 1;
    }
    chmod(full, 0666);
    printf("{\"fixture\":\"bridge_shm_peer\",\"event\":\"listening\",\"path\":\"%s\",\"pid\":%d}\n", full, (int)getpid());
    fflush(stdout);
    while (!stop) {
        struct pollfd p = { lfd, POLLIN, 0 };
        int c, r;

        if (poll(&p, 1, 500) <= 0)
            continue;
        c = accept(lfd, NULL, NULL);
        if (c < 0)
            continue;
        r = nul ? serve_null(c) : serve(c, size, seed++, ro, die);
        printf("{\"fixture\":\"bridge_shm_peer\",\"event\":\"served\",\"rc\":%d}\n", r);
        fflush(stdout);
        close(c);
    }
    close(lfd);
    unlink(full);
    return 0;
}
