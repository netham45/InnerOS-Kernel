/* Host-only test of the guest's GPU page allocator decisions (kernel/drivers/gpu/drm/virtio/virtgpu_gtt_policy.h): what a buffer may have of the memory nobody uses
 * (how that is measured: tests/virtgpu_gtt_idle_host.c), what a program is told, the piece cap, which device answers free pages and which keep them, and how
 * blocks become mem entries.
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

/* Two buffers asked for at once do not get the same memory: a promise counts until its pages are taken.  The compositor's screen buffers are never refused. */
static void test_promises(void)
{
    struct vgtt_ledger l = { .total = 10263 * MiB };
    const u64 available = 7000 * MiB;

    assert(vgtt_ledger_fits(&l, VGTT_GAME, available, available) && !vgtt_ledger_fits(&l, VGTT_GAME, available + 1, available));
    l.promised = available - 64 * MiB;
    assert(vgtt_ledger_fits(&l, VGTT_GAME, 64 * MiB, available) && !vgtt_ledger_fits(&l, VGTT_DESKTOP, 64 * MiB + 1, available));
    l.promised = available + 1;						/* pages that are taken are missing in both for a moment */
    assert(vgtt_ledger_room(&l, available) == 0 && !vgtt_ledger_fits(&l, VGTT_GAME, 1, available));
    assert(vgtt_ledger_fits(&l, VGTT_SCREENS, 32 * MiB, 0));
}

/* A program gets what it is told, and its driver the thirteenth it takes beside that. */
static void test_heap(void)
{
    for (u64 room = 300 * MiB; room < 12 * GiB; room += 37 * MiB) {
        u64 told = vgtt_heap(room);

        assert(told % VGTT_HEAP_UNIT == 0 && told + told / 13 <= room && told + VGTT_HEAP_UNIT + room / 14 >= room);
    }
    assert(vgtt_heap(7337 * MiB) == 6784 * MiB);
    /* beside a full game a new program still gets a device */
    assert(vgtt_heap(0) == VGTT_HEAP_MIN && vgtt_heap(200 * MiB) == VGTT_HEAP_MIN);
}

/* The desktop's stock follows the memory there is: whole on the console with 6.9 GiB of page cache, the least in a small guest with 480 MiB available. */
static void test_stock(void)
{
    assert(vgtt_stock_blocks(7 * GiB) == 128);
    assert(vgtt_stock_blocks(2 * GiB) == 128);
    assert(vgtt_stock_blocks(1 * GiB) == 64);
    assert(vgtt_stock_blocks(480 * MiB) == 32);
    assert(vgtt_stock_blocks(0) == 32);
    /* the games' goes back to Linux beside a game that swaps (Borderlands 4: 150 to 250 MiB available), the desktop's stays */
    assert(vgtt_game_stock_blocks(7 * GiB, 32) == 32 && vgtt_game_stock_blocks(200 * MiB, 32) == 12 && vgtt_game_stock_blocks(0, 32) == 0);
}

/* What the device may keep empty: 192 MiB, and 16 MiB beside a game that swaps.  It is not told again for a small change, but always once there is enough for all of it. */
static void test_pool_spare(void)
{
    assert(vgtt_pool_spare(7 * GiB, 96) == 96 && vgtt_pool_spare(200 * MiB, 96) == 8 && vgtt_pool_spare(0, 96) == 8);
    assert(vgtt_pool_spare(200 * MiB, 8) == 8 && vgtt_pool_spare(300 * MiB, 8) == 8 && vgtt_pool_spare(600 * MiB, 8) == 18);
    assert(vgtt_pool_spare(2500 * MiB, 96) == 96 && vgtt_pool_spare(2300 * MiB, 96) == 71 && vgtt_pool_spare(3100 * MiB, 71) == 96);
}

static void test_piece_cap(void)
{
    struct vgtt_ledger l = { 0 };

    assert(vgtt_ledger_pieces(&l, VGTT_GAME, VGTT_MAX_PIECES - VGTT_DESKTOP_PIECES));
    assert(!vgtt_ledger_pieces(&l, VGTT_GAME, 1));			/* the desktop's pieces stay */
    assert(vgtt_ledger_pieces(&l, VGTT_DESKTOP, VGTT_DESKTOP_PIECES));
    assert(!vgtt_ledger_pieces(&l, VGTT_POOL, 1));
    l.pieces--;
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
    test_promises();
    test_heap();
    test_stock();
    test_pool_spare();
    test_piece_cap();
    test_answers();
    test_walk();
    test_buddy();
    test_churn_r8();
    puts("virtgpu_gtt_host: all passed");
    return 0;
}
