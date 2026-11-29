/*
 * ps5_mem.c - the PS5 target's memcpy / memset / memmove for the guest kernel's host ops (core/host/host_str.c reaches it when LKL_TARGET_MEM_FAST is 1), the scalar-move/rep-string dispatch of
 * ps5_mem.h, and the per-size-class call counters read by the profiler (LKL_TARGET_PROF_MEM).
 */
#include "host_internal.h"
#include "lkl_mem.h"
#include "lkl_target.h"
#include "ps5_mem.h"

static struct lkl_host_mem_stat mem_stat;

static inline void
mem_note(unsigned op, unsigned long n)
{
    unsigned b = n <= 8 ? 0 : n <= 16 ? 1 : n <= 32 ? 2 : n <= 64 ? 3 : n <= 128 ? 4 : n <= 256 ? 5 : n <= 512 ? 6 : n <= 1024 ? 7 : n <= 4096 ? 8 : n <= 16384 ? 9 : 10;

#ifdef LKL_SMP
    __atomic_fetch_add(&mem_stat.calls[op][b], 1, __ATOMIC_RELAXED);
    __atomic_fetch_add(&mem_stat.bytes[op], n, __ATOMIC_RELAXED);
#else
    mem_stat.calls[op][b]++;
    mem_stat.bytes[op] += n;
#endif
}

void
lkl_host_mem_stat_get(struct lkl_host_mem_stat *out)
{
    const unsigned long long *src = (const unsigned long long *)&mem_stat;
    unsigned long long *dst = (unsigned long long *)out;
    unsigned i;

    for (i = 0; i < sizeof(mem_stat) / sizeof(*dst); i++)
        dst[i] = __atomic_load_n(&src[i], __ATOMIC_RELAXED);
}

void *
lkl_target_mem_cpy(void *dest, const void *src, unsigned long n)
{
    if (LKL_TARGET_PROF_MEM)
        mem_note(0, n);
    return lkl_mem_cpy(dest, src, n);
}

void *
lkl_target_mem_set(void *s, int c, unsigned long n)
{
    if (LKL_TARGET_PROF_MEM)
        mem_note(1, n);
    return lkl_mem_set(s, c, n);
}

void *
lkl_target_mem_move(void *dest, const void *src, unsigned long n)
{
    if (LKL_TARGET_PROF_MEM)
        mem_note(2, n);
    return lkl_mem_move(dest, src, n);
}

void
lkl_target_mem_set_dev(void *s, int c, unsigned long n)
{
    (void)lkl_mem_set(s, c, n);
    __asm__ __volatile__("" : : "r"(s) : "memory");
}
