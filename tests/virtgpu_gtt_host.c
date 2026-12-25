/* Host-only test of the guest's GPU page allocator decisions (kernel/drivers/gpu/drm/virtio/virtgpu_gtt_policy.h): the limits at their edges (game heap, the
 * reserve for virgl contexts and pool chunks, small guests), waiting only when it helps, the piece cap, which device answers free pages and which keep them,
 * and how blocks become mem entries.
 * cc -std=gnu11 -Wall -Wextra -Werror tests/virtgpu_gtt_host.c -o virtgpu-gtt && ./virtgpu-gtt */
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <linux/virtio_gpu.h>

typedef uint32_t u32;
typedef uint64_t u64;
#define PAGE_SHIFT 12
#define PFN_PHYS(pfn) ((u64)(pfn) << PAGE_SHIFT)
#define cpu_to_le64(v) ((__le64)(v))
#define cpu_to_le32(v) ((__le32)(v))

#include "../kernel/drivers/gpu/drm/virtio/virtgpu_gtt_policy.h"

#define MiB (1ULL << 20)
#define GiB (1ULL << 30)
#define U (16 * 1024ULL)
#define R VGTT_RESERVE

#define AREAS (10 * 32 * MiB)	/* the screen buffers' CMA areas with a 3840x2160 display (virtgpu_contig.c), in a zone at least four times as large */

/* The core's movable zone (core/entry/boot.c): programs keep min(2560 MiB, T/2), at least 1 GiB; the GPU total is the rest less the screen buffers' areas. */
static u64 gpu_total(u64 t)
{
    u64 floor = t / 2 < 2560 * MiB ? t / 2 : 2560 * MiB;

    if (floor < GiB)
        floor = GiB;
    return t - floor - (t - floor >= 4 * AREAS ? AREAS : 0);
}

/* A probe: the limits, then the pool chunks the device wants. */
static void probe(struct vgtt_ledger *l, u64 t, unsigned chunks)
{
    vgtt_ledger_init(l, gpu_total(t));
    for (unsigned i = 0; i < chunks; i++)
        assert(vgtt_ledger_charge(l, VGTT_POOL, 64 * MiB));
}

/* The limits on the console's guest (Linux given 9736 MiB for a 10 GiB donation). */
static void test_console_limits(void)
{
    struct vgtt_ledger l;

    probe(&l, 9736 * MiB, 4);
    assert(R == 2464 * MiB && VGTT_DESKTOP_GL == 1472 * MiB);
    assert(l.gpu_total == 7176 * MiB - AREAS);
    assert(l.game_heap == 7176 * MiB - AREAS - R);

    /* a game up to exactly its heap, not one unit more, although the GPU total has room */
    assert(vgtt_ledger_charge(&l, VGTT_GAME, l.game_heap - U));
    assert(vgtt_ledger_charge(&l, VGTT_GAME, U));
    assert(!vgtt_ledger_charge(&l, VGTT_GAME, U));
    /* the desktop and the driver share the whole reserve (4 chunks given at probe), and nothing beyond the total */
    assert(vgtt_ledger_charge(&l, VGTT_DESKTOP, 1472 * MiB));
    assert(vgtt_ledger_charge(&l, VGTT_POOL, R - 1472 * MiB - 256 * MiB));
    assert(!vgtt_ledger_charge(&l, VGTT_DESKTOP, U));
    assert(!vgtt_ledger_charge(&l, VGTT_POOL, 64 * MiB));
    /* screen buffers in their own areas are not counted against any of it */
    assert(vgtt_ledger_charge(&l, VGTT_SCREENS, 32 * MiB));
    assert(!vgtt_ledger_charge(&l, VGTT_DESKTOP, U));
    vgtt_ledger_uncharge(&l, VGTT_SCREENS, 32 * MiB, 0);
    /* freeing returns exactly what was charged */
    vgtt_ledger_uncharge(&l, VGTT_GAME, U, 0);
    assert(vgtt_ledger_charge(&l, VGTT_POOL, U));
    assert(!vgtt_ledger_charge(&l, VGTT_GAME, U));
}

