#!/usr/bin/env python3
"""Which freed GPU memory a game's buffer waits for (vgtt_wait_returning in kernel/drivers/gpu/drm/virtio/virtgpu_gtt.c): the last level's, which holds what the
new one needs, and not a window's texture, a screen's piece or less than was promised. And how long a buffer waits for its promise (vgtt_charge): one beyond what its
program was told only when what comes back is enough. The driver's own functions run against a clock and a list of freed buffers.

Usage: tests/guest_virtgpu_returning_host.py [--source virtgpu_gtt.c]      (another version of the driver, to compare with)"""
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
typedef int64_t s64;
#define PAGE_SHIFT 12
#define PFN_PHYS(pfn) ((u64)(pfn) << PAGE_SHIFT)
#define cpu_to_le64(v) ((__le64)(v))
#define cpu_to_le32(v) ((__le32)(v))
#include "virtgpu_gtt_policy.h"
#define HZ 100
#define VGTT_BLOCK (2ULL << 20)
#define READ_ONCE(x) (x)
#define min(a, b) ((a) < (b) ? (a) : (b))
#define max_t(t, a, b) ((t)(a) > (t)(b) ? (t)(a) : (t)(b))
#define round_up(x, y) (((x) + (y) - 1) / (y) * (y))
#define round_down(x, y) ((x) / (y) * (y))
#define time_before(a, b) ((long)((a) - (b)) < 0)
#define spin_lock(l) ((void)(l))
#define spin_unlock(l) ((void)(l))
struct list_head { struct list_head *next, *prev; };
#define list_entry(p, t, m) ((t *)((char *)(p) - offsetof(t, m)))
#define list_empty(h) ((h)->next == (h))
#define list_last_entry(h, t, m) list_entry((h)->prev, t, m)
#define list_for_each_entry_reverse(p, h, m) for (p = list_entry((h)->prev, __typeof__(*p), m); &p->m != (h); p = list_entry(p->m.prev, __typeof__(*p), m))

static unsigned long jiffies = 100000;
struct virtio_gpu_gtt { u64 bytes; unsigned long since; struct list_head pend; struct vgtt_blk blks[1]; };
struct vgtt_clock { unsigned long start; };
struct vgtt_owner { unsigned long pages, told; };
static struct {
    int lock, free_wq;
    struct vgtt_ledger led;
    struct list_head pending;
    u64 freed_pages;
    struct { u64 freed_pages; unsigned long until; } stuck;
} vgtt;
static void tick(void);
static int64_t there;		/* what Linux has or can free, whoever asks; below 0: what has to come back first */
static u64 vgtt_available(enum vgtt_class cls, bool told) { (void)cls; (void)told; return there > 0 ? there : 0; }
static int64_t vgtt_idle_left_over(enum vgtt_class cls, bool told) { (void)cls; (void)told; return there; }
static u64 vgtt_ready_bytes(enum vgtt_class cls) { (void)cls; return 0; }
static bool vgtt_owner_told(struct vgtt_owner *o, unsigned long asked, unsigned long room) { (void)room; return o->pages + asked <= o->told; }
static void vgtt_owner_add(struct vgtt_owner *o, unsigned long pages) { o->pages += pages; }
#define wait_event_killable_timeout(wq, cond, timeout) ({ long left_ = (timeout); while (left_ > 0 && !(cond)) { jiffies++; left_--; tick(); } \
                                                          (cond) ? (left_ ? left_ : 1) : 0; })
'''

AFTER = r'''
#define MIB (1ULL << 20)
static struct virtio_gpu_gtt pool[4096];
static unsigned int used;
static int window, level;       /* every 10 ms: the desktop frees a texture and gets the one before back; a buffer of the last level comes back */

static void freed(u64 bytes, enum vgtt_kind kind)
{
    struct virtio_gpu_gtt *g = &pool[used++];
    *g = (struct virtio_gpu_gtt){ .bytes = bytes, .since = jiffies, .pend = { &vgtt.pending, vgtt.pending.prev }, .blks = { { .kind = kind } } };
    g->pend.prev->next = &g->pend;
    vgtt.pending.prev = &g->pend;
}

static void back(void)
{
    struct virtio_gpu_gtt *g = list_entry(vgtt.pending.next, struct virtio_gpu_gtt, pend);
    if (list_empty(&vgtt.pending)) return;
    vgtt.pending.next = g->pend.next;
    g->pend.next->prev = &vgtt.pending;
    vgtt.freed_pages += g->bytes >> PAGE_SHIFT;
}

static void tick(void)
{
    if (level) there += list_empty(&vgtt.pending) ? 0 : list_entry(vgtt.pending.next, struct virtio_gpu_gtt, pend)->bytes;
    if (window) { back(); freed(64 << 10, VGTT_SUB); }
    if (level) back();
}

