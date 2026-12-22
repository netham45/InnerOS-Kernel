/*
 * bridge_memfd_peer.c - FreeBSD-side stand-in server for the memfd half of the socket bridge (phase B4).  The guest creates a memfd and sends it over the bridge;
 * the bridge exports the FreeBSD shared-memory object behind it, and this process maps that object itself and proves the sharing is real: the guest's stores
 * appear in our mapping and ours in the guest's, and a sparse guest memfd wires only the chunks it touched.
 *
 *   bridge_memfd_peer DIR NAME [--die-after-ok]
 *
 * Per connection (line protocol; the guest's descriptor travels with its first line):
 *   S -> C  "READY\n"                               (the wired-page count is sampled here)
 *   C -> S  "MFD <size> <seed> <fill|sparse|grow|survive|cross|keep>\n" + fd
 *   fill/survive: S checks pat(seed, i) over the first min(size, 16 MiB), stores pat(seed+1), "OK1\n"; C stores pat(seed+2), "WROTE\n"; S checks, "OK2\n" | "BAD n\n"
 *                 (survive: S closes right after OK2: the guest memfd must stay valid)
 *   sparse:       S checks three marker bytes at 4096, 5*64K+12288 and 100*64K+40960 of a (typically 1 GiB) object, "SPARSE <wired pages gained>\n"
 *   grow:         as fill for the original size ("OK1"); C grows the file and fills the new part with pat(seed+3); "GROWN <size>\n"; S remaps, checks, "OK2\n"
 *   keep:         "OK1\n" once mapped; the object stays mapped until C closes
 *   cross:        a memfd that was in use before it was sent: S checks pat(seed) over [0, 128K), "FARAWAY" at 768K+100 and zeros at 600K, stores pat(seed+1) over
 *                 [4K, 8K), "OK1\n"; C stores pat(seed+2) over [8K, 12K) and writes pat(seed+3) over [12K, 16K), "WROTE\n"; S checks, "OK2\n" | "BAD n\n"
 * SIGTERM unlinks the socket and exits 0.  FreeBSD 11.x/14.x.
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
#include <sys/types.h>
#include <sys/un.h>
#include <unistd.h>
#ifdef __FreeBSD__
#include <sys/sysctl.h>
#endif

static volatile sig_atomic_t stop;
static void on_term(int s) { (void)s; stop = 1; }

static unsigned char pat(uint32_t seed, uint64_t i) { return (unsigned char)(((i + seed) * 0x9e3779b97f4a7c15ull) >> 53); }

static long wired_pages(void)
{
#ifdef __FreeBSD__
    unsigned int v = 0;
    size_t len = sizeof(v);

    if (sysctlbyname("vm.stats.vm.v_wire_count", &v, &len, NULL, 0) != 0)
        return -1;
    return (long)v;
#else
    return 0;
#endif
}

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

        if (poll(&p, 1, 15000) <= 0)
            return -1;
        memset(&mh, 0, sizeof(mh));
        mh.msg_iov = &v;
        mh.msg_iovlen = 1;
        mh.msg_control = cb;
        mh.msg_controllen = sizeof(cb);
        r = recvmsg(s, &mh, 0);
        if (r <= 0)
            return -1;
        for (cm = CMSG_FIRSTHDR(&mh); cm; cm = CMSG_NXTHDR(&mh, cm))
            if (cm->cmsg_level == SOL_SOCKET && cm->cmsg_type == SCM_RIGHTS && fd_out)
                memcpy(fd_out, CMSG_DATA(cm), sizeof(int));
        if (c == '\n')
            break;
        b[n++] = c;
    }
    b[n] = 0;
    return (int)n;
}

static int serve(int c, int die_after_ok, long *delta_out, char *scen_out)
{
    char line[160], scen[16] = "";
    unsigned long long size = 0;
    unsigned seed = 0;
    int fd = -1, rc = 1;
    unsigned char *m = MAP_FAILED;
    long w0;
    struct stat st;
    size_t fillsz;

    w0 = wired_pages();
    if (write(c, "READY\n", 6) != 6)
        return 1;
    if (read_line(c, line, sizeof(line), &fd) < 0 || sscanf(line, "MFD %llu %u %15s", &size, &seed, scen) != 3 || fd < 0)
        return 2;
    snprintf(scen_out, 16, "%s", scen);
    if (fstat(fd, &st) != 0 || (unsigned long long)st.st_size < size) {
        rc = 3;
        goto out;
    }
    m = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (m == MAP_FAILED) {
        rc = 4;
        goto out;
    }
    fillsz = size < (16u << 20) ? size : (16u << 20);
    if (!strcmp(scen, "keep")) {
        char d;

        if (write(c, "OK1\n", 4) != 4)
            goto out;
        while (read(c, &d, 1) > 0)
            ;
        rc = 0;
        goto out;
    }
    if (!strcmp(scen, "cross")) {
        size_t i;

        for (i = 0; i < (128u << 10); i++)
            if (m[i] != pat(seed, i)) {
                rc = 12;
                goto out;
            }
        if (memcmp(m + (768u << 10) + 100, "FARAWAY", 7) || m[600u << 10]) {
            rc = 13;
            goto out;
        }
        for (i = 4096; i < 8192; i++)
            m[i] = pat(seed + 1, i);
        if (write(c, "OK1\n", 4) != 4)
            goto out;
        if (read_line(c, line, sizeof(line), NULL) < 0 || strcmp(line, "WROTE") != 0) {
            rc = 14;
            goto out;
        }
        for (i = 0; i < (128u << 10); i++)
            if (m[i] != pat(i >= 8192 && i < 12288 ? seed + 2 : i >= 12288 && i < 16384 ? seed + 3 : i >= 4096 && i < 8192 ? seed + 1 : seed, i)) {
                rc = 15;
                (void)!write(c, "BAD 1\n", 6);
                goto out;
            }
        if (write(c, "OK2\n", 4) != 4)
            goto out;
        rc = 0;
        (void)read_line(c, line, sizeof(line), NULL);
        goto out;
    }
    if (!strcmp(scen, "sparse")) {
        size_t offs[3] = { 4096, 5 * 65536 + 12288, 100 * 65536 + 40960 };
        int k, good = 1;
        char out[64];

        for (k = 0; k < 3; k++)
            good &= m[offs[k]] == (unsigned char)(0x40 + k);
        *delta_out = wired_pages() - w0;
        snprintf(out, sizeof(out), "SPARSE %ld\n", *delta_out);
        if (!good) {
            rc = 5;
            goto out;
        }
        if (write(c, out, strlen(out)) != (ssize_t)strlen(out))
            goto out;
        rc = 0;
        (void)read_line(c, line, sizeof(line), NULL);
        goto out;
    }
    {
        size_t i;

        for (i = 0; i < fillsz; i++)
            if (m[i] != pat(seed, i)) {
                rc = 6;
                goto out;
            }
        for (i = 0; i < fillsz; i++)
            m[i] = pat(seed + 1, i);
    }
    if (write(c, "OK1\n", 4) != 4)
        goto out;
    if (!strcmp(scen, "grow")) {
        unsigned long long big;
        size_t i;

        if (read_line(c, line, sizeof(line), NULL) < 0 || sscanf(line, "GROWN %llu", &big) != 1 || fstat(fd, &st) != 0 || (unsigned long long)st.st_size < big) {
            rc = 7;
            goto out;
        }
        munmap(m, size);
        m = mmap(NULL, big, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        if (m == MAP_FAILED) {
            rc = 8;
            goto out;
        }
        for (i = size; i < big; i++)
            if (m[i] != pat(seed + 3, i)) {
                rc = 9;
                goto out;
            }
        if (write(c, "OK2\n", 4) != 4)
            goto out;
        rc = 0;
        size = big;
        goto out;
    }
    if (read_line(c, line, sizeof(line), NULL) < 0 || strcmp(line, "WROTE") != 0) {
        rc = 10;
        goto out;
    }
    {
        size_t i;

        for (i = 0; i < fillsz; i++)
            if (m[i] != pat(seed + 2, i)) {
                rc = 11;
                goto out;
            }
    }
    if (write(c, "OK2\n", 4) != 4)
        goto out;
    rc = 0;
    if (!die_after_ok && strcmp(scen, "survive") != 0)
        (void)read_line(c, line, sizeof(line), NULL);
out:
    if (m != MAP_FAILED)
        munmap(m, size);
    if (fd >= 0)
        close(fd);
    return rc;
}

int main(int argc, char **argv)
{
    struct sockaddr_un un;
    char full[256];
    int lfd, i, die = 0;

    if (argc < 3) {
        fprintf(stderr, "usage: bridge_memfd_peer DIR NAME [--die-after-ok]\n");
        return 2;
    }
    for (i = 3; i < argc; i++) {
        if (!strcmp(argv[i], "--die-after-ok")) die = 1;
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
    printf("{\"fixture\":\"bridge_memfd_peer\",\"event\":\"listening\",\"path\":\"%s\",\"pid\":%d}\n", full, (int)getpid());
    fflush(stdout);
    while (!stop) {
        struct pollfd p = { lfd, POLLIN, 0 };
        int c, r;
        long delta = 0;
        char scen[16] = "";

        if (poll(&p, 1, 500) <= 0)
            continue;
        c = accept(lfd, NULL, NULL);
        if (c < 0)
            continue;
        r = serve(c, die, &delta, scen);
        printf("{\"fixture\":\"bridge_memfd_peer\",\"event\":\"served\",\"scenario\":\"%s\",\"rc\":%d,\"wired_delta\":%ld}\n", scen, r, delta);
        fflush(stdout);
        close(c);
    }
    close(lfd);
    unlink(full);
    return 0;
}
