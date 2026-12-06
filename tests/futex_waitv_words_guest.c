/* SPDX-License-Identifier: GPL-2.0 */
/* Build on kvmhost: cc -O2 -Wall -Wextra -Werror -o futex-waitv-words this-file.c */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <linux/futex.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#ifndef SYS_futex_waitv
#error "futex_waitv is required"
#endif

int main(int argc, char **argv)
{
    const char *probe = "/proc/lkl_futex_word_probe";
    _Atomic uint32_t *word;
    struct futex_waitv waiter;
    FILE *stream;
    int fd, control, waitv_matched = 0, legacy_matched = 0;
    int repeats = 16384, total = 0, recent = 0, ring = 0;
    char line[512];

    if (argc == 2 && strcmp(argv[1], "--ring") == 0) {
        ring = 1;
        repeats = 655360; /* 160 sample periods across both futex paths. */
    } else if (argc != 1) {
        fprintf(stderr, "usage: %s [--ring]\n", argv[0]);
        return 2;
    }

    fd = (int)syscall(SYS_memfd_create, "futex-waitv-words", 0);
    if (fd < 0 || ftruncate(fd, 4096) < 0) {
        perror("memfd_create/ftruncate");
        return 1;
    }
    word = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (word == MAP_FAILED) {
        perror("mmap shared memfd");
        return 1;
    }
    atomic_store_explicit(word, 1, memory_order_release);
    waiter = (struct futex_waitv) {
        .val = 0,
        .uaddr = (uintptr_t)word,
        .flags = FUTEX_32,
    };

    /* Optional diagnostic on LKL; absent on native Linux. We run more than
     * one sample period and verify a mismatching read via a real shared page. */
    control = open(probe, O_WRONLY);
    if (control >= 0) {
        if (write(control, "1", 1) != 1) {
            perror("arm futex word probe");
            return 1;
        }
        close(control);
    }
    for (int i = 0; i < repeats; i++) {
        if (syscall(SYS_futex_waitv, &waiter, 1, 0, NULL,
                    CLOCK_MONOTONIC) != -1 || errno != EAGAIN) {
            fprintf(stderr, "waitv mismatch at %d: errno=%d, word=%u\n",
                    i, errno, atomic_load(word));
            return 1;
        }
    }
    for (int i = 0; i < repeats; i++) {
        if (syscall(SYS_futex, word, FUTEX_WAIT, 0, NULL, NULL, 0) != -1 ||
            errno != EAGAIN) {
            fprintf(stderr, "legacy futex mismatch at %d: errno=%d, word=%u\n",
                    i, errno, atomic_load(word));
            return 1;
        }
    }
    if (control >= 0) {
        control = open(probe, O_WRONLY);
        if (control < 0 || write(control, "0", 1) != 1) {
            perror("stop futex word probe");
            return 1;
        }
        close(control);
        stream = fopen(probe, "r");
        if (!stream) {
            perror("read futex word probe");
            return 1;
        }
        while (fgets(line, sizeof(line), stream)) {
            char *pos;

            if (ring && (pos = strstr(line, " total=")))
                total = atoi(pos + strlen(" total="));
            if (ring && (pos = strstr(line, " sequence=")) &&
                atoi(pos + strlen(" sequence=")) >= 128)
                recent++;
            char pid[32];
            snprintf(pid, sizeof(pid), "pid=%ld ", (long)getpid());
            if (strstr(line, pid) &&
                strstr(line, "expected=00000000 observed=00000001 later=00000001") &&
                strstr(line, "later_error=0")) {
                if (strstr(line, "nr=449 "))
                    waitv_matched++;
                if (strstr(line, "nr=202 "))
                    legacy_matched++;
            }
        }
        fclose(stream);
        if (!waitv_matched || !legacy_matched) {
            fprintf(stderr, "missing atomic expected=0/read=1/later=1 records: waitv=%d legacy=%d\n",
                    waitv_matched, legacy_matched);
            return 1;
        }
        if (ring && (total <= 128 || !recent)) {
            fprintf(stderr, "probe ring did not retain recent samples: total=%d recent=%d\n",
                    total, recent);
            return 1;
        }
    }
    printf("futex_waitv mismatches=%d legacy_futex mismatches=%d matched_probe_samples=%d/%d%s\n",
           repeats, repeats, waitv_matched, legacy_matched,
           ring ? " ring verified" : "");
    munmap(word, 4096);
    close(fd);
    return 0;
}
