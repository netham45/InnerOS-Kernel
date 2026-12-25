/* Host-only test of the guest's GPU page allocator decisions (kernel/drivers/gpu/drm/virtio/virtgpu_gtt_policy.h): what of Linux's memory a GPU buffer may
 * have, against a model of a guest whose programs, page cache and swap share it; the piece cap, which device answers free pages and which keep them, and how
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

/* A guest: the kernel's own memory, programs' pages in memory, page cache, GPU buffers and free memory make up @ram.  Freeing memory swaps programs. */
struct guest {
    struct vgtt_ledger l;
    u64 ram, kernel, anon, cache, swap_free, gpu[VGTT_CLASSES];
};

static u64 gpu(const struct guest *g)
{
    return g->gpu[VGTT_GAME] + g->gpu[VGTT_DESKTOP] + g->gpu[VGTT_POOL] + g->gpu[VGTT_SCREENS];
}

/* vgtt_available: free memory, page cache, and programs' pages swap has room for */
static u64 available(const struct guest *g)
{
    return g->ram - g->kernel - gpu(g) - g->anon + (g->anon < g->swap_free ? g->anon : g->swap_free);
}

static bool get(struct guest *g, enum vgtt_class cls, u64 bytes)
{
    u64 unused;

    if (!vgtt_ledger_fits(&g->l, cls, bytes, available(g)))
        return false;
    g->gpu[cls] += bytes;
    unused = g->ram - g->kernel - g->anon;
    if (gpu(g) > unused) {						/* programs make room */
        assert(gpu(g) - unused <= g->swap_free);
        g->swap_free -= gpu(g) - unused;
        g->anon -= gpu(g) - unused;
    }
    return true;
}

/* As much as @cls gets in steps of @step. */
static u64 fill(struct guest *g, enum vgtt_class cls, u64 step)
{
    u64 got = 0;

    while (get(g, cls, step))
        got += step;
    return got;
}

/* The console: 10,263 MiB, 350 of them the kernel's, 12 GiB of swap. */
static struct guest console(u64 programs)
{
    return (struct guest){ .l = { .total = 10263 * MiB }, .ram = 10263 * MiB, .kernel = 350 * MiB, .anon = programs, .swap_free = 12 * GiB };
}

static u64 heap(const struct guest *g)
{
    return vgtt_heap(vgtt_ledger_room(&g->l, VGTT_GAME, available(g)));
}

/* What a program is told when it starts is what it then gets. */
static void test_console(void)
{
    struct guest g = console(4000 * MiB);
    u64 told;

    assert(get(&g, VGTT_DESKTOP, 1200 * MiB) && get(&g, VGTT_SCREENS, 96 * MiB));
    told = heap(&g);
    assert(told == 6784 * MiB);
    /* Shadow of the Tomb Raider: five sixths of that, its driver's memory, and a desktop that grows to its measured peak meanwhile */
    assert(get(&g, VGTT_GAME, told / 6 * 5) && get(&g, VGTT_POOL, 479 * MiB) && get(&g, VGTT_DESKTOP, 401 * MiB));
    g.gpu[VGTT_GAME] = g.gpu[VGTT_POOL] = 0;
    g.gpu[VGTT_DESKTOP] = 1200 * MiB;
    /* nothing is kept from anyone but the floor: a greedy game gets all it was told */
    assert(get(&g, VGTT_GAME, told) && get(&g, VGTT_POOL, told / 13));
    fill(&g, VGTT_GAME, U);
    assert(g.ram - g.kernel - gpu(&g) - (VGTT_KEEP + VGTT_KEEP_DESKTOP) < U);
    /* a second program still gets a device; KWin still gets its buffers, the screen always does, and programs keep the floor */
    assert(heap(&g) == VGTT_HEAP_MIN);
    assert(fill(&g, VGTT_DESKTOP, U) >= VGTT_KEEP_DESKTOP - U && !get(&g, VGTT_POOL, U));
    assert(g.ram - g.kernel - gpu(&g) >= VGTT_KEEP);
    assert(get(&g, VGTT_SCREENS, 32 * MiB));
    /* the game ends: programs, the desktop or the next game may have all of it */
    g.gpu[VGTT_GAME] = g.gpu[VGTT_POOL] = 0;
    assert(fill(&g, VGTT_DESKTOP, 64 * MiB) > 7000 * MiB);
}

