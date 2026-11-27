/*
 * bridge_shm_client.c - guest client of fixtures/bridge_shm_peer.c: receives a FreeBSD shared-memory object as a Linux file descriptor over the
 * socket bridge, maps it, and proves the sharing (see the protocol in bridge_shm_peer.c).  Portable POSIX; static Linux binary in the guest.
 *
 *   bridge_shm_client PATH [revoke | null]
 *
 * `null` (server runs --null): the server's descriptor is /dev/null (wl_keyboard.keymap NO_KEYMAP); the bridge must deliver an inert /dev/null of the guest's own
 * (null_dev: character device 1:3, null_write, null_read = end of file) and keep the connection (alive).
 *
 * Checks (each a JSON field): fd arrives (fd), fstat size (size_ok), shared mapping fill (fill_ok), private read-only mapping (private_ok), pread through the
 * file (pread_ok), PROT_EXEC refused (exec_refused) and mprotect(+X) refused (mprotect_x_refused), server -> client coherence (coherent_s2c), client -> server
 * coherence (coherent_c2s, rw objects), read-only objects cannot be mapped writable (ro_write_refused), and with `revoke` (server runs --die-after-ok) the
 * mapping raises SIGBUS after the server disconnects (sigbus).
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <setjmp.h>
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

static sigjmp_buf jb;
static volatile sig_atomic_t in_probe;
static void on_bus(int s) { (void)s; if (in_probe) siglongjmp(jb, 1); _exit(99); }

static unsigned char pat(uint32_t seed, uint64_t i) { return (unsigned char)(((i + seed) * 0x9e3779b97f4a7c15ull) >> 53); }

static int line(int s, char *b, size_t cap, int *fd_out)
{
    size_t n = 0;

    while (n + 1 < cap) {
        struct pollfd p = { s, POLLIN, 0 };
        char c, cb[CMSG_SPACE(sizeof(int) * 4)];
        struct iovec v = { &c, 1 };
        struct msghdr mh;
        ssize_t r;
        struct cmsghdr *cm;

        if (poll(&p, 1, 10000) <= 0)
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

static int check_fill(const unsigned char *m, size_t size, uint32_t seed)
{
    size_t i;

    for (i = 0; i < size; i++)
        if (m[i] != pat(seed, i))
            return 0;
    return 1;
}

static int null_mode(int s)
{
    char l[128];
    int fd = -1, is_null = 0, wr = 0, rd = 0, alive = 0;
    struct stat st, ref;

    if (line(s, l, sizeof(l), &fd) >= 0 && strcmp(l, "NULL1") == 0 && fd >= 0) {
        char b;

        is_null = fstat(fd, &st) == 0 && stat("/dev/null", &ref) == 0 && S_ISCHR(st.st_mode) && st.st_rdev == ref.st_rdev;
        wr = write(fd, "x", 1) == 1;
        rd = read(fd, &b, 1) == 0;
    }
    alive = line(s, l, sizeof(l), NULL) >= 0 && strcmp(l, "ALIVE") == 0;
    (void)!write(s, "BYE\n", 4);
    printf("{\"fixture\":\"bridge_shm_client\",\"mode\":\"null\",\"ok\":%s,\"fd\":%d,\"is_null\":%d,\"write_ok\":%d,\"read_eof\":%d,\"alive\":%d}\n",
           fd >= 0 && is_null && wr && rd && alive ? "true" : "false", fd, is_null, wr, rd, alive);
    return 0;
}

int main(int argc, char **argv)
{
    struct sockaddr_un un;
    char l[160], rw[8];
    int s = socket(AF_UNIX, SOCK_STREAM, 0), fd = -1, ro, revoke = argc > 2 && !strcmp(argv[2], "revoke");
    unsigned long long size = 0;
    unsigned seed = 0;
    unsigned char *m = MAP_FAILED, *pm;
    struct stat st;
    volatile int pread_errno = 0, pread_n = 0, ok_fd = 0, size_ok = 0, fill_ok = 0, private_ok = 0, pread_ok = 0, exec_refused = 0, mprotect_x_refused = 0, coherent_s2c = 0, coherent_c2s = 0, import_grow_refused = 0;
    volatile int ro_write_refused = -1, sigbus = -1, ok_reply = 0;
    int i;

    if (argc < 2)
        return 2;
    signal(SIGPIPE, SIG_IGN);
    {
        struct sigaction sa;

        memset(&sa, 0, sizeof(sa));
        sa.sa_handler = on_bus;
        sigaction(SIGBUS, &sa, NULL);
    }
    memset(&un, 0, sizeof(un));
    un.sun_family = AF_UNIX;
    strncpy(un.sun_path, argv[1], sizeof(un.sun_path) - 1);
    if (connect(s, (struct sockaddr *)&un, sizeof(un)) != 0) {
        printf("{\"fixture\":\"bridge_shm_client\",\"ok\":false,\"stage\":\"connect\",\"errno\":%d}\n", errno);
        return 1;
    }
    if (argc > 2 && !strcmp(argv[2], "null"))
        return null_mode(s);
    if (line(s, l, sizeof(l), &fd) < 0 || sscanf(l, "SHM1 %llu %u %7s", &size, &seed, rw) != 3 || fd < 0) {
        printf("{\"fixture\":\"bridge_shm_client\",\"ok\":false,\"stage\":\"header\",\"fd\":%d,\"errno\":%d}\n", fd, errno);
        return 1;
    }
    ok_fd = 1;
    ro = !strcmp(rw, "ro");
    size_ok = fstat(fd, &st) == 0 && (unsigned long long)st.st_size >= size;
    m = mmap(NULL, size, PROT_READ | (ro ? 0 : PROT_WRITE), MAP_SHARED, fd, 0);
    if (m != MAP_FAILED) {
        fill_ok = check_fill(m, size, seed);
        pm = mmap(NULL, size, PROT_READ, MAP_PRIVATE, fd, 0);
        private_ok = pm != MAP_FAILED && check_fill(pm, size, seed);
        if (pm != MAP_FAILED)
            munmap(pm, size);
        {
            unsigned char b[64];

            ssize_t pn = pread(fd, b, sizeof(b), 0);

            pread_errno = pn < 0 ? errno : 0;
            pread_n = (int)pn;
            pread_ok = pn == (ssize_t)sizeof(b) && check_fill(b, sizeof(b), seed);
        }
        {   /* data only: never executable */
            void *x = mmap(NULL, size, PROT_READ | PROT_EXEC, MAP_SHARED, fd, 0);

            exec_refused = x == MAP_FAILED;
            if (x != MAP_FAILED)
                munmap(x, size);
            exec_refused = exec_refused && mprotect(m, size, PROT_READ | PROT_EXEC) != 0;
            mprotect_x_refused = exec_refused;
        }
        {   /* a window import is fixed-size: mremap() cannot grow it (a memfd's mapping can: bridge_memfd_client) */
            void *g = mremap(m, size, size * 2, MREMAP_MAYMOVE);

            import_grow_refused = g == MAP_FAILED && errno == EFAULT;
            if (g != MAP_FAILED)
                m = g;
        }
        if (ro) {
            void *w = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);

            ro_write_refused = w == MAP_FAILED;
            if (w != MAP_FAILED)
                munmap(w, size);
        }
    }
    (void)!write(s, "ACK1\n", 5);
    if (line(s, l, sizeof(l), NULL) < 0 || strcmp(l, "UPD1") != 0)
        goto report;
    for (i = 0; i < 2000 && m != MAP_FAILED && !coherent_s2c; i++) {      /* the server's store must show up in OUR mapping, no syscall in between */
        coherent_s2c = check_fill(m, size, seed + 1);
        if (!coherent_s2c)
            usleep(1000);
    }
    if (!ro && m != MAP_FAILED) {
        size_t k;

        for (k = 0; k < size; k++)
            m[k] = pat(seed + 2, k);
        (void)!write(s, "WROTE\n", 6);
        if (line(s, l, sizeof(l), NULL) >= 0 && strcmp(l, "OK") == 0) {
            coherent_c2s = 1;
            ok_reply = 1;
        }
    } else if (ro) {
        ok_reply = line(s, l, sizeof(l), NULL) >= 0 && strcmp(l, "OK") == 0;
    }
    if (revoke && m != MAP_FAILED) {
        /* the server closes right after OK: wait for the disconnect, then the mapping must be revoked (SIGBUS), not silently alive */
        struct pollfd p = { s, POLLIN, 0 };
        char b[8];
        int end = 0;

        for (i = 0; i < 50 && !end; i++) {
            if (poll(&p, 1, 100) > 0) {
                ssize_t r = recv(s, b, sizeof(b), 0);

                end = r <= 0;
            }
        }
        usleep(300000);                                  /* the Linux relay revokes when it sees the server go */
        sigbus = 0;
        in_probe = 1;
        if (sigsetjmp(jb, 1) == 0) {
            volatile unsigned char x = m[0];

            (void)x;
        } else {
            sigbus = 1;
        }
        in_probe = 0;
    }
    (void)!write(s, "BYE\n", 4);
report:
    printf("{\"fixture\":\"bridge_shm_client\",\"ok\":%s,\"fd\":%d,\"size\":%llu,\"ro\":%d,\"size_ok\":%d,\"fill_ok\":%d,\"private_ok\":%d,\"pread_ok\":%d,\"pread_n\":%d,\"pread_errno\":%d,"
        "\"import_grow_refused\":%d,\"exec_refused\":%d,\"mprotect_x_refused\":%d,\"coherent_s2c\":%d,\"coherent_c2s\":%d,\"ro_write_refused\":%d,\"sigbus\":%d,\"server_ok\":%d}\n",
        ok_fd && size_ok && fill_ok && private_ok && pread_ok && exec_refused && coherent_s2c && (ro ? ro_write_refused == 1 : coherent_c2s) &&
        (!revoke || sigbus == 1) && ok_reply ? "true" : "false",
        ok_fd, size, ro, size_ok, fill_ok, private_ok, pread_ok, pread_n, pread_errno, import_grow_refused, exec_refused, mprotect_x_refused, coherent_s2c, coherent_c2s, ro_write_refused, sigbus, ok_reply);
    return 0;
}
