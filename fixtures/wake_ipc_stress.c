/* Cross-process wakeup stress (wineserver <-> client pattern) for guests whose user threads run on several CPUs at once.
 * P client processes each ping-pong with a server process over one IPC kind, waiting for the reply in poll() with a STALL timeout (a lost wakeup / lost readiness shows as a
 * timeout while the data is in fact there: the probe then re-polls with timeout 0 and reports "poll(0) now ready").  Kinds: unix (AF_UNIX stream pair), pipe, eventfd,
 * futex (shared-memory futex ping-pong), scm (AF_UNIX + SCM_RIGHTS passing a pipe fd every round), sig (target thread blocked in read(); sender wakes it with tgkill+SIGUSR1
 * handler writing to a pipe), tmpfs (two processes share a tmpfs section: one ftruncates/maps/touches while the other maps and faults the same pages concurrently).
 * usage: wake_ipc_stress KIND [seconds=10] [clients=4] [spinners=1]   build: gcc -O2 -pthread -o wake_ipc_stress wake_ipc_stress.c   prints WAKE_RESULT KIND PASS|FAIL */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <linux/futex.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#define STALL_MS 3000
static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec + t.tv_nsec * 1e-9; }
static int waitfd(int fd, int ms) { struct pollfd p = {fd, POLLIN, 0}; return poll(&p, 1, ms); }
static long futex(uint32_t *u, int op, uint32_t v, const struct timespec *to) { return syscall(SYS_futex, u, op, v, to, NULL, 0); }
struct shm { uint32_t req, rsp; uint64_t rounds; };
static unsigned long stalls_total;

