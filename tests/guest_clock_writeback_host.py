#!/usr/bin/env python3
"""The guest's clock changes reaching the console's network clock: the guest kernel's hooks (kernel/arch/lkl/kernel/time.c) and the core's host operations
(core/host/host_timer.c), compiled as they are against a model of the PS5's clocks and of the guest timekeeper's calls into those hooks.

The console model: nanouptime, a system clock 48 min 21 s fast, and a network clock stored as an offset from the RTC that reads error 5 until something sets it.
The timekeeper model follows the 6.12 kernel: a hand-set time marks NTP unsynchronised and runs the gtod notifier; a synchronising step (ADJ_SETOFFSET) runs the
notifier and then the persistent-clock hook; a synchronised kernel calls that hook again every ~11 minutes and never otherwise.
"""
import re
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
KERNEL = (ROOT / 'kernel/arch/lkl/kernel/time.c').read_text()
CORE = (ROOT / 'core/host/host_timer.c').read_text()

MODEL = r'''
#include <errno.h>
#include <stdbool.h>
#include <stdio.h>

/* ---- the console ---- */
#define NSEC_PER_SEC 1000000000ull
#define SEC 1000000000ll
#define TRUE_BOOT (1798000000ll * SEC)          /* the real time at the console's boot, late 2026 */
#define FAST (2901ll * SEC)                     /* the RTC is 48 min 21 s ahead of it */

struct host_timespec { long long tv_sec, tv_nsec; };

static long long uptime = 100 * SEC, rtc_base = TRUE_BOOT + FAST;
static long long net_offset;                    /* registry: survives a reboot */
static bool net_set;
static int net_writes;

static void split(long long ns, struct host_timespec *t) { t->tv_sec = ns / SEC; t->tv_nsec = ns % SEC; }
static void nanouptime(struct host_timespec *t) { split(uptime, t); }
static void nanotime(struct host_timespec *t) { split(rtc_base + uptime, t); }
static void *host_curthread(void) { return 0; }
static int kern_clock_gettime(void *td, int id, struct host_timespec *t)
{
    (void)td;
    if (id != 19) return 22;
    if (!net_set) return 5;
    split(rtc_base + net_offset + uptime, t);
    return 0;
}
int lkl_target_network_clock_set(const long long ts[2])
{
    net_offset = ts[0] * SEC + ts[1] - uptime - rtc_base;
    net_set = true;
    net_writes++;
    return 0;
}
static long long net_now(void) { return rtc_base + net_offset + uptime; }
static long long true_now(void) { return TRUE_BOOT + uptime; }

#define HK(f) f
#define H_XCHG(p, v) __atomic_exchange_n(p, v, __ATOMIC_RELAXED)
#define host_log_printf(...) ((void)0)
#define HOST_CLOCK_NETWORK 19
'''

GUEST = r'''
/* ---- the guest kernel ---- */
#define READ_ONCE(x) (x)
#define WRITE_ONCE(x, v) ((x) = (v))
#define __init
#define late_initcall(f) static int (*const initcall)(void) = f
#define NOTIFY_OK 1
struct work_struct { void (*fn)(struct work_struct *); bool queued; };
struct irq_work { void (*fn)(struct irq_work *); bool queued; };
struct notifier_block { int (*notifier_call)(struct notifier_block *, unsigned long, void *); };
struct timespec64 { long long tv_sec; long tv_nsec; };
#define DECLARE_WORK(n, f) struct work_struct n = { f, false }
#define DEFINE_IRQ_WORK(n, f) struct irq_work n = { f, false }
static void schedule_work(struct work_struct *w) { w->queued = true; }
static void irq_work_queue(struct irq_work *w) { w->queued = true; }
static struct notifier_block *gtod;
static void pvclock_gtod_register_notifier(struct notifier_block *nb) { gtod = nb; nb->notifier_call(nb, 1, 0); }

struct ops { void (*set_wall_time)(unsigned long long); };
static const struct ops ops = { host_op_set_wall_time };
static const struct ops *lkl_ops = &ops;

static long long guest_offset;                  /* guest CLOCK_REALTIME - nanouptime; CLOCK_MONOTONIC is nanouptime, which nothing here writes */
static long long ktime_get_real_ns(void) { return uptime + guest_offset; }
'''

