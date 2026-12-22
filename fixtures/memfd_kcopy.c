/* SPDX-License-Identifier: GPL-2.0 */
/* Guest gate: kernel copies into/out of MAP_SHARED hostshm memfd window pages.
 * With a bridge socket argument (served by bridge_memfd_peer) the memfd is sent first: only a crossed memfd is a host object.
 * Build as a static x86-64 guest executable; one JSON line, exit 0 iff all
 * byte-exact checks and the concurrent shrink/copy complete without an error.
 * PUNCH_HOLE is optional on the FreeBSD object bridge (EOPNOTSUPP).
 */
#define _GNU_SOURCE
#include <errno.h>
#include <pthread.h>
#include <stdatomic.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <sys/un.h>
#include <unistd.h>
#include <linux/falloc.h>

#define SIZE (256u * 1024u)
#define TRANSFER (96u * 1024u)
static int checks, error;
static atomic_bool go, done;
static atomic_int thread_error, punch_unsupported;
static int memfd = -1, sender_fd;
static uint8_t *mapping;
static uint8_t pattern[TRANSFER];

static void fail(int e) { if (!error) error = e ? e : EIO; }
static int send_all(int fd, const uint8_t *p, size_t n)
{
    while (n) {
        ssize_t r = send(fd, p, n, 0);
        if (r <= 0) return -1;
        p += r; n -= (size_t)r;
    }
    return 0;
}
static int write_all(int fd, const uint8_t *p, size_t n)
{
    while (n) {
        ssize_t r = write(fd, p, n);
        if (r <= 0) return -1;
        p += r; n -= (size_t)r;
    }
    return 0;
}
static void check_bytes(size_t offset, size_t n, const uint8_t *expected)
{
    checks++;
    if (memcmp(mapping + offset, expected, n)) fail(EIO);
}
static void *send_thread(void *unused)
{
    size_t at;
    (void)unused;
    while (!atomic_load(&go)) ;
    for (at = 0; at < TRANSFER; at += 4096)
        if (send_all(sender_fd, pattern + at, 4096)) {
            atomic_store(&thread_error, errno ? errno : EIO);
            break;
        }
    return NULL;
}
static void *mutate_thread(void *unused)
{
    unsigned i;
    (void)unused;
    while (!atomic_load(&go)) ;
    for (i = 0; i < 64 && !atomic_load(&done); i++) {
        /* The active copy uses [0, 96K); shrinking only the tail keeps
         * concurrent guest loads defined while exercising the pin drain. */
        if (ftruncate(memfd, 192u * 1024u) || ftruncate(memfd, SIZE)) {
            atomic_store(&thread_error, errno ? errno : EIO);
            break;
        }
        if (fallocate(memfd, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE,
                      192u * 1024u, 64u * 1024u)) {
            if (errno == EOPNOTSUPP)
                atomic_store(&punch_unsupported, 1);
            else {
                atomic_store(&thread_error, errno ? errno : EIO);
                break;
            }
        }
    }
    return NULL;
}

static int peer_line(int s, const char *want)
{
    char l[32];
    size_t n = 0;

    while (n + 1 < sizeof(l) && read(s, l + n, 1) == 1 && l[n] != '\n') n++;
    l[n] = 0;
    return strcmp(l, want) ? -1 : 0;
}

/* Send the memfd to bridge_memfd_peer (scenario "keep"); the connection stays open until exit. */
static int cross_memfd(const char *path)
{
    struct sockaddr_un un = { .sun_family = AF_UNIX };
    char hdr[64], cb[CMSG_SPACE(sizeof(int))] = {0};
    struct iovec iov = { hdr, 0 };
    struct msghdr msg = {.msg_iov = &iov, .msg_iovlen = 1, .msg_control = cb, .msg_controllen = sizeof(cb)};
    struct cmsghdr *cm = CMSG_FIRSTHDR(&msg);
    int s = socket(AF_UNIX, SOCK_STREAM, 0);

    strncpy(un.sun_path, path, sizeof(un.sun_path) - 1);
    if (connect(s, (struct sockaddr *)&un, sizeof(un)) || peer_line(s, "READY")) return -1;
    iov.iov_len = (size_t)snprintf(hdr, sizeof(hdr), "MFD %u 0 keep\n", SIZE);
    cm->cmsg_level = SOL_SOCKET;
    cm->cmsg_type = SCM_RIGHTS;
    cm->cmsg_len = CMSG_LEN(sizeof(int));
    memcpy(CMSG_DATA(cm), &memfd, sizeof(int));
    return sendmsg(s, &msg, 0) == (ssize_t)iov.iov_len ? peer_line(s, "OK1") : -1;
}

