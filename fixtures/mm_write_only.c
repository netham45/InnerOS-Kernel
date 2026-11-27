/*
 * mm_write_only.c - a PROT_WRITE-only mapping must be usable (x86: write implies read in hardware, Linux maps such a page readable+writable).
 * Wine's wineserver64 hits this on its first run (found: Wine milestone W1, `wineboot --init`).  The core's native projection used to refuse a MAP
 * without READ (-EINVAL) and the kernel panicked ("LKL synchronous projection failed: -22"), taking the whole core DEAD: a user-controlled
 * state ended the core.  Expected: prints "mm_write_only: ok" and exits 0; every case below must complete.
 *
 *   gcc -O2 -o mm_write_only mm_write_only.c && ./mm_write_only
 */
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#define CHECK(c) do { if (!(c)) { fprintf(stderr, "mm_write_only: FAIL %s (line %d)\n", #c, __LINE__); return 1; } } while (0)

int main(void)
{
    size_t pg = (size_t)sysconf(_SC_PAGESIZE);
    volatile unsigned char *p;
    unsigned char *q;

    /* 1. anonymous write-only: the write fault installs the native mapping */
    p = mmap(NULL, 4 * pg, PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    CHECK(p != MAP_FAILED);
    p[0] = 1; p[pg] = 2; p[3 * pg + 17] = 3;
    CHECK(munmap((void *)p, 4 * pg) == 0);

    /* 2. read-write mapping, written, then mprotect to write-only and written again (the existing PTE is re-projected) */
    q = mmap(NULL, 2 * pg, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    CHECK(q != MAP_FAILED);
    memset(q, 0x5a, 2 * pg);
    CHECK(mprotect(q, 2 * pg, PROT_WRITE) == 0);
    q[1] = 7; q[pg + 1] = 8;
    CHECK(mprotect(q, 2 * pg, PROT_READ | PROT_WRITE) == 0);
    CHECK(q[1] == 7 && q[pg + 1] == 8 && q[2] == 0x5a);       /* contents survive the protection changes */
    CHECK(munmap(q, 2 * pg) == 0);

    /* 3. shared anonymous write-only */
    p = mmap(NULL, pg, PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    CHECK(p != MAP_FAILED);
    p[5] = 9;
    CHECK(munmap((void *)p, pg) == 0);

    puts("mm_write_only: ok");
    return 0;
}