/* A game that fills its heap first leaves the desktop and the driver the whole reserve (the arena must still grow). */
static void test_game_first(void)
{
    struct vgtt_ledger l;

    probe(&l, 9736 * MiB, 0);
    assert(vgtt_ledger_charge(&l, VGTT_GAME, l.game_heap));
    assert(vgtt_ledger_charge(&l, VGTT_DESKTOP, 1472 * MiB));
    for (int i = 0; i < 15; i++)
        assert(vgtt_ledger_charge(&l, VGTT_POOL, 64 * MiB));
    assert(!vgtt_ledger_charge(&l, VGTT_POOL, 64 * MiB));
    assert(vgtt_ledger_charge(&l, VGTT_POOL, 32 * MiB));
    assert(l.used[VGTT_GAME] + l.used[VGTT_DESKTOP] + l.used[VGTT_POOL] == l.gpu_total);
}

/* The unused reserve is withheld from the game; virgl and pool chunks beyond the reserve take from the game's share. */
static void test_reserve_withheld(void)
{
    struct vgtt_ledger l;

    probe(&l, 9736 * MiB, 2);
    assert(vgtt_ledger_charge(&l, VGTT_DESKTOP, 3000 * MiB));
    /* game + max(virgl + pool, reserve) <= total: the game now gets total - 128 - 3000 */
    assert(vgtt_ledger_charge(&l, VGTT_GAME, l.gpu_total - 128 * MiB - 3000 * MiB));
    assert(!vgtt_ledger_charge(&l, VGTT_GAME, U));
    vgtt_ledger_uncharge(&l, VGTT_DESKTOP, 3000 * MiB, 0);
    /* back under the reserve: the game grows to its heap and never into the reserve */
    assert(vgtt_ledger_charge(&l, VGTT_GAME, l.game_heap - l.used[VGTT_GAME]));
    assert(!vgtt_ledger_charge(&l, VGTT_GAME, U));
    assert(l.used[VGTT_GAME] + R <= l.gpu_total);
    /* pool chunks beyond what the reserve has left come out of what the game holds back */
    assert(vgtt_ledger_charge(&l, VGTT_POOL, R - 128 * MiB));
    assert(!vgtt_ledger_charge(&l, VGTT_POOL, 64 * MiB));
}

/* A guest too small for the whole reserve splits its GPU total in half between the game and the reserve; the console's numbers stay. */
static void test_small_guest(void)
{
    struct vgtt_ledger l;

    probe(&l, 9736 * MiB, 0);
    assert(l.reserve == R && l.gl_vram == VGTT_DESKTOP_GL);

    probe(&l, 5488 * MiB, 1);						/* the test bed's guest */
    assert(l.gpu_total == 2928 * MiB - AREAS);
    assert(l.reserve == 1304 * MiB && l.game_heap == 1304 * MiB);
    assert(l.gl_vram == 779 * MiB);					/* the desktop's share of the smaller reserve */
    assert(vgtt_ledger_charge(&l, VGTT_GAME, 64 * MiB));
    assert(vgtt_ledger_charge(&l, VGTT_GAME, l.game_heap - 64 * MiB));
    assert(!vgtt_ledger_charge(&l, VGTT_GAME, U));
    assert(vgtt_ledger_charge(&l, VGTT_DESKTOP, l.reserve - 64 * MiB));
    assert(!vgtt_ledger_charge(&l, VGTT_DESKTOP, U));

    vgtt_ledger_init(&l, 2 * R);					/* the edge: exactly the whole reserve and as much again */
    assert(l.reserve == R && l.game_heap == R);
    vgtt_ledger_init(&l, 2 * R - 2 * U);
    assert(l.reserve == R - U && l.game_heap == R - U);
    vgtt_ledger_init(&l, 2 * R + 2 * U);
    assert(l.reserve == R && l.game_heap == R + 2 * U);

    probe(&l, 2 * GiB, 0);						/* the core keeps at least 1 GiB for programs */
    assert(l.gpu_total == GiB && l.reserve == GiB / 2 && l.game_heap == GiB / 2);
    vgtt_ledger_init(&l, 0);						/* no movable zone: nothing for anyone */
    assert(l.game_heap == 0 && !vgtt_ledger_fits(&l, VGTT_GAME, U) && !vgtt_ledger_fits(&l, VGTT_DESKTOP, U));
}

/* The desktop's stock follows the memory there is: whole on the console with 6.9 GiB of page cache, the least in a small guest with 480 MiB available. */
static void test_stock(void)
{
    assert(vgtt_stock_blocks(7 * GiB) == 128);
    assert(vgtt_stock_blocks(2 * GiB) == 128);
    assert(vgtt_stock_blocks(1 * GiB) == 64);
    assert(vgtt_stock_blocks(480 * MiB) == 32);
    assert(vgtt_stock_blocks(0) == 32);
}

