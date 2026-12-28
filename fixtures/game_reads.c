/* SPDX-License-Identifier: GPL-2.0 */
/*
 * game_reads.c - how fast does one thread get 256 KiB pieces of a game's files from the disk, and are they right (scripts/core-game-reads.py)?
 *
 * The reader is Borderlands 4's under Wine: it has a list of pieces, reads one into a free buffer, tells a server process that it is done (Wine's one request to wineserver) and goes on with the next.
 * Four helpers take the finished pieces in turn, compare every word with what was written, and give the buffer back.
 *
 *   game_reads make DISK MIB            an ext4 file system on DISK, with a file whose every word says where it is, and a small one for `safe`
 *   game_reads run ORDER PIECES FIRST BUFFERS  ORDER: next (each piece after the one before), apart (none), game (as in the game: 45 % of the pieces follow the one before);  one JSON line
 *   game_reads safe                     what a program may do with a buffer, a file and itself while a read is on its way
 *   game_reads crowd SECONDS MIB        eight threads that read and compare, beside MIB of other memory in use
 *   game_reads broken                   the disk fails at the end of the file: a program that uses what it read there gets SIGBUS, never wrong words
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <linux/futex.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/sysmacros.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define PIECE (256u << 10)
#define HELPERS 4u
#define BUFFERS 32u
#define DIRECTORY "/mnt/game"
#define DATA DIRECTORY "/data"
#define SMALL DIRECTORY "/small"
#define SMALL_BYTES (32u << 20)

static uint64_t now(void)
{
    struct timespec t;

    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000000u + (uint64_t)t.tv_nsec;
}
#define need(ok, what) need_at(!!(ok), what, __LINE__)
static void need_at(int ok, const char *what, int line)
{
    if (ok)
        return;
    printf("{\"fixture\":\"game_reads\",\"ok\":false,\"error\":\"%s\",\"line\":%d,\"errno\":%d}\n", what, line, errno);
    fflush(stdout);
    _exit(1);
}
static uint64_t word(uint64_t at) { return (at + 1) * 0x9e3779b97f4a7c15ull; }
static void fill(uint64_t *p, uint64_t at, size_t n)
{
    for (size_t i = 0; i < n / 8; i++)
        p[i] = word(at / 8 + i);
}
static int right(const uint64_t *p, uint64_t at, size_t n)
{
    for (size_t i = 0; i < n / 8; i++)
        if (p[i] != word(at / 8 + i))
            return 0;
    return 1;
}
static void forget(void)
{
    int fd = open("/proc/sys/vm/drop_caches", O_WRONLY);

    sync();
    need(fd >= 0 && write(fd, "1", 1) == 1, "drop_caches");
    close(fd);
}
static void *memory(size_t n)
{
    void *p = mmap(NULL, n, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);

    need(p != MAP_FAILED, "mmap");
    return p;
}

static void make_file(const char *path, uint64_t bytes)
{
    uint64_t *buf = memory(1 << 20);
    int fd = open(path, O_CREAT | O_WRONLY | O_TRUNC, 0644);

    need(fd >= 0 && fallocate(fd, 0, 0, (off_t)bytes) == 0, "create");
    for (uint64_t at = 0; at < bytes; at += 1 << 20) {
        fill(buf, at, 1 << 20);
        need(write(fd, buf, 1 << 20) == 1 << 20, "write");
    }
    need(fsync(fd) == 0 && close(fd) == 0 && munmap(buf, 1 << 20) == 0, "fsync");
}
static int make(char **argv)
{
    static const char node[] = "/mnt/game-disk";
    unsigned major, minor;
    char path[64];
    int status;
    FILE *f;
    pid_t pid;

    snprintf(path, sizeof(path), "/sys/block/%s/dev", strrchr(argv[0], '/') + 1);
    f = fopen(path, "r");
    unlink(node);
    need(f && fscanf(f, "%u:%u", &major, &minor) == 2 && mknod(node, S_IFBLK | 0600, makedev(major, minor)) == 0, "mknod");
    fclose(f);
    pid = fork();
    if (pid == 0) {
        execl("/usr/sbin/mke2fs", "mke2fs", "-q", "-t", "ext4", "-F", "-E", "lazy_itable_init=0,lazy_journal_init=0", node, NULL);
        execl("/sbin/mke2fs", "mke2fs", "-q", "-t", "ext4", "-F", node, NULL);
        _exit(127);
    }
    need(waitpid(pid, &status, 0) == pid && status == 0, "mke2fs");
    mkdir(DIRECTORY, 0755);
    need(mount(node, DIRECTORY, "ext4", 0, NULL) == 0, "mount");
    make_file(SMALL, SMALL_BYTES);
    make_file(DATA, (uint64_t)atoi(argv[1]) << 20);
    forget();
    printf("{\"fixture\":\"game_reads\",\"event\":\"make\",\"ok\":true}\n");
    return 0;
}

/* A counter threads wait on. */
struct count { uint32_t v; };
static void count_add(struct count *c)
{
    __atomic_fetch_add(&c->v, 1, __ATOMIC_SEQ_CST);
    syscall(SYS_futex, &c->v, FUTEX_WAKE_PRIVATE, 64, NULL, NULL, 0);
}
static void count_wait(struct count *c, uint32_t at_least)
{
    uint32_t v;

    while ((int32_t)((v = __atomic_load_n(&c->v, __ATOMIC_SEQ_CST)) - at_least) < 0)
        syscall(SYS_futex, &c->v, FUTEX_WAIT_PRIVATE, v, NULL, NULL, 0);
}