/* The desktop check's guest keeps a quarter. */
static void test_small_guest(void)
{
    struct guest g = { .l = { .total = 3480 * MiB }, .ram = 3480 * MiB, .kernel = 200 * MiB, .anon = 900 * MiB, .swap_free = 4 * GiB };
    u64 told;

    assert(get(&g, VGTT_DESKTOP, 600 * MiB));
    told = heap(&g);
    assert(told == 1408 * MiB && fill(&g, VGTT_GAME, MiB) >= told);
    assert(g.ram - g.kernel - gpu(&g) >= g.l.total / 4);
}

/* Programs' memory is taken only as far as swap has room for it. */
static void test_no_swap_left(void)
{
    struct guest g = console(6 * GiB);

    g.swap_free = 0;
    fill(&g, VGTT_GAME, U);
    assert(g.anon == 6 * GiB && g.ram - g.kernel - gpu(&g) - g.anon >= VGTT_KEEP);
    g = console(6 * GiB);
    g.swap_free = GiB;
    fill(&g, VGTT_GAME, U);
    assert(g.anon >= 5 * GiB && g.ram - g.kernel - gpu(&g) - g.anon + g.swap_free >= VGTT_KEEP);
}

/* Two buffers asked for at once do not get the same memory: a promise counts until its pages are taken. */
static void test_promises(void)
{
    struct guest g = console(0);
    u64 room = available(&g) - vgtt_keep(g.l.total, VGTT_GAME);

    assert(vgtt_ledger_fits(&g.l, VGTT_GAME, room, available(&g)) && !vgtt_ledger_fits(&g.l, VGTT_GAME, room + 1, available(&g)));
    g.l.promised = room - 64 * MiB;
    assert(vgtt_ledger_fits(&g.l, VGTT_GAME, 64 * MiB, available(&g)) && !vgtt_ledger_fits(&g.l, VGTT_GAME, 64 * MiB + 1, available(&g)));
    assert(!vgtt_ledger_fits(&g.l, VGTT_GAME, 1, 0) && vgtt_ledger_fits(&g.l, VGTT_SCREENS, 32 * MiB, 0));
}

/* Programs, page cache and buffers come and go: buffers never take the floor, and never what swap has no room for. */
static void test_random(void)
{
    struct guest g = console(2 * GiB);

    srand(1);
    for (int i = 0; i < 200000; i++) {
        enum vgtt_class c = rand() % 3;
        u64 b = (u64)(rand() % 4096 + 1) * U * (rand() % 8 ? 1 : 64), before = available(&g), kept = vgtt_keep(g.l.total, c);

        switch (rand() % 4) {
        case 0:
            g.gpu[c] -= g.gpu[c] < b ? g.gpu[c] : b;
            break;
        case 1: {							/* programs grow, into memory or swap */
            u64 unused = g.ram - g.kernel - gpu(&g) - g.anon, in = b < unused ? b : unused, out = b - in < g.swap_free ? b - in : g.swap_free;

            g.anon += in;
            g.swap_free -= out;
            break;
        }
        case 2:								/* ... and exit */
            g.anon -= g.anon < b ? g.anon : b;
            g.swap_free = g.swap_free + b > 12 * GiB ? 12 * GiB : g.swap_free + b;
            break;
        default:
            if (get(&g, c, b))
                assert(available(&g) >= kept && available(&g) <= before);
            else
                assert(before < b + kept);
        }
    }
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
    test_console();
    test_small_guest();
    test_no_swap_left();
    test_promises();
    test_random();
    test_stock();
    test_piece_cap();
    test_answers();
    test_walk();
    test_buddy();
    test_churn_r8();
    puts("virtgpu_gtt_host: all passed");
    return 0;
}
