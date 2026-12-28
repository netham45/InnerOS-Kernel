#!/usr/bin/env python3
"""A small buffer gets a block kept for screen images by an exchange with a game's block (vgtt_block_exchange in kernel/drivers/gpu/drm/virtio/virtgpu_gtt.c): a block that cannot
move does not keep it from the others, and the GPU has at least half of the time for itself while it is busy.  The driver's own functions run against a clock and a list of buffers.

Usage: tests/guest_virtgpu_exchange_host.py [--source virtgpu_gtt.c]      (another version of the driver, to compare with)"""
import argparse
import re
import subprocess
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
DRIVER = ROOT / 'kernel/drivers/gpu/drm/virtio'

BEFORE = r'''
#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <linux/virtio_gpu.h>
typedef uint32_t u32;
typedef uint64_t u64;
#define PAGE_SHIFT 12
#define PFN_PHYS(pfn) ((u64)(pfn) << PAGE_SHIFT)
#define cpu_to_le64(v) ((__le64)(v))
#define cpu_to_le32(v) ((__le32)(v))
#include "virtgpu_gtt_policy.h"
#define HZ 100
#define max(a, b) ((a) > (b) ? (a) : (b))
#define time_before(a, b) ((long)((a) - (b)) < 0)
#define spin_lock(l) ((void)(l))
#define spin_unlock(l) ((void)(l))
struct list_head { struct list_head *next, *prev; };
#define list_entry(p, t, m) ((t *)((char *)(p) - offsetof(t, m)))
#define list_for_each_entry(p, h, m) for (p = list_entry((h)->next, __typeof__(*p), m); &p->m != (h); p = list_entry(p->m.next, __typeof__(*p), m))
static void list_add_tail(struct list_head *n, struct list_head *h) { n->prev = h->prev; n->next = h; h->prev->next = n; h->prev = n; }
static void __attribute__((unused)) list_move_tail(struct list_head *n, struct list_head *h) { n->prev->next = n->next; n->next->prev = n->prev; list_add_tail(n, h); }

static unsigned long jiffies = 100000;
struct page { int unused; };
struct virtio_gpu_object { struct { struct { int refcount; } base; } base; };
struct virtio_gpu_gtt { struct virtio_gpu_object *bo; struct list_head movable; unsigned int turn; unsigned long nblks; struct vgtt_blk blks[8]; };
static struct { int lock; struct list_head movable; } vgtt;
static struct page pages[1 << 20];
#define pfn_to_page(pfn) (&pages[pfn])
#define page_to_pfn(page) ((unsigned long)((page) - pages))
#define kref_get_unless_zero(r) (++*(r), true)
#define AREA 0x80000u                   /* from here on: places for screen images */
static bool virtio_gpu_contig_has(unsigned long pfn) { return pfn >= AREA; }
struct work_struct { int unused; };
#define INIT_WORK_ONSTACK(w, fn) ((void)(w), work = (fn))
#define queue_work(q, w) work(w)
#define flush_work(w) ((void)(w))
#define destroy_work_on_stack(w) ((void)(w))
#define fatal_signal_pending(t) false
#define container_of(p, t, m) list_entry(p, t, m)
static void (*work)(struct work_struct *);
static unsigned long slept;
static void schedule_timeout_killable(long n) { jiffies += n; slept += n; }
struct vgtt_clock { unsigned long start; };
static bool vgtt_clock_patient(const struct vgtt_clock *c) { return time_before(jiffies, c->start + 15 * HZ); }
struct vgtt_move { struct virtio_gpu_object *bo; unsigned long at, from, to; };
struct vgtt_move_work { struct work_struct work; struct vgtt_move move; int ret; };
static void vgtt_moves_put(struct vgtt_move *moves, unsigned int n) { while (n--) moves[n].bo->base.base.refcount--; }
static unsigned int given_back;
static void vgtt_block_put(struct page *page) { given_back += page_to_pfn(page) >= AREA; }

static unsigned long stays[8], busy_until, held;  /* blocks that never move; the GPU does not stop before */
static unsigned int nstays, tries;
static void vgtt_move_one(struct work_struct *w)
{
    struct vgtt_move_work *m = container_of(w, struct vgtt_move_work, work);

    tries++;
    m->ret = 0;
    if (time_before(jiffies, busy_until)) {
        jiffies += HZ / 2;              /* what the GPU server waits, and no new work begins */
        held += HZ / 2;
        m->ret = -EBUSY;
    }
    for (unsigned int i = 0; i < nstays; i++)
        if (stays[i] == m->move.from)
            m->ret = -EBUSY;
}
'''