MAIN = r'''
static bool synced;                             /* STA_UNSYNC clear */

static void run_deferred(void)
{
    if (host_clock_irq_work.queued) { host_clock_irq_work.queued = false; host_clock_irq_work.fn(&host_clock_irq_work); }
    if (host_clock_work.queued) { host_clock_work.queued = false; host_clock_work.fn(&host_clock_work); }
}
static void was_set(void) { if (gtod) gtod->notifier_call(gtod, 1, 0); }
static void persistent_update(void)             /* sync_hw_clock: only while synchronised */
{
    struct timespec64 now = { ktime_get_real_ns() / SEC, ktime_get_real_ns() % SEC };

    if (synced) update_persistent_clock64(now);
    run_deferred();
}
static void clock_settime_guest(long long ns) { guest_offset = ns - uptime; synced = false; was_set(); run_deferred(); }
static void ntp_step(long long ns) { guest_offset = ns - uptime; synced = true; was_set(); persistent_update(); }
static void boot(void)
{
    host_clock_synced = false;
    synced = false;
    gtod = 0;
    guest_offset = (long long)host_op_wall_time() - uptime;     /* read_persistent_clock64 */
    initcall();
    run_deferred();
}

static int failures;
#define CHECK(c) do { if (!(c)) { fprintf(stderr, "line %d: %s\n", __LINE__, #c); failures++; } } while (0)
#define NEAR(a, b) ((a) - (b) < SEC / 1000 && (b) - (a) < SEC / 1000)

int main(void)
{
    long long mono;

    boot();
    CHECK(NEAR(ktime_get_real_ns(), true_now() + FAST));
    /* before the first synchronisation nothing reaches the console, however the clock moves */
    clock_settime_guest(true_now() + FAST + 30 * SEC);
    CHECK(net_writes == 0);

    /* NTP's first step: one write, although both the notifier and the persistent-clock hook see it */
    mono = host_op_time();
    ntp_step(true_now());
    CHECK(net_writes == 1);
    CHECK(NEAR(net_now(), true_now()));
    CHECK((long long)host_op_time() == mono);
    CHECK(NEAR((long long)host_op_wall_time(), true_now()));

    /* a slew: nothing until the console is more than a second off */
    uptime += 660 * SEC;
    guest_offset += 6 * SEC / 10;
    persistent_update();
    CHECK(net_writes == 1);
    uptime += 660 * SEC;
    guest_offset += 6 * SEC / 10;
    persistent_update();
    CHECK(net_writes == 2);
    CHECK(NEAR(net_now(), ktime_get_real_ns()));

    /* set by hand (NTP is now unsynchronised): at once, once */
    mono = host_op_time();
    clock_settime_guest(true_now() + 3600 * SEC);
    CHECK(net_writes == 3);
    CHECK(NEAR(net_now(), true_now() + 3600 * SEC));
    CHECK((long long)host_op_time() == mono);
    persistent_update();
    CHECK(net_writes == 3);

    /* a later NTP step back */
    ntp_step(true_now());
    CHECK(net_writes == 4);
    CHECK(NEAR(net_now(), true_now()));

    /* a date before 2024 is never written */
    clock_settime_guest(1577836800ll * SEC);
    CHECK(net_writes == 4);
    CHECK(NEAR(net_now(), true_now()));

    /* the next boot starts right from the stored clock, and its own first synchronisation writes nothing */
    uptime = 20 * SEC;
    rtc_base += 86400 * SEC;                    /* the RTC ran on for a day */
    boot();
    CHECK(NEAR(ktime_get_real_ns(), TRUE_BOOT + 86400 * SEC + uptime));
    ntp_step(TRUE_BOOT + 86400 * SEC + uptime + SEC / 20);
    CHECK(net_writes == 4);

    if (failures)
        return 1;
    puts("PASS");
    return 0;
}
'''


def core_function(name):
    match = re.search(r'^(?:[\w ]+\n)?[\w ]*\b%s\([^;{]*\)\n\{\n.*?\n\}\n' % name, CORE, re.M | re.S)
    assert match, name + ' not found'
    return match.group(0)


def define(name):
    match = re.search(r'^#define %s .*$' % name, CORE, re.M)
    assert match, name + ' not found'
    return match.group(0) + '\n'


def main():
    core = define('HOST_WALL_MIN_SEC') + define('HOST_WALL_SET_MIN_SEC') + ''.join(
        core_function(n) for n in ('host_op_time', 'host_net_clock', 'host_op_set_wall_time', 'host_op_wall_time'))
    start = KERNEL.index('static bool host_clock_synced;')
    end = KERNEL.index('late_initcall(host_clock_init);') + len('late_initcall(host_clock_init);\n')
    with tempfile.TemporaryDirectory(dir=ROOT / 'tests') as tmp:
        src, exe = Path(tmp) / 't.c', Path(tmp) / 't'
        src.write_text(MODEL + core + GUEST + KERNEL[start:end] + MAIN)
        subprocess.run(['cc', '-std=gnu11', '-Wall', '-Wextra', '-Werror', '-Wno-unused-parameter', '-Wno-address', str(src), '-o', str(exe)], check=True)
        return subprocess.run([str(exe)], timeout=20).returncode


if __name__ == '__main__':
    sys.exit(main())