static struct count have, free_of[BUFFERS];
static unsigned pieces, buffers, first, *order;
static char *ring;
static uint64_t *asked, *returned, *usable;
static int data, ask_fd[2], reply_fd[2];

static void *reader(void *arg)
{
    char c = 0;

    for (unsigned i = 0; i < pieces; i++) {
        count_wait(&free_of[i % buffers], i / buffers);
        asked[i] = now();
        need(pread(data, ring + (size_t)(i % buffers) * PIECE, PIECE, (off_t)(first + order[i]) * PIECE) == PIECE, "pread");
        returned[i] = now();
        need(write(ask_fd[1], &c, 1) == 1 && read(reply_fd[0], &c, 1) == 1, "server");
        count_add(&have);
    }
    return arg;
}
static void *helper(void *arg)
{
    for (unsigned i = (unsigned)(uintptr_t)arg; i < pieces; i += HELPERS) {
        const uint64_t *p = (uint64_t *)(ring + (size_t)(i % buffers) * PIECE);

        count_wait(&have, i + 1);
        need(right(p, (uint64_t)(first + order[i]) * PIECE, PIECE), "the piece is not what was written");
        usable[i] = now();
        count_add(&free_of[i % buffers]);
    }
    return NULL;
}
static int cmp(const void *a, const void *b) { const uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b; return x < y ? -1 : x > y; }
static void row(const char *name, const uint64_t *from, const uint64_t *to)
{
    uint64_t *d = malloc(pieces * sizeof(*d)), sum = 0;

    for (unsigned i = 0; i < pieces; i++)
        sum += d[i] = to[i] - from[i];
    qsort(d, pieces, sizeof(*d), cmp);
    printf(",\"%s\":{\"mean_us\":%.0f,\"p50\":%.0f,\"p90\":%.0f,\"p99\":%.0f}", name, (double)sum / pieces / 1e3, (double)d[pieces / 2] / 1e3, (double)d[pieces * 9 / 10] / 1e3, (double)d[pieces * 99 / 100] / 1e3);
    free(d);
}
static int run(char **argv)
{
    const unsigned follow = !strcmp(argv[0], "next") ? 100 : !strcmp(argv[0], "apart") ? 0 : 45;
    pthread_t rd, hp[HELPERS];
    unsigned seed = 11, starts = 0, at = 0, *start, *length;
    uint64_t t;
    pid_t pid;

    pieces = (unsigned)atoi(argv[1]);
    first = (unsigned)atoi(argv[2]);
    buffers = (unsigned)atoi(argv[3]);
    need(pieces && buffers && buffers <= BUFFERS, "arguments");
    order = calloc(pieces, sizeof(*order));
    start = calloc(pieces, sizeof(*start));
    length = calloc(pieces, sizeof(*length));
    asked = calloc(pieces, 8);
    returned = calloc(pieces, 8);
    usable = calloc(pieces, 8);
    /* runs of pieces that follow each other, the runs shuffled */
    for (unsigned i = 0; i < pieces; i++) {
        if (i == 0 || (unsigned)rand_r(&seed) % 100 >= follow)
            start[starts++] = i;
        length[starts - 1]++;
    }
    for (unsigned i = starts - 1; i > 0; i--) {
        const unsigned j = (unsigned)rand_r(&seed) % (i + 1), s = start[i], n = length[i];

        start[i] = start[j]; length[i] = length[j];
        start[j] = s; length[j] = n;
    }
    for (unsigned i = 0; i < starts; i++)
        for (unsigned n = 0; n < length[i]; n++)
            order[at++] = start[i] + n;
    data = open(DATA, O_RDONLY);
    need(data >= 0, "open");
    ring = memory((size_t)buffers * PIECE);
    memset(ring, 1, (size_t)buffers * PIECE);
    need(pipe(ask_fd) == 0 && pipe(reply_fd) == 0, "pipe");
    pid = fork();
    if (pid == 0) {
        char c;

        close(ask_fd[1]);
        while (read(ask_fd[0], &c, 1) == 1 && write(reply_fd[1], &c, 1) == 1)
            ;
        _exit(0);
    }
    t = now();
    pthread_create(&rd, NULL, reader, NULL);
    for (unsigned i = 0; i < HELPERS; i++)
        pthread_create(&hp[i], NULL, helper, (void *)(uintptr_t)i);
    pthread_join(rd, NULL);
    for (unsigned i = 0; i < HELPERS; i++)
        pthread_join(hp[i], NULL);
    t = now() - t;
    close(ask_fd[1]);
    waitpid(pid, NULL, 0);
    printf("{\"fixture\":\"game_reads\",\"event\":\"run\",\"ok\":true,\"order\":\"%s\",\"mb_per_s\":%.0f", argv[0], (double)pieces * PIECE / 1e6 / ((double)t / 1e9));
    row("read_returns", asked, returned);
    row("piece_usable", asked, usable);
    printf("}\n");
    return 0;
}