AFTER = r'''
static struct virtio_gpu_object objects[4];
static struct virtio_gpu_gtt buffers[4];
static int failed;

/* Three buffers of four whole blocks each and a tail; the first @n of them. */
static void setup(unsigned int n)
{
    vgtt.movable.next = vgtt.movable.prev = &vgtt.movable;
    for (unsigned int b = 0; b < n; b++) {
        buffers[b] = (struct virtio_gpu_gtt){ .bo = &objects[b], .nblks = 5 };
        for (unsigned int i = 0; i < 5; i++)
            buffers[b].blks[i] = (struct vgtt_blk){ .pfn = (b * 8 + i + 1) << 9, .npages = 512, .kind = i < 4 ? VGTT_WHOLE : VGTT_SUB };
        list_add_tail(&buffers[b].movable, &vgtt.movable);
    }
    nstays = tries = given_back = 0;
    slept = held = 0;
    busy_until = jiffies;
}

static void check(const char *what, bool gets, long most_ms)
{
    const struct vgtt_clock clock = { jiffies };
    struct page *page = vgtt_block_exchange(pfn_to_page(AREA), &clock);
    const long ms = (jiffies - clock.start) * (1000 / HZ);
    bool good = !!page == gets && ms <= most_ms && given_back == !gets && 2 * held <= (jiffies - clock.start) + HZ / 2;

    for (unsigned int i = 0; i < nstays && page; i++)
        good &= page_to_pfn(page) != stays[i];
    for (unsigned int b = 0; b < 4; b++)
        good &= objects[b].base.base.refcount == 0;
    printf("%s %s: %s after %ld ms, %u tries, the GPU held for %lu ms\n", good ? "ok  " : "FAIL", what, page ? "a block" : "none", ms, tries, held * (1000 / HZ));
    failed |= !good;
}

int main(void)
{
    setup(3);
    check("every block can move", true, 0);
    setup(3);
    stays[nstays++] = 1 << 9;
    check("the first block of the oldest buffer stays", true, 100);
    setup(1);
    stays[nstays++] = 1 << 9;
    stays[nstays++] = 2 << 9;
    check("one buffer, its first two blocks stay", true, 100);
    setup(3);
    busy_until = jiffies + 3 * HZ;
    check("the GPU does not stop for 3 s", true, 4000);
    setup(1);
    for (unsigned long i = 1; i <= 4; i++)
        stays[nstays++] = i << 9;
    check("no block can move", false, 15100);
    setup(0);
    check("there is no block", false, 0);
    return failed;
}
'''


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--source', type=Path, default=DRIVER / 'virtgpu_gtt.c')
    source = ap.parse_args().source.read_text()
    found = [re.search(rf'^static (?:\w+ )+\*?{name}\(.*?^}}$', source, re.M | re.S) for name in ('vgtt_moves_find', 'vgtt_move_any', 'vgtt_block_exchange')]
    with tempfile.TemporaryDirectory() as tmp:
        code = Path(tmp) / 'test.c'
        code.write_text('\n'.join([BEFORE, *(m.group(0) for m in found if m), AFTER]))
        subprocess.run(['cc', '-std=gnu11', '-O1', '-Wall', '-Wextra', '-Werror', '-Wno-unused-function', f'-I{DRIVER}', str(code), '-o', f'{tmp}/test'], check=True)
        raise SystemExit(subprocess.run([f'{tmp}/test']).returncode)


if __name__ == '__main__':
    main()