/* What a buffer waits before it makes room itself, in ms: it finds no block in what comes back. */
static int waits(u64 promised)
{
    const struct vgtt_clock clock = { jiffies };
    vgtt.led.promised = promised;
    while (vgtt_wait_returning(&clock)) { }
    const int ms = (jiffies - clock.start) * (1000 / HZ);
    vgtt.pending.next = vgtt.pending.prev = &vgtt.pending;
    vgtt.stuck.until = jiffies;
    jiffies += 10 * HZ;
    used = window = level = 0;
    return ms;
}

/* What a buffer waits until it is promised @bytes (*@got) or refused, in ms.  Its program has all it was told, or, @told, nothing yet. */
static int charge(u64 bytes, bool told, bool *got)
{
    struct vgtt_owner owner = { told ? 0 : 6ULL << 30 >> PAGE_SHIFT, 6ULL << 30 >> PAGE_SHIFT };
    const unsigned long start = jiffies;
    vgtt.led.promised = 0;
    *got = !vgtt_charge(VGTT_GAME, bytes, &owner);
    const int ms = (jiffies - start) * (1000 / HZ);
    vgtt.pending.next = vgtt.pending.prev = &vgtt.pending;
    jiffies += 10 * HZ;
    used = window = level = there = 0;
    return ms;
}

static int failed;
static void check(const char *what, int ms, int least, int most)
{
    const bool good = ms >= least && ms <= most;
    printf("%s %s: %d ms\n", good ? "ok  " : "FAIL", what, ms);
    failed |= !good;
}

int main(void)
{
    vgtt.pending.next = vgtt.pending.prev = &vgtt.pending;
    check("nothing was freed", waits(32 * MIB), 0, 0);
    freed(64 << 10, VGTT_SUB), window = 1;
    check("the desktop frees window textures", waits(32 * MIB), 0, 0);
    freed(32 * MIB, VGTT_CONTIG);
    check("a screen's piece was freed", waits(32 * MIB), 0, 0);
    for (int i = 0; i < 4; i++) freed(5 * MIB, VGTT_WHOLE);
    check("20 MiB come back, eight threads were promised 200", waits(200 * MIB), 0, 0);
    for (int i = 0; i < 400; i++) freed(16 * MIB + (64 << 10), VGTT_WHOLE);
    level = 1;
    check("the last level comes back", waits(200 * MIB), 90, 100);
    freed(2 * MIB, VGTT_WHOLE);
    check("one block comes back, and one is needed", waits(64 << 10), 90, 100);

    bool got;
    there = 64 * MIB;
    check("a promise there is room for", charge(16 * MIB, false, &got), 0, 0);
    failed |= !got;
    for (int i = 0; i < 40; i++) freed(16 * MIB, VGTT_WHOLE);
    level = 1;
    check("the last level comes back, 200 MiB asked", charge(200 * MIB, true, &got), 10, 200);
    failed |= !got;
    for (int i = 0; i < 4; i++) freed(256 << 10, VGTT_SUB);
    there = -200 * (int64_t)MIB;
    check("beyond what the game was told, 200 MiB lack and a window's textures are on their way", charge(80 << 10, false, &got), 0, 0);
    failed |= got;
    for (int i = 0; i < 40; i++) freed(16 * MIB, VGTT_WHOLE);
    level = 1;
    there = -200 * (int64_t)MIB;
    check("... and enough for it is on its way, but late", charge(200 * MIB, false, &got), 200, 400);
    failed |= !got;
    return failed;
}
'''


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--source', type=Path, default=DRIVER / 'virtgpu_gtt.c')
    source = ap.parse_args().source.read_text()
    limits = re.findall(r'^#define (?:VGTT_PENDING_YOUNG|VGTT_PENDING_WAIT|VGTT_RETURN_WAIT)\b.*$', source, re.M)
    functions = [re.search(rf'^static \w+ {name}\(.*?^}}$', source, re.M | re.S).group(0) for name in ('vgtt_young_pending', 'vgtt_pending_helps', 'vgtt_wait_returning', 'vgtt_charge')
                 if name != 'vgtt_pending_helps' or f' {name}(' in source]
    with tempfile.TemporaryDirectory() as tmp:
        code = Path(tmp) / 'test.c'
        code.write_text('\n'.join([BEFORE, *limits, *functions, AFTER]))
        subprocess.run(['cc', '-std=gnu11', '-O1', '-Wall', '-Wextra', '-Werror', '-Wno-unused-function', f'-I{DRIVER}', str(code), '-o', f'{tmp}/test'], check=True)
        raise SystemExit(subprocess.run([f'{tmp}/test']).returncode)


if __name__ == '__main__':
    main()