/* Two reads: the second one follows the first at once, so it is on its way when this returns. */
static uint64_t *on_its_way(int fd, uint64_t at, size_t n)
{
    char *p = memory(PIECE + n);

    memset(p, 1, PIECE + n);
    forget();
    need(pread(fd, p, PIECE, 0) == PIECE, "pread");
    need(pread(fd, p + PIECE, n, (off_t)at) == (ssize_t)n, "pread");
    return (uint64_t *)(p + PIECE);
}
static int safe(void)
{
    const size_t n = 1 << 20;
    int fd = open(SMALL, O_RDONLY), rw, pipes[2], status;
    uint64_t *p, *q, a = 8 << 20, b = 12 << 20;
    char copy[4096] __attribute__((aligned(8)));
    pid_t pid;

    need(fd >= 0, "open");
    p = on_its_way(fd, a, n);                                       /* read by the program itself, last page first */
    need(right(p + (n - 4096) / 8, a + n - 4096, 4096) && right(p, a, n), "own look");
    p = on_its_way(fd, a + 512, n);                                 /* the file's pages are not the buffer's */
    need(right(p, a + 512, n), "own look, 512 bytes further");
    p = on_its_way(fd, a, n);                                       /* a child has a copy of its own */
    pid = fork();
    if (pid == 0) {
        need(right(p, a, n), "child");
        memset(p, 0, n);
        _exit(0);
    }
    need(waitpid(pid, &status, 0) == pid && status == 0 && right(p, a, n), "fork");
    p = on_its_way(fd, a, n);                                       /* moved, and half of it given back */
    q = mremap(p, n, 2 * n, MREMAP_MAYMOVE);
    need(q != MAP_FAILED && munmap((char *)q + n / 2, n / 2) == 0 && right(q, a, n / 2), "mremap");
    p = on_its_way(fd, a, n);                                       /* read-only, then written to */
    need(mprotect(p, n, PROT_READ) == 0 && right(p, a, n) && mprotect(p, n, PROT_READ | PROT_WRITE) == 0, "mprotect");
    memset(p, 2, n);
    need(p[5] == 0x0202020202020202ull, "write after mprotect");
    p = on_its_way(fd, a, n);                                       /* written to at once: the page has the file's words and the new one */
    p[100] = 7;
    need(p[100] == 7 && right(p, a, 800) && right(p + 101, a + 808, n - 808), "write into the buffer");
    p = on_its_way(fd, a, n);                                       /* thrown away */
    need(munmap(p, n) == 0, "munmap");
    p = on_its_way(fd, a, n);
    need(madvise(p, n, MADV_DONTNEED) == 0 && p[3] == 0, "MADV_DONTNEED");
    need(pipe(pipes) == 0, "pipe");                                 /* the kernel reads the buffer */
    p = on_its_way(fd, a, n);
    need(write(pipes[1], p + 8192 / 8, 4096) == 4096 && read(pipes[0], copy, 4096) == 4096 && right((uint64_t *)copy, a + 8192, 4096), "write() from the buffer");
    p = on_its_way(fd, a, n);                                       /* another read into the same place wins */
    need(pread(fd, p, n, (off_t)b) == (ssize_t)n && right(p, b, n), "read twice");
    /* Two places of the file change places while both are read: the buffers hold the old words. */
    p = on_its_way(fd, a, n);
    q = memory(n);
    need(pread(fd, q, n, (off_t)b) == (ssize_t)n, "pread");
    rw = open(SMALL, O_RDWR);
    need(rw >= 0 && pwrite(rw, q, n, (off_t)a) == (ssize_t)n && pwrite(rw, p, n, (off_t)b) == (ssize_t)n, "pwrite");
    need(right(p, a, n) && right(q, b, n), "buffers after the file changed");
    forget();
    need(pread(fd, q, n, (off_t)a) == (ssize_t)n && right(q, b, n) && pread(fd, q, n, (off_t)b) == (ssize_t)n && right(q, a, n), "file after the change");
    need(pwrite(rw, p, n, (off_t)a) == (ssize_t)n, "pwrite");
    fill(q, b, n);
    need(pwrite(rw, q, n, (off_t)b) == (ssize_t)n && close(rw) == 0, "pwrite");
    p = on_its_way(fd, a, n);                                       /* shorter while it is read */
    need(truncate(SMALL, 4 << 20) == 0 && right(p, a, n), "truncate");
    need(close(fd) == 0, "close");
    make_file(SMALL, SMALL_BYTES);
    fd = open(SMALL, O_RDONLY);
    need(fd >= 0, "open");
    pid = fork();                                                   /* a program that ends with a read on its way */
    if (pid == 0) {
        (void)on_its_way(fd, a, n);
        _exit(0);
    }
    need(waitpid(pid, &status, 0) == pid && status == 0, "exit");
    printf("{\"fixture\":\"game_reads\",\"event\":\"safe\",\"ok\":true}\n");
    return 0;
}

