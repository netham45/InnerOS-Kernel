/*
 * ps5_mem.h - the PS5 target's mem copy / move / set, x86-64, no libc, no SSE/AVX (the core is built -mno-sse; the compiler turns a plain C loop into a BYTE loop under -fno-builtin).
 *
 * Measured (host, Zen 3, L1-resident, tests/../build/ps5core-sclat/cpbench.c, mvbench2.c): `rep movsb` costs ~4.4-6.5 ns for ANY size up to ~64 bytes (microcode start-up) against ~1 ns for
 * overlapping scalar moves, and breaks even with an unrolled 8-byte loop at ~256 bytes; above that the fast-string instructions win.  A byte loop is 10x slower than `rep movs` on a frame-sized
 * copy (5.05 ms vs 0.58 ms for the PS5's 8 MiB scanout copy).  `std; rep movsb` (the old backward memmove) has no fast strings: 36-45 ns for 16-64 bytes, 3.5 us for 16 KiB, 16-30x the
 * backward 32-byte loop when the overlap distance is small.  So: <= 64 bytes overlapping scalar loads/stores (all loads before all stores: overlap-safe), <= 256 bytes a 32-byte unrolled loop,
 * above that `rep movsb` / `rep stosb`; memmove with dst above src and overlap copies backwards in 32-byte chunks.
 * Contract = libc's: lkl_mem_cpy requires non-overlapping ranges, lkl_mem_move any, lkl_mem_set any; all return dest.  Direction flag must be clear (it always is in this core).

 * PS5 only (core/target/ps5 is outside the FreeBSD tier interface inventory and the portable core never includes it): the portable host ops reach it through lkl_target_mem_*() when
 * LKL_TARGET_MEM_FAST is 1 (core/include/lkl_target.h); every other target keeps its own code unchanged.
 */
#ifndef PS5_MEM_H
#define PS5_MEM_H

typedef unsigned long long lkl_mem_q __attribute__((aligned(1), may_alias));
typedef unsigned int lkl_mem_d __attribute__((aligned(1), may_alias));
typedef unsigned short lkl_mem_w __attribute__((aligned(1), may_alias));

#define LKL_MEM_LOOP_MAX 256ul          /* above this the string instructions win (measured: loop 8.3 ns vs rep movsb 7.8 at 256 B, 14.7 vs 9.3 at 512) */

/* n <= 64, overlap-safe: every load happens before any store. */
static inline void
lkl_mem_copy_small(unsigned char *d, const unsigned char *s, unsigned long n)
{
    if (n >= 33) {
        const unsigned char *e = s + n - 32;
        unsigned char *de = d + n - 32;
        unsigned long long a0 = *(const lkl_mem_q *)s, a1 = *(const lkl_mem_q *)(s + 8), a2 = *(const lkl_mem_q *)(s + 16), a3 = *(const lkl_mem_q *)(s + 24);
        unsigned long long b0 = *(const lkl_mem_q *)e, b1 = *(const lkl_mem_q *)(e + 8), b2 = *(const lkl_mem_q *)(e + 16), b3 = *(const lkl_mem_q *)(e + 24);

        *(lkl_mem_q *)d = a0; *(lkl_mem_q *)(d + 8) = a1; *(lkl_mem_q *)(d + 16) = a2; *(lkl_mem_q *)(d + 24) = a3;
        *(lkl_mem_q *)de = b0; *(lkl_mem_q *)(de + 8) = b1; *(lkl_mem_q *)(de + 16) = b2; *(lkl_mem_q *)(de + 24) = b3;
    } else if (n >= 17) {
        unsigned long long a0 = *(const lkl_mem_q *)s, a1 = *(const lkl_mem_q *)(s + 8);
        unsigned long long b0 = *(const lkl_mem_q *)(s + n - 16), b1 = *(const lkl_mem_q *)(s + n - 8);

        *(lkl_mem_q *)d = a0; *(lkl_mem_q *)(d + 8) = a1;
        *(lkl_mem_q *)(d + n - 16) = b0; *(lkl_mem_q *)(d + n - 8) = b1;
    } else if (n >= 8) {
        unsigned long long a = *(const lkl_mem_q *)s, b = *(const lkl_mem_q *)(s + n - 8);

        *(lkl_mem_q *)d = a; *(lkl_mem_q *)(d + n - 8) = b;
    } else if (n >= 4) {
        unsigned int a = *(const lkl_mem_d *)s, b = *(const lkl_mem_d *)(s + n - 4);

        *(lkl_mem_d *)d = a; *(lkl_mem_d *)(d + n - 4) = b;
    } else if (n >= 2) {
        unsigned short a = *(const lkl_mem_w *)s, b = *(const lkl_mem_w *)(s + n - 2);

        *(lkl_mem_w *)d = a; *(lkl_mem_w *)(d + n - 2) = b;
    } else if (n == 1) {
        *d = *s;
    }
}