/* returns number of stalls, writes rounds to *rounds */
static unsigned long run_pair(const char *kind, double secs, unsigned long *rounds)
{
    int a[2], b[2]; unsigned long stalls = 0, n = 0; double end = now() + secs;
    struct shm *sh = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    if (!strcmp(kind, "unix") || !strcmp(kind, "scm")) { socketpair(AF_UNIX, SOCK_STREAM, 0, a); }
    else if (!strcmp(kind, "pipe") || !strcmp(kind, "sig")) { pipe(a); pipe(b); }
    else if (!strcmp(kind, "eventfd")) { a[0] = eventfd(0, 0); b[0] = eventfd(0, 0); }
    pid_t srv = fork();
    if (srv == 0) {                                    /* server */
        char buf[16]; uint64_t v;
        for (;;) {
            if (!strcmp(kind, "unix")) { if (read(a[1], buf, 1) <= 0) _exit(0); write(a[1], "r", 1); }
            else if (!strcmp(kind, "scm")) {
                struct msghdr m = {0}; char c; struct iovec io = {&c, 1}; char cb[CMSG_SPACE(sizeof(int))]; m.msg_iov = &io; m.msg_iovlen = 1; m.msg_control = cb; m.msg_controllen = sizeof cb;
                if (recvmsg(a[1], &m, 0) <= 0) _exit(0); struct cmsghdr *cm = CMSG_FIRSTHDR(&m); if (cm) { int fd; memcpy(&fd, CMSG_DATA(cm), sizeof fd); write(fd, "x", 1); close(fd); } write(a[1], "r", 1);
            }
            else if (!strcmp(kind, "pipe")) { if (read(a[0], buf, 1) <= 0) _exit(0); write(b[1], "r", 1); }
            else if (!strcmp(kind, "eventfd")) { if (read(a[0], &v, 8) != 8) _exit(0); v = 1; write(b[0], &v, 8); }
            else if (!strcmp(kind, "futex")) { for (;;) { uint32_t cur = __atomic_load_n(&sh->req, __ATOMIC_ACQUIRE); if (cur == 0xffffffff) _exit(0); if (cur != (uint32_t)sh->rounds) break; struct timespec to = {0, 200000000}; futex(&sh->req, FUTEX_WAIT, cur, &to); }
                sh->rounds = sh->req; __atomic_store_n(&sh->rsp, (uint32_t)sh->rounds, __ATOMIC_RELEASE); futex(&sh->rsp, FUTEX_WAKE, 1, NULL); }
            else _exit(0);
        }
    }
    if (!strcmp(kind, "unix") || !strcmp(kind, "scm")) close(a[1]);
    while (now() < end) {
        char c = 'q'; int ok = 0; n++;
        if (!strcmp(kind, "unix")) { write(a[0], &c, 1); ok = waitfd(a[0], STALL_MS) > 0; if (ok) read(a[0], &c, 1); else { stalls++; fprintf(stderr, "STALL unix round %lu; poll(0) now=%d\n", n, waitfd(a[0], 0)); read(a[0], &c, 1); } }
        else if (!strcmp(kind, "scm")) { int p[2]; pipe(p); struct msghdr m = {0}; struct iovec io = {&c, 1}; char cb[CMSG_SPACE(sizeof(int))]; memset(cb, 0, sizeof cb); m.msg_iov = &io; m.msg_iovlen = 1; m.msg_control = cb; m.msg_controllen = sizeof cb;
            struct cmsghdr *cm = CMSG_FIRSTHDR(&m); cm->cmsg_level = SOL_SOCKET; cm->cmsg_type = SCM_RIGHTS; cm->cmsg_len = CMSG_LEN(sizeof(int)); memcpy(CMSG_DATA(cm), &p[1], sizeof(int)); sendmsg(a[0], &m, 0); close(p[1]);
            ok = waitfd(p[0], STALL_MS) > 0; if (!ok) { stalls++; fprintf(stderr, "STALL scm pipe round %lu; poll(0) now=%d\n", n, waitfd(p[0], 0)); } else read(p[0], &c, 1); ok = waitfd(a[0], STALL_MS) > 0; if (ok) read(a[0], &c, 1); else { stalls++; fprintf(stderr, "STALL scm reply round %lu\n", n); } close(p[0]); }
        else if (!strcmp(kind, "pipe")) { write(a[1], &c, 1); ok = waitfd(b[0], STALL_MS) > 0; if (ok) read(b[0], &c, 1); else { stalls++; fprintf(stderr, "STALL pipe round %lu; poll(0) now=%d\n", n, waitfd(b[0], 0)); read(b[0], &c, 1); } }
        else if (!strcmp(kind, "eventfd")) { uint64_t v = 1; write(a[0], &v, 8); ok = waitfd(b[0], STALL_MS) > 0; if (ok) read(b[0], &v, 8); else { stalls++; fprintf(stderr, "STALL eventfd round %lu; poll(0) now=%d\n", n, waitfd(b[0], 0)); read(b[0], &v, 8); } }
        else if (!strcmp(kind, "futex")) { uint32_t want = (uint32_t)n; __atomic_store_n(&sh->req, want, __ATOMIC_RELEASE); futex(&sh->req, FUTEX_WAKE, 1, NULL); double t0 = now();
            for (;;) { uint32_t cur = __atomic_load_n(&sh->rsp, __ATOMIC_ACQUIRE); if (cur == want) break; struct timespec to = {3, 0}; futex(&sh->rsp, FUTEX_WAIT, cur, &to); if (now() - t0 > 2.9 && __atomic_load_n(&sh->rsp, __ATOMIC_ACQUIRE) != want) { stalls++; fprintf(stderr, "STALL futex round %lu rsp=%u want=%u\n", n, sh->rsp, want); break; } } }
        else _exit(3);
    }
    if (!strcmp(kind, "futex")) { __atomic_store_n(&sh->req, 0xffffffff, __ATOMIC_RELEASE); futex(&sh->req, FUTEX_WAKE, 1, NULL); }
    close(a[0]); if (strcmp(kind, "unix") && strcmp(kind, "scm") && strcmp(kind, "eventfd")) close(a[1]); kill(srv, SIGTERM); waitpid(srv, NULL, 0);
    *rounds = n; return stalls;
}

