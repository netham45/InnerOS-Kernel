/*
 * memfd_rounds.c - guest fixture (static x86-64) for the memfd wire-balance check: one round = memfd_create + ftruncate(SIZE) + mmap + touch every page (write) + read it back + munmap + close.
 * With an endpoint configured a guest memfd is a FreeBSD shm object and the pages the Linux task touches are wired by the core's window machinery; after the round the object is gone, so the FreeBSD
 * wired page count must return to where it was.  The controller samples v_wire_count between rounds (this program runs ONE round per invocation, so every round is a fresh process).
 *
 *   memfd_rounds [--size BYTES] [--chunks N] [--keep-ms M]       one round; --chunks N: N memfds of SIZE each, all live at once; --keep-ms: hold the mappings M ms before the unmap
 *
 * One JSON line: {"fixture":"memfd_rounds","ok":true,"memfds":N,"size":S,"pages_touched":P,"sum":X,"errno":E}; exit status 0 iff ok.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#ifndef MFD_CLOEXEC
#define MFD_CLOEXEC 1u
#endif

int main(int argc, char **argv)
{
    size_t size = 16u << 20;
    int chunks = 1, keep_ms = 0, i, ok = 1, err = 0;
    uint64_t sum = 0, pages = 0;
    int fd[64];
    uint8_t *map[64];

    for (i = 1; i < argc; i++) {
        if (i + 1 < argc && !strcmp(argv[i], "--size"))
            size = (size_t)strtoull(argv[++i], NULL, 0);
        else if (i + 1 < argc && !strcmp(argv[i], "--chunks"))
            chunks = atoi(argv[++i]);
        else if (i + 1 < argc && !strcmp(argv[i], "--keep-ms"))
            keep_ms = atoi(argv[++i]);
    }
    if (chunks < 1 || chunks > 64)
        chunks = 1;
    for (i = 0; i < chunks; i++) {
        size_t off;

        fd[i] = (int)syscall(SYS_memfd_create, "memfd_rounds", MFD_CLOEXEC);
        if (fd[i] < 0 || ftruncate(fd[i], (off_t)size) != 0) {
            err = errno; ok = 0; map[i] = NULL;
            continue;
        }
        map[i] = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd[i], 0);
        if (map[i] == MAP_FAILED) {
            err = errno; ok = 0; map[i] = NULL;
            continue;
        }
        for (off = 0; off < size; off += 4096) {
            map[i][off] = (uint8_t)(off >> 12) + (uint8_t)i;
            pages++;
        }
        for (off = 0; off < size; off += 4096)
            sum += map[i][off];
    }
    if (keep_ms > 0) {
        struct timespec ts = { keep_ms / 1000, (keep_ms % 1000) * 1000000L };

        nanosleep(&ts, NULL);
    }
    for (i = 0; i < chunks; i++) {
        if (map[i] != NULL)
            munmap(map[i], size);
        if (fd[i] >= 0)
            close(fd[i]);
    }
    printf("{\"fixture\":\"memfd_rounds\",\"ok\":%s,\"memfds\":%d,\"size\":%zu,\"pages_touched\":%llu,\"sum\":%llu,\"errno\":%d}\n", ok ? "true" : "false", chunks, size, (unsigned long long)pages,
           (unsigned long long)sum, err);
    return ok ? 0 : 1;
}