/* 32 bytes, loads before stores (overlap-safe for one chunk). */
static inline void
lkl_mem_copy32(unsigned char *d, const unsigned char *s)
{
    unsigned long long a0 = *(const lkl_mem_q *)s, a1 = *(const lkl_mem_q *)(s + 8), a2 = *(const lkl_mem_q *)(s + 16), a3 = *(const lkl_mem_q *)(s + 24);

    *(lkl_mem_q *)d = a0; *(lkl_mem_q *)(d + 8) = a1; *(lkl_mem_q *)(d + 16) = a2; *(lkl_mem_q *)(d + 24) = a3;
}

/* Forward copy; correct for non-overlapping ranges and for dst below src (every chunk is read before it is written and only lower addresses are stored to). */
static inline void
lkl_mem_copy_fwd(unsigned char *d, const unsigned char *s, unsigned long n)
{
    if (n <= 64) {
        lkl_mem_copy_small(d, s, n);
        return;
    }
    if (n > LKL_MEM_LOOP_MAX) {
        __asm__ __volatile__("rep movsb" : "+D"(d), "+S"(s), "+c"(n) : : "memory");     /* ERMS fast strings; n is 0 afterwards */
        return;
    }
    while (n > 32) {
        lkl_mem_copy32(d, s);
        d += 32; s += 32; n -= 32;
    }
    lkl_mem_copy_small(d, s, n);            /* the remaining 0..32 bytes, untouched by the stores above */
}

/* Backward copy for dst above src with overlap: descending 32-byte chunks, then the head. */
static inline void
lkl_mem_copy_bwd(unsigned char *d, const unsigned char *s, unsigned long n)
{
    while (n > 32) {
        n -= 32;
        lkl_mem_copy32(d + n, s + n);
    }
    lkl_mem_copy_small(d, s, n);
}

static inline void *
lkl_mem_cpy(void *dest, const void *src, unsigned long n)
{
    lkl_mem_copy_fwd((unsigned char *)dest, (const unsigned char *)src, n);
    return dest;
}

static inline void *
lkl_mem_move(void *dest, const void *src, unsigned long n)
{
    if ((unsigned long)dest - (unsigned long)src >= n)
        lkl_mem_copy_fwd((unsigned char *)dest, (const unsigned char *)src, n);
    else
        lkl_mem_copy_bwd((unsigned char *)dest, (const unsigned char *)src, n);
    return dest;
}

static inline void *
lkl_mem_set(void *s, int c, unsigned long n)
{
    unsigned char *p = s;
    const unsigned long long v = (unsigned long long)(unsigned char)c * 0x0101010101010101ull;

    if (n <= 64) {
        if (n >= 33) {
            unsigned char *e = p + n - 32;

            *(lkl_mem_q *)p = v; *(lkl_mem_q *)(p + 8) = v; *(lkl_mem_q *)(p + 16) = v; *(lkl_mem_q *)(p + 24) = v;
            *(lkl_mem_q *)e = v; *(lkl_mem_q *)(e + 8) = v; *(lkl_mem_q *)(e + 16) = v; *(lkl_mem_q *)(e + 24) = v;
        } else if (n >= 17) {
            *(lkl_mem_q *)p = v; *(lkl_mem_q *)(p + 8) = v;
            *(lkl_mem_q *)(p + n - 16) = v; *(lkl_mem_q *)(p + n - 8) = v;
        } else if (n >= 8) {
            *(lkl_mem_q *)p = v; *(lkl_mem_q *)(p + n - 8) = v;
        } else if (n >= 4) {
            *(lkl_mem_d *)p = (unsigned int)v; *(lkl_mem_d *)(p + n - 4) = (unsigned int)v;
        } else if (n >= 2) {
            *(lkl_mem_w *)p = (unsigned short)v; *(lkl_mem_w *)(p + n - 2) = (unsigned short)v;
        } else if (n == 1) {
            *p = (unsigned char)c;
        }
        return s;
    }
    {
        unsigned char *end = p + n;

        if (n > LKL_MEM_LOOP_MAX) {
            unsigned long cnt = n;

            __asm__ __volatile__("rep stosb" : "+D"(p), "+c"(cnt) : "a"((unsigned char)c) : "memory");
            return s;
        }
        while ((unsigned long)(end - p) > 32) {
            *(lkl_mem_q *)p = v; *(lkl_mem_q *)(p + 8) = v; *(lkl_mem_q *)(p + 16) = v; *(lkl_mem_q *)(p + 24) = v;
            p += 32;
        }
        /* the tail: the last 32 bytes (rewriting some already set: same value) */
        end -= 32;
        *(lkl_mem_q *)end = v; *(lkl_mem_q *)(end + 8) = v; *(lkl_mem_q *)(end + 16) = v; *(lkl_mem_q *)(end + 24) = v;
    }
    return s;
}

#endif /* PS5_MEM_H */
