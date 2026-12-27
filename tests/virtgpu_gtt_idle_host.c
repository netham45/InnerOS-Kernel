/* Host-only test of what a GPU buffer may take (kernel/drivers/gpu/drm/virtio/virtgpu_gtt_idle.h): everything the kernel does not hold and nobody used lately.
 * cc -std=gnu11 -Wall -Wextra -Werror tests/virtgpu_gtt_idle_host.c -o virtgpu-gtt-idle && ./virtgpu-gtt-idle */
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <linux/virtio_gpu.h>

typedef uint16_t u16;
typedef uint32_t u32;
typedef uint64_t u64;
#define PAGE_SHIFT 12
#define PFN_PHYS(pfn) ((u64)(pfn) << PAGE_SHIFT)
#define cpu_to_le64(v) ((__le64)(v))
#define cpu_to_le32(v) ((__le32)(v))

#include "../kernel/drivers/gpu/drm/virtio/virtgpu_gtt_idle.h"

#define MiB 256L	/* in pages */
#define GiB (1024 * MiB)

/* The console with a game about to load: 10,263 MiB, 350 the kernel's, 1 GiB of the programs' 4 in use, 12 GiB of swap. */
static struct vgtt_mem console(void)
{
    return (struct vgtt_mem){ .free = 3913 * MiB, .reserve = 100 * MiB, .file = 2 * GiB, .anon = 3 * GiB, .swap_disk = 12 * GiB, .movable = 7700 * MiB, .spare = 2 * GiB };
}

static void test_all_but_what_is_used(void)
{
    struct vgtt_mem m = console();

    assert(vgtt_idle_pages(&m) == (u64)(3913 - 100 + 2048 + 3072) * MiB);
    m.anon = 0;							/* all of it in use */
    assert(vgtt_idle_pages(&m) == (u64)(3913 - 100 + 2048) * MiB);
    m.free = 60 * MiB;						/* under Linux's marks: made up for out of the rest */
    m.file = 30 * MiB;
    assert(vgtt_idle_pages(&m) == 0);
    m.file = 50 * MiB;
    assert(vgtt_idle_pages(&m) == (u64)10 * MiB);
}

static void test_swap(void)
{
    struct vgtt_mem m = console();
    const u64 without = (u64)(3913 - 100 + 2048) * MiB;

    m.swap_disk = 0;						/* nowhere to put idle programs */
    assert(vgtt_idle_pages(&m) == without);
    m.swap_disk = GiB;
    assert(vgtt_idle_pages(&m) == without + GiB);
    m.swap_ram = 1536 * MiB;					/* zram first, which keeps a third */
    assert(vgtt_idle_pages(&m) == without + GiB + GiB);
}

/* Buffers do not go where the kernel has to grow, however much is idle. */
static void test_places(void)
{
    struct vgtt_mem m = console();

    m.movable = 5 * GiB;
    m.spare = 512 * MiB;
    assert(vgtt_idle_pages(&m) == (u64)5632 * MiB);
    m.spare = -MiB;
    assert(vgtt_idle_pages(&m) == (u64)5 * GiB);
}

static void test_spare(void)
{
    /* what the kernel holds is in none of the numbers */
    assert(vgtt_spare_pages(600 * MiB, 200 * MiB, 900 * MiB, 12 * GiB, 20 * MiB, 128 * MiB) == 1552 * MiB);
    assert(vgtt_spare_pages(600 * MiB, 200 * MiB, 900 * MiB, 100 * MiB, 20 * MiB, 128 * MiB) == 752 * MiB);
    assert(vgtt_spare_pages(140 * MiB, 0, 900 * MiB, 0, 20 * MiB, 128 * MiB) < 0);
}

/* Memory that was idle at the count and has been freed since is not granted a second time. */
static void test_left(void)
{
    assert(vgtt_idle_left(1000, 5000, 5000, 0) == 1000);
    assert(vgtt_idle_left(1000, 5000, 4400, 0) == 400);		/* a program ended */
    assert(vgtt_idle_left(1000, 5000, 5000, 600) == 400);		/* swapped out while another one grew */
    assert(vgtt_idle_left(1000, 5000, 4400, 600) == 400);		/* the same pages in both */
    assert(vgtt_idle_left(1000, 5000, 9000, 0) == 1000);		/* new pages are in use */
    assert(vgtt_idle_left(1000, 5000, 100, 0) == 0 && vgtt_idle_left(1000, 900, 900, 0) == 900);
}

/* A game reads 150 MB/s of files, each once, while it takes its buffers: the cache is no reason to refuse one. */
static void test_streaming(void)
{
    struct vgtt_mem m = console();
    const long total = m.free + m.file, used = 200 * MiB;	/* the programs' code */
    const u64 before = vgtt_idle_pages(&m) - used;

    for (long read = 0; read < 3 * GiB; read += 37 * MiB) {	/* from one count to the next */
        m.file = vgtt_idle_cache(used, 2 * GiB + read);
        m.free = total - 2 * GiB - read;
        assert(vgtt_idle_pages(&m) == before);
    }
    assert(vgtt_idle_cache(used, 100 * MiB) == 0);
}