static int broken(void)
{
    const size_t n = 1 << 20;
    int fd = open(DATA, O_RDONLY), status;
    struct stat st;
    uint64_t *p, at;
    pid_t pid;

    need(fd >= 0 && fstat(fd, &st) == 0, "open");
    at = (uint64_t)st.st_size - 2 * n;
    pid = fork();
    if (pid == 0) {
        p = on_its_way(fd, at, n);
        _exit(right(p, at, n) ? 3 : 4);
    }
    need(waitpid(pid, &status, 0) == pid && WIFSIGNALED(status) && WTERMSIG(status) == SIGBUS, "no SIGBUS");
    p = memory(n);
    need(pread(fd, p, n, (off_t)at) == -1 && errno == EIO, "a read that waits returns the error");
    printf("{\"fixture\":\"game_reads\",\"event\":\"broken\",\"ok\":true}\n");
    return 0;
}

static volatile int stop;
static unsigned long crowd_reads;
static uint64_t crowd_bytes;
static void *crowd_reader(void *arg)
{
    unsigned seed = (unsigned)(uintptr_t)arg * 7919 + 1;
    char *buf = memory(8 << 20);

    while (!stop) {
        for (unsigned i = 0; i < 8; i++) {
            const size_t n = (size_t)(16 + (unsigned)rand_r(&seed) % 241) << 12;
            uint64_t at[8];
            size_t len[8];

            for (unsigned k = 0; k < 8; k++) {
                len[k] = k == i ? n : PIECE;
                at[k] = ((((uint64_t)(unsigned)rand_r(&seed) << 12) % (crowd_bytes - (2 << 20))) & ~4095ull) + (k & 1 ? 1024 : 0);
                need(pread(data, buf + ((size_t)k << 20), len[k], (off_t)at[k]) == (ssize_t)len[k], "pread");
            }
            for (unsigned k = 8; k-- > 0;)
                need(right((uint64_t *)(buf + ((size_t)k << 20)), at[k], len[k]), "crowd: not what was written");
            __atomic_fetch_add(&crowd_reads, 8, __ATOMIC_RELAXED);
        }
    }
    return NULL;
}
static int crowd(char **argv)
{
    const size_t other = (size_t)atoi(argv[1]) << 20;
    const uint64_t end = now() + (uint64_t)atoi(argv[0]) * 1000000000u;
    uint64_t *p = memory(other + 4096);
    pthread_t t[8];
    struct stat st;
    unsigned seed = 5;

    data = open(DATA, O_RDONLY);
    need(data >= 0 && fstat(data, &st) == 0, "open");
    crowd_bytes = (uint64_t)st.st_size;
    fill(p, 0, other);
    for (unsigned i = 0; i < 8; i++)
        pthread_create(&t[i], NULL, crowd_reader, (void *)(uintptr_t)i);
    while (now() < end)
        for (unsigned i = 0; i < 256; i++) {
            const size_t at = (((size_t)rand_r(&seed) << 12) % other) & ~4095ul;

            need(right(p + at / 8, at, 4096), "crowd: the other memory");
        }
    stop = 1;
    for (unsigned i = 0; i < 8; i++)
        pthread_join(t[i], NULL);
    printf("{\"fixture\":\"game_reads\",\"event\":\"crowd\",\"ok\":true,\"reads\":%lu}\n", crowd_reads);
    return 0;
}

int main(int argc, char **argv)
{
    setvbuf(stdout, NULL, _IOLBF, 0);
    if (argc == 4 && !strcmp(argv[1], "make"))
        return make(argv + 2);
    if (argc == 6 && !strcmp(argv[1], "run"))
        return run(argv + 2);
    if (argc == 2 && !strcmp(argv[1], "safe"))
        return safe();
    if (argc == 2 && !strcmp(argv[1], "broken"))
        return broken();
    if (argc == 4 && !strcmp(argv[1], "crowd"))
        return crowd(argv + 2);
    if (argc == 3 && !strcmp(argv[1], "early")) {                    /* 0: reads wait for the disk, as in the kernel before */
        int fd = open("/sys/module/kernel/parameters/read_early", O_WRONLY);

        need(fd >= 0 && write(fd, argv[2], 1) == 1, "read_early");
        printf("{\"fixture\":\"game_reads\",\"event\":\"early\",\"ok\":true}\n");
        return 0;
    }
    fprintf(stderr, "usage: see the top of game_reads.c\n");
    return 2;
}