/* Random charges and frees never break the limits: nothing promised twice, nothing without backing. */
static void test_random(void)
{
    struct vgtt_ledger l;

    srand(1);
    probe(&l, 9736 * MiB, 3);
    for (int i = 0; i < 200000; i++) {
        enum vgtt_class c = rand() % 3;
        u64 b = (u64)(rand() % 4096 + 1) * U * (rand() % 8 ? 1 : 64);

        if (rand() % 3 == 0) {
            if (l.used[c] >= b)
                vgtt_ledger_uncharge(&l, c, b, 0);
        } else {
            vgtt_ledger_charge(&l, c, b);
        }
        u64 game = l.used[VGTT_GAME], rest = l.used[VGTT_DESKTOP] + l.used[VGTT_POOL];

        assert(game + rest <= l.gpu_total);
        assert(game <= l.game_heap);
        assert(game + (rest > l.reserve ? rest : l.reserve) <= l.gpu_total);
    }
}

/* An allocation over the limit waits only when memory freed moments ago would make it fit: otherwise it fails at once. */
static void test_wait_only_if_it_helps(void)
{
    struct vgtt_ledger l;
    u64 young[VGTT_CLASSES] = { 0 };

    probe(&l, 9736 * MiB, 0);
    assert(vgtt_ledger_charge(&l, VGTT_GAME, l.game_heap));
    young[VGTT_GAME] = U;						/* a 16 KiB buffer pending its proof */
    assert(!vgtt_ledger_fits(&l, VGTT_GAME, 64 * MiB));
    assert(!vgtt_ledger_fits_less(&l, VGTT_GAME, 64 * MiB, young));	/* would not help: ENOMEM at once */
    young[VGTT_GAME] = 64 * MiB;					/* a 64 MiB buffer pending: worth waiting for */
    assert(vgtt_ledger_fits_less(&l, VGTT_GAME, 64 * MiB, young));
    young[VGTT_GAME] = 0;
    young[VGTT_DESKTOP] = 64 * MiB;				/* the desktop's frees never make room in the game heap */
    assert(!vgtt_ledger_fits_less(&l, VGTT_GAME, 64 * MiB, young));
}

static void test_piece_cap(void)
{
    struct vgtt_ledger l;

    probe(&l, 9736 * MiB, 0);
    assert(vgtt_ledger_pieces(&l, VGTT_GAME, VGTT_MAX_PIECES - VGTT_DESKTOP_PIECES));
    assert(!vgtt_ledger_pieces(&l, VGTT_GAME, 1));			/* the desktop's pieces stay */
    assert(vgtt_ledger_pieces(&l, VGTT_DESKTOP, VGTT_DESKTOP_PIECES));
    assert(!vgtt_ledger_pieces(&l, VGTT_POOL, 1));
    vgtt_ledger_uncharge(&l, VGTT_GAME, 0, 1);
    assert(vgtt_ledger_pieces(&l, VGTT_POOL, 1));
}

/* Which answers free the pages and which keep them until their proof: freeing pages the device may still reach corrupts Linux memory. */
static void test_answers(void)
{
    static const struct { u32 type; int err; bool keep; } cases[] = {
        { VIRTIO_GPU_RESP_OK_NODATA, 0, false },
        { VIRTIO_GPU_RESP_ERR_OUT_OF_MEMORY, -ENOMEM, false },
        { VIRTIO_GPU_RESP_ERR_INVALID_SCANOUT_ID, -EINVAL, false },
        { VIRTIO_GPU_RESP_ERR_INVALID_RESOURCE_ID, -EINVAL, false },
        { VIRTIO_GPU_RESP_ERR_INVALID_CONTEXT_ID, -EINVAL, false },
        { VIRTIO_GPU_RESP_ERR_INVALID_PARAMETER, -EINVAL, false },
        { VIRTIO_GPU_RESP_ERR_UNSPEC, -EIO, true },
        { 0x1234, -EIO, true },						/* anything unknown is uncertain */
        { VIRTIO_GPU_RESP_OK_DISPLAY_INFO, -EIO, true },		/* an OK of the wrong kind too */
    };

    for (unsigned i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        int err = vgtt_answer_errno(cases[i].type);

        assert(err == cases[i].err);
        if (err)
            assert(vgtt_failure_keeps_pages(err) == cases[i].keep);
    }
    assert(vgtt_failure_keeps_pages(-ETIMEDOUT));			/* no answer: never reuse */
    assert(!vgtt_failure_keeps_pages(-ENODEV));			/* never sent */
}