int main(int argc, char **argv)
{
    int sv[2] = {-1, -1}, pipefd[2] = {-1, -1};
    pthread_t sender, mutator;
    bool sender_started = false, mutator_started = false;
    uint8_t small[64], out[64];
    size_t at;
    ssize_t n;

    for (at = 0; at < TRANSFER; at++) pattern[at] = (uint8_t)(at * 37u + 11u);
    memcpy(small, pattern + 313, sizeof(small));
    memfd = (int)syscall(SYS_memfd_create, "memfd_kcopy", 1u);
    if (memfd < 0 || ftruncate(memfd, SIZE)) { fail(errno); goto finish; }
    mapping = mmap(NULL, SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, memfd, 0);
    if (mapping == MAP_FAILED) { mapping = NULL; fail(errno); goto finish; }
    if (argc > 1 && cross_memfd(argv[1])) { fail(EPROTO); goto finish; }
    if (pipe(pipefd) || socketpair(AF_UNIX, SOCK_STREAM, 0, sv)) { fail(errno); goto finish; }

    /* First access faults in a completely untouched 64 KiB chunk. */
    if (write_all(pipefd[1], small, 32) || read(pipefd[0], mapping + 128, 32) != 32) { fail(errno); goto finish; }
    check_bytes(128, 32, small);
    /* A later read into an already-touched chunk. */
    if (write_all(pipefd[1], small, 32) || read(pipefd[0], mapping + 2048, 32) != 32) { fail(errno); goto finish; }
    check_bytes(2048, 32, small);
    if (send_all(sv[0], small, 24) || recv(sv[1], mapping + 4090, 24, MSG_WAITALL) != 24) { fail(errno); goto finish; }
    check_bytes(4090, 24, small); /* page boundary */
    if (send_all(sv[0], small, 32)) { fail(errno); goto finish; }
    {
        struct iovec iov = {mapping + 65530, 32};
        struct msghdr msg = {.msg_iov = &iov, .msg_iovlen = 1};
        if (recvmsg(sv[1], &msg, MSG_WAITALL) != 32) { fail(errno); goto finish; }
    }
    check_bytes(65530, 32, small); /* first touch of next 64 KiB chunk */
    if (write_all(pipefd[1], small, 32)) { fail(errno); goto finish; }
    {
        struct iovec iov[2] = {{mapping + 8190, 10}, {mapping + 16382, 22}};
        if (readv(pipefd[0], iov, 2) != 32) { fail(errno); goto finish; }
    }
    check_bytes(8190, 10, small);
    check_bytes(16382, 22, small + 10);
    if (write_all(pipefd[1], mapping + 65530, 32) || read(pipefd[0], out, 32) != 32) { fail(errno); goto finish; }
    checks++; if (memcmp(out, small, 32)) fail(EIO); /* write() FROM mapping */
    if (send_all(sv[0], mapping + 4090, 24) || recv(sv[1], out, 24, MSG_WAITALL) != 24) { fail(errno); goto finish; }
    checks++; if (memcmp(out, small, 24)) fail(EIO); /* send() FROM mapping */
    if (error) goto finish;

    sender_fd = sv[0];
    if (pthread_create(&sender, NULL, send_thread, NULL)) { fail(EAGAIN); goto finish; }
    sender_started = true;
    if (pthread_create(&mutator, NULL, mutate_thread, NULL)) { fail(EAGAIN); goto join; }
    mutator_started = true;
    atomic_store(&go, true);
    at = 0;
    while (at < TRANSFER) {
        struct iovec iov = {mapping + at, TRANSFER - at};
        struct msghdr msg = {.msg_iov = &iov, .msg_iovlen = 1};
        n = recvmsg(sv[1], &msg, 0);
        if (n <= 0) { fail(errno); break; }
        at += (size_t)n;
    }
    atomic_store(&done, true);
    if (at == TRANSFER) check_bytes(0, TRANSFER, pattern);
join:
    atomic_store(&go, true);
    if (sender_started) pthread_join(sender, NULL);
    atomic_store(&done, true);
    if (mutator_started) pthread_join(mutator, NULL);
    if (atomic_load(&thread_error)) fail(atomic_load(&thread_error));
finish:
    if (mapping) munmap(mapping, SIZE);
    if (memfd >= 0) close(memfd);
    if (sv[0] >= 0) close(sv[0]);
    if (sv[1] >= 0) close(sv[1]);
    if (pipefd[0] >= 0) close(pipefd[0]);
    if (pipefd[1] >= 0) close(pipefd[1]);
    printf("{\"fixture\":\"memfd_kcopy\",\"ok\":%s,\"checks\":%d,\"punch_unsupported\":%s,\"errno\":%d}\n",
           error ? "false" : "true", checks, atomic_load(&punch_unsupported) ? "true" : "false", error);
    return !!error;
}