/* A game asks for everything at once and Linux swaps out 160 MiB in use along with 320 idle ones: they are free now, and still not the game's. */
static void test_owed(void)
{
    struct vgtt_mem m = { .free = 500 * MiB, .reserve = 27 * MiB, .anon = 320 * MiB, .swap_disk = GiB, .movable = 2 * GiB };
    const u64 before = vgtt_idle_pages(&m);
    long owed;
    int ticks = 0;

    m.free += 480 * MiB;
    m.anon = 0;
    m.owed = vgtt_idle_owed(0, 480 * MiB, 320 * MiB, 0);
    assert(vgtt_idle_pages(&m) == before);
    m.owed = vgtt_idle_owed(m.owed, 0, 0, 160 * MiB);		/* back: in memory, and no longer owed */
    m.free -= 160 * MiB;
    assert(m.owed == 0 && vgtt_idle_pages(&m) == before);
    assert(vgtt_idle_owed(0, 300 * MiB, 320 * MiB, 0) == 0);	/* only idle ones went */
    for (owed = 160 * MiB; owed; ticks++)				/* never used again after all */
        owed = vgtt_idle_owed(owed, 0, 0, 0);
    assert(ticks > 24 && ticks < 480);
}

static void test_age(void)
{
    unsigned a = 0;

    for (int i = 0; i < 300; i++) {
        a = vgtt_idle_age(a, true);
        assert(i < 1 || a >= vgtt_idle_min_age(VGTT_GAME));
    }
    assert(a == VGTT_IDLE_AGES - 1);
    a = vgtt_idle_age(vgtt_idle_age(a, false), true);
    assert(a < vgtt_idle_min_age(VGTT_GAME) && a >= vgtt_idle_min_age(VGTT_DESKTOP) && vgtt_idle_age(a, false) == 0);
}

/* Whose pages go: 1,600 sampled program pages, 80 of them KWin's, used all the time; the menu's part of plasmashell and most of an old program were not. */
static void test_cold(void)
{
    u16 ages[VGTT_IDLE_AGES] = { 0 };
    unsigned from;

    assert(vgtt_cold_age(ages) == 0);                           /* nothing measured: everything is as cold */
    assert(vgtt_cold_weight(0, 0, 0, 0, 256) == 256);
    ages[0] = 1600;                                             /* all of it in use: nobody is spared */
    assert(vgtt_cold_age(ages) == 0 && vgtt_cold_weight(80, 80, 1600, 1600, 256) == 256);
    ages[0] = 800;
    ages[3] = 300;                                              /* a level's data, just read */
    ages[100] = 500;
    from = vgtt_cold_age(ages);
    assert(from > 3 && from <= 100);
    assert(vgtt_cold_weight(0, 80, 500, 1600, 256) < 256 / 64);  /* KWin */
    assert(vgtt_cold_weight(100, 200, 500, 1600, 256) > 256);    /* half of it cold: more than its size says */
    assert(vgtt_cold_weight(400, 420, 500, 1600, 256) > 2 * vgtt_cold_weight(100, 250, 500, 1600, 256));
    assert(vgtt_cold_weight(0, 0, 500, 1600, 256) == 1);         /* too small to be sampled: PipeWire */
    assert(vgtt_cold_weight(0, 3, 500, 1600, 256) == 1);
    ages[0] = 1500;                                             /* few are old: still only those */
    ages[3] = 0;
    ages[100] = 100;
    assert(vgtt_cold_age(ages) == VGTT_IDLE_GAME);
    assert(vgtt_cold_weight(1, 1, 1, 1600, 256) == 16 * 256);
    assert(vgtt_cold_weight(0, 4000, 1, 4096, 256) == 1);        /* 0 is for "not measured" */
}

/* Which kind gives more, by what comes back of each, a tick at a time. */
static void test_file_share(void)
{
    unsigned share = VGTT_SHARE_EVEN;
    unsigned long file = 0, anon = 0;
    const u64 nfile = 470 * MiB, nanon = 1670 * MiB;

    assert(vgtt_file_share(share, 0, 0, 0, 0) == share);
    assert(vgtt_file_share(share, 0, nfile, 0, nanon) == share);              /* nothing comes back */
    assert(vgtt_file_share(share, 47000, nfile, 167000, nanon) == share);     /* both lose the same */
    for (int i = 0; i < 40; i++) {                              /* Borderlands 4, 10 s: 16,000 pages/s of files and 5,500 of the game's memory */
        file = vgtt_lately(file, 4000);
        anon = vgtt_lately(anon, 1375);
        share = vgtt_file_share(share, file, nfile, anon, nanon);
    }
    assert(share < VGTT_SHARE_EVEN / 4);
    for (int i = 0; i < 1000; i++)
        share = vgtt_file_share(share, file, nfile, anon, nanon);
    assert(share == VGTT_SHARE_EVEN / 16);
    for (int i = 0; i < 120; i++)                               /* a level is read once, 12,000 pages/s of the game's memory come back: 30 s later, also from the lowest share */
        share = vgtt_file_share(share, 0, nfile, 32 * 3000, nanon);
    assert(share == VGTT_SHARE_EVEN * 16);
    for (int i = 0; i < 1000; i++)                              /* nothing comes back any more */
        share = vgtt_file_share(share, 0, nfile, 0, nanon);
    assert(share > VGTT_SHARE_EVEN / 2 && share < VGTT_SHARE_EVEN * 2);
}

int main(void)
{
    test_file_share();
    test_all_but_what_is_used();
    test_swap();
    test_places();
    test_spare();
    test_left();
    test_streaming();
    test_owed();
    test_age();
    test_cold();
    puts("virtgpu_gtt_idle: ok");
    return 0;
}