/* Runs are aligned to their size, a block splits and merges exactly, and an all-free block reports it. */
static void test_buddy(void)
{
    struct vgtt_buddy b;
    unsigned s[8], o;

    vgtt_buddy_init(&b);
    assert(vgtt_buddy_fit(&b, 0) == 7);
    /* 1.3 MiB + 32 + 16 KiB as its digits: 1 MiB, 256 KiB, 32 KiB, 16 KiB */
    s[0] = vgtt_buddy_take(&b, 6);
    s[1] = vgtt_buddy_take(&b, 4);
    s[2] = vgtt_buddy_take(&b, 1);
    s[3] = vgtt_buddy_take(&b, 0);
    assert(s[0] == 0 && s[1] == 64 && s[2] == 80 && s[3] == 82);
    assert(vgtt_buddy_fit(&b, 0) == 0 && vgtt_buddy_fit(&b, 4) == 5 && vgtt_buddy_fit(&b, 5) == 5 && vgtt_buddy_fit(&b, 6) == 8);
    assert(!vgtt_buddy_give(&b, s[1], 4));
    assert(!vgtt_buddy_give(&b, s[3], 0));
    assert(!vgtt_buddy_give(&b, s[0], 6));
    assert(vgtt_buddy_give(&b, s[2], 1));
    assert(vgtt_buddy_fit(&b, 0) == 7);
    /* a block of 128 single units, given back in a scrambled order */
    for (unsigned i = 0; i < 128; i++)
        assert(vgtt_buddy_take(&b, 0) == i);
    assert(vgtt_buddy_fit(&b, 0) == 8);
    for (unsigned i = 0; i < 128; i++)
        assert(vgtt_buddy_give(&b, (i * 37) & 127, 0) == (i == 127));
    for (o = 0; o < 7; o++) {
        unsigned r = vgtt_buddy_take(&b, o);
        assert(r % (1u << o) == 0);
    }
}

/*
 * R8: 16 devices each keep 32 MiB of random buffers (4 KiB .. 4 MiB, log-uniform) live and free a random one to make room, for a long time.  The driver's
 * choice is emulated (the lowest-addressed block with a free run of the smallest order that holds the piece, else a new block at the lowest free address).
 * Memory held beyond the live buffers (rounding and runs free inside shared blocks) stays under 5 % of live, and everything goes back at the end.
 */
#define R8_BLOCKS 4096
static struct { struct vgtt_buddy b; int used; } r8_blk[R8_BLOCKS];
static unsigned r8_top;		/* blocks ever used: the slots below it */

static unsigned r8_rand(unsigned *x)
{
    *x ^= *x << 13;
    *x ^= *x >> 17;
    *x ^= *x << 5;
    return *x;
}

static unsigned r8_take(unsigned o, unsigned *nblocks)
{
    unsigned best = R8_BLOCKS, bo = 8;

    for (unsigned i = 0; i < r8_top; i++)
        if (r8_blk[i].used) {
            unsigned f = vgtt_buddy_fit(&r8_blk[i].b, o);

            if (f < bo && f < 7) {
                bo = f;
                best = i;
            }
        }
    if (best == R8_BLOCKS) {
        for (best = 0; r8_blk[best].used; best++)
            ;
        assert(best < R8_BLOCKS);
        if (best == r8_top)
            r8_top++;
        vgtt_buddy_init(&r8_blk[best].b);
        r8_blk[best].used = 1;
        ++*nblocks;
    }
    return best * 128 + vgtt_buddy_take(&r8_blk[best].b, o);
}

static void r8_give(unsigned at, unsigned o, unsigned *nblocks)
{
    if (vgtt_buddy_give(&r8_blk[at / 128].b, at % 128, o)) {
        r8_blk[at / 128].used = 0;
        --*nblocks;
    }
}

static int cmp_unsigned(const void *a, const void *b)
{
    return (*(const unsigned *)a > *(const unsigned *)b) - (*(const unsigned *)a < *(const unsigned *)b);
}

struct r8_buf { u64 bytes, size; unsigned whole, nrun, run[7], order[7]; };