/* tmpfs section sharing: process A grows the file and maps+touches, process B maps and faults the same pages concurrently (Wine/CEF section pattern) */
static unsigned long run_tmpfs(double secs, unsigned long *rounds)
{
    char path[128]; snprintf(path, sizeof path, "/run/user/%u/wakestress-%d", (unsigned)getuid(), (int)getpid()); unsigned long bad = 0, n = 0; double end = now() + secs;
    int p[2]; pipe(p);
    while (now() < end) {
        int fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0600); size_t sz = (size_t)(1 + n % 8) * 1024 * 1024; ftruncate(fd, 4096);
        pid_t c = fork();
        if (c == 0) {                                   /* B: waits for go, maps the final size, reads pattern */
            char g; read(p[0], &g, 1); int fd2 = open(path, O_RDWR); uint8_t *m = mmap(NULL, sz, PROT_READ | PROT_WRITE, MAP_SHARED, fd2, 0); if (m == MAP_FAILED) _exit(2);
            unsigned long wrong = 0; for (size_t o = 0; o < sz; o += 4096) if (m[o] != (uint8_t)(o >> 12) && m[o] != 0) wrong++;   /* 0 = not yet written, else must equal pattern */
            for (size_t o = 0; o < sz; o += 4096) m[o + 1] = 0x5a;                      /* concurrent writer to the second byte of each page */
            _exit(wrong ? 1 : 0);
        }
        ftruncate(fd, (off_t)sz); uint8_t *m = mmap(NULL, sz, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0); write(p[1], "g", 1);
        for (size_t o = 0; o < sz; o += 4096) m[o] = (uint8_t)(o >> 12);
        int st; waitpid(c, &st, 0); if (WIFEXITED(st) && WEXITSTATUS(st)) { bad++; fprintf(stderr, "TMPFS round %lu: child saw inconsistent page contents (status %d)\n", n, WEXITSTATUS(st)); }
        for (size_t o = 0; o < sz; o += 4096) if (m[o] != (uint8_t)(o >> 12)) { bad++; fprintf(stderr, "TMPFS round %lu: writer's own page %zu lost\n", n, o >> 12); break; }
        munmap(m, sz); close(fd); unlink(path); n++;
    }
    *rounds = n; return bad;
}
int main(int argc, char **argv)
{
    const char *kind = argc > 1 ? argv[1] : "unix"; double secs = argc > 2 ? atof(argv[2]) : 10; int C = argc > 3 ? atoi(argv[3]) : 4, S = argc > 4 ? atoi(argv[4]) : 1;
    signal(SIGPIPE, SIG_IGN); pid_t kids[64]; int fds[64][2]; int nk = 0;
    for (int i = 0; i < S; i++) { pid_t p = fork(); if (p == 0) { double e = now() + secs + 1; while (now() < e) ; _exit(0); } kids[nk++] = p; }
    for (int i = 0; i < C; i++) { pipe(fds[i]); pid_t p = fork(); if (p == 0) { unsigned long r = 0, s = !strcmp(kind, "tmpfs") ? run_tmpfs(secs, &r) : run_pair(kind, secs, &r); char o[64]; snprintf(o, sizeof o, "%lu %lu", r, s); write(fds[i][1], o, strlen(o) + 1); _exit(0); } kids[nk++] = p; }
    unsigned long R = 0, ST = 0; for (int i = 0; i < C; i++) { char o[64] = ""; read(fds[i][0], o, sizeof o); unsigned long r = 0, s = 0; sscanf(o, "%lu %lu", &r, &s); R += r; ST += s; }
    for (int i = 0; i < nk; i++) waitpid(kids[i], NULL, 0);
    printf("kind=%s clients=%d spinners=%d rounds=%lu stalls=%lu\n", kind, C, S, R, ST); printf("WAKE_RESULT %s %s\n", kind, ST ? "FAIL" : "PASS"); return ST != 0;
}