static void test_churn_r8(void)
{
    enum { DEVICES = 16, LIVE = 32 << 20, MAXLIVE = 512, STEPS = 120000 };
    static struct r8_buf live[DEVICES][MAXLIVE];
    unsigned n[DEVICES] = { 0 }, x = 12345, nblocks = 0, nsamples = 0, permille[STEPS / 1000];
    u64 held[DEVICES] = { 0 }, live_bytes = 0, whole = 0;

    for (int step = 0; step < STEPS; step++) {
        unsigned d = r8_rand(&x) % DEVICES;
        unsigned r = r8_rand(&x) % 10000;
        u64 bytes = ((4096ULL << r / 1000) * (1000 + r % 1000) / 1000) & ~4095ULL;	/* 4 KiB .. 4 MiB, nearly log-uniform */
        struct r8_buf *p;

        while (n[d] && (held[d] + bytes > LIVE || n[d] == MAXLIVE)) {
            unsigned i = r8_rand(&x) % n[d];

            p = &live[d][i];
            for (unsigned k = 0; k < p->nrun; k++)
                r8_give(p->run[k], p->order[k], &nblocks);
            whole -= p->whole;
            held[d] -= p->bytes;
            live_bytes -= p->bytes;
            live[d][i] = live[d][--n[d]];
        }
        p = &live[d][n[d]++];
        p->bytes = bytes;
        p->size = (bytes + U - 1) / U * U;				/* what the driver allocates for a blob */
        p->whole = p->size / (2 * MiB);
        p->nrun = 0;
        for (int o = 6, units = (p->size % (2 * MiB)) / U; o >= 0; o--)	/* the tail's binary digits, largest first */
            if (units & (1 << o)) {
                p->run[p->nrun] = r8_take(o, &nblocks);
                p->order[p->nrun++] = o;
            }
        whole += p->whole;
        held[d] += bytes;
        live_bytes += bytes;
        if (step > STEPS / 2 && step % 500 == 0) {
            u64 cost = (whole + nblocks) * 2 * MiB;

            permille[nsamples++] = (cost - live_bytes) * 1000 / live_bytes;
        }
    }
    /* the median sample, as the test bed reads it */
    qsort(permille, nsamples, sizeof(permille[0]), cmp_unsigned);
    printf("R8 churn: held beyond live, median %u.%u %%\n", permille[nsamples / 2] / 10, permille[nsamples / 2] % 10);
    assert(permille[nsamples / 2] < 50);
    for (unsigned d = 0; d < DEVICES; d++)
        while (n[d]) {
            struct r8_buf *p = &live[d][--n[d]];

            for (unsigned k = 0; k < p->nrun; k++)
                r8_give(p->run[k], p->order[k], &nblocks);
        }
    assert(nblocks == 0);
}

static void test_walk(void)
{
    struct virtio_gpu_mem_entry e[8];
    struct vgtt_blk b[] = {
        { .pfn = 0x1000, .npages = 512 }, { .pfn = 0x1200, .npages = 512 },	/* adjacent 2 MiB blocks: one entry */
        { .pfn = 0x9000, .npages = 512 },				/* elsewhere */
        { .pfn = 0x9200, .npages = 16 },				/* a 64 KiB tail right behind it */
    };
    struct vgtt_blk big[600];

    assert(vgtt_walk(b, 4, NULL) == 2);
    assert(vgtt_walk(b, 4, e) == 2);
    assert(e[0].addr == 0x1000ULL << 12 && e[0].length == 4 * MiB);
    assert(e[1].addr == 0x9000ULL << 12 && e[1].length == 2 * MiB + 64 * 1024);
    assert(vgtt_walk(b, 0, NULL) == 0);

    /* 600 adjacent 2 MiB blocks: entries end at 1 GiB */
    for (int i = 0; i < 600; i++)
        big[i] = (struct vgtt_blk){ .pfn = 0x100000 + (unsigned long)i * 512, .npages = 512 };
    assert(vgtt_walk(big, 600, NULL) == 2);
}

int main(void)
{
    test_console_limits();
    test_game_first();
    test_reserve_withheld();
    test_small_guest();
    test_stock();
    test_random();
    test_wait_only_if_it_helps();
    test_piece_cap();
    test_answers();
    test_walk();
    test_buddy();
    test_churn_r8();
    puts("virtgpu_gtt_host: all passed");
    return 0;
}
