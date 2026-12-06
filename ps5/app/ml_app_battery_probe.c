/* P3 full guest battery. Payload PREPARE precedes this foreground stage-5 BIND app. */
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <sys/syscall.h>
#include <unistd.h>
#include <ps5/kernel.h>
#include "ps5log.h"
#include "ml_lib.h"
#include "lkl_core_abi.h"

#define ROOT_IMG "/data/lkl/root-battery.img"
#define CORE_ARG_MAGIC 0x3145524f434c4b4cULL
#define STAGE_CONTROL 5u
#define FLAG_ATTACH 0x80u
#define FLAG_BIND 0x100u
#ifndef BAT_DONATE_MIB
#define BAT_DONATE_MIB 0     /* 0 = the guest's RAM is blob RAM (the kernel page pool); N = donate N MiB of the app's direct memory on the KLEAVES arena (console-proven D1-f4 path, ps5wl_donate.c) and BOOT on it */
#endif
#ifndef BAT_EXTENT_MIB
#define BAT_EXTENT_MIB 16
#endif
#ifdef BAT_DMAP_GIB          /* N whole 1 GiB-aligned GiB donated with LKL_RAM_F_DMAP (BIND donor): the guest's RAM is the DMAP, switched to write-back; BAT_BOOT_MIB below the donation leaves the slack the core turns into the private page-table reserve (docs/PS5_PT_CAPACITY_DESIGN.md L0) */
#undef BAT_DONATE_MIB
#define BAT_DONATE_MIB (BAT_DMAP_GIB * 1024)
#define BAT_RAM_FLAGS LKL_RAM_F_DMAP
#ifndef BAT_BOOT_MIB
#define BAT_BOOT_MIB (BAT_DMAP_GIB * 1024 - (BAT_DMAP_GIB * 1024) / 64)
#endif
#define BAT_GUEST_MIB BAT_BOOT_MIB
#else
#define BAT_RAM_FLAGS LKL_RAM_F_KLEAVES
#define BAT_GUEST_MIB (BAT_DONATE_MIB ? BAT_DONATE_MIB : 64)
#endif
#if BAT_DONATE_MIB
#include "ps5wl_donate.h"
int32_t sceKernelAllocateDirectMemory(int64_t search_start, int64_t search_end, size_t length, size_t alignment, int memory_type, int64_t *physical_start);
int32_t sceKernelReleaseDirectMemory(int64_t start, size_t length);
int32_t sceKernelMapDirectMemory(void **address, size_t length, int protection, int flags, int64_t direct_start, size_t alignment);
int64_t sceKernelGetDirectMemorySize(void);
int32_t sceKernelAvailableDirectMemorySize(int64_t search_start, int64_t search_end, size_t alignment, int64_t *physical_start, size_t *available);
int32_t sceKernelMunmap(void *address, size_t length);
#endif

int sceSystemServiceLoadExec(const char *path, char *const argv[]);
int ps5wl_probe_boot_root(const char *path, unsigned ram_mib, int mode);
int ps5wl_probe_halt(void);

int ps5wl_core_ctl(unsigned op, void *args)
{
    register uint64_t rax __asm__("rax") = 210;
    register uint64_t rdi __asm__("rdi") = op;
    register uint64_t rsi __asm__("rsi") = (uint64_t)(uintptr_t)args;
    register uint64_t rdx __asm__("rdx") = 0;
    unsigned char cf;
    __asm__ volatile("syscall\n\tsetc %[cf]" : "+a"(rax), "+D"(rdi), "+S"(rsi), "+d"(rdx), [cf] "=qm"(cf) : : "rcx", "r8", "r9", "r10", "r11", "memory", "cc");
    return cf ? -(int)rax : 0;
}

#if BAT_DONATE_MIB
static int sce_alloc(size_t len, size_t align, int64_t *phys)
{
    return sceKernelAllocateDirectMemory(0, sceKernelGetDirectMemorySize(), len, align, PS5WL_DMEM_TYPE_CPU, phys);
}
static int sce_map(void **va, size_t len, int64_t phys, size_t align) { return sceKernelMapDirectMemory(va, len, PS5WL_PROT_CPU_RW, 0, phys, align); }
static int sce_unmap(void *va, size_t len) { return sceKernelMunmap(va, len); }
static int sce_release(int64_t phys, size_t len) { return sceKernelReleaseDirectMemory(phys, len); }
static int64_t sce_available(void)
{
    int64_t start = -1;
    size_t avail = 0;
    const int64_t pool = sceKernelGetDirectMemorySize();
    if (pool <= 0 || sceKernelAvailableDirectMemorySize(0, pool, 0x4000, &start, &avail) != 0) return -1;
    return (int64_t)avail;
}
static const struct ps5wl_dmem_ops dmem_ops = { sce_alloc, sce_map, sce_unmap, sce_release, ps5wl_core_ctl, ps5log, NULL, NULL };
static struct ps5wl_donation don;
#ifdef BAT_DMAP_GIB
/* each extent is one GiB allocated with 1 GiB alignment; the physical address is CHECKED (aligned and contiguous with the previous one) before anything is donated */
#define GIB (1ull << 30)
static int alloc_gib(struct ps5wl_donation *d, unsigned count)
{
    int64_t expect = -1;
    unsigned i;
    memset(d, 0, sizeof(*d));
    if (count == 0 || count > PS5WL_DONATE_MAX_EXTENTS) return -EINVAL;
    for (i = 0; i < count; i++) {
        int64_t phys = -1;
        void *va = NULL;
        int r = sce_alloc(GIB, GIB, &phys);
        if (r != 0) { ps5log("gib alloc %u/%u failed: 0x%x", i + 1, count, (unsigned)r); d->n = i; (void)ps5wl_donation_release(&dmem_ops, d); return -ENOMEM; }
        d->ext[i].phys = phys; d->ext[i].len = GIB; d->ext[i].va = NULL; d->n = i + 1; d->allocated |= 1u << i;
        ps5log("gib extent %u: phys 0x%llx", i, (unsigned long long)phys);
        if (((uint64_t)phys & (GIB - 1)) != 0 || (expect >= 0 && phys != expect)) { ps5log("gib extent %u is not 1 GiB aligned / not contiguous (expected 0x%llx)", i, (unsigned long long)expect); (void)ps5wl_donation_release(&dmem_ops, d); return -ENOMEM; }
        expect = phys + (int64_t)GIB;
        r = sce_map(&va, GIB, phys, 0x200000);
        if (r != 0 || va == NULL) { ps5log("gib map %u failed: 0x%x", i, (unsigned)r); (void)ps5wl_donation_release(&dmem_ops, d); return -ENOMEM; }
        d->ext[i].va = va; d->mapped |= 1u << i; d->total += GIB;
    }
    return 0;
}
#endif
static int donation_live;   /* the core holds the table / direct memory is still allocated: return + release before exit */
#endif

static char logbuf[8192];
static char pending[1024];
static size_t used;
static int summary_seen, done_seen, kernel_bug;
static unsigned pass_count, fail_count, skip_count, total_count, other_lines;
static time_t last_bat;

static int bad_kernel_line(const char *line)
{
    return strstr(line, "BUG") || strstr(line, "Oops") || strstr(line, "panic") ||
           strstr(line, "Call Trace");
}

static void complete_line(void)
{
    unsigned p, f, s, t;
    pending[used] = '\0'; /* Separate buffer: never alter the ring data before scanning it. */
    if (strstr(pending, "BAT:") || strstr(pending, "P3F:") || strstr(pending, "ps5: ptres") || strstr(pending, "ps5: stats:") || strstr(pending, "ps5: ram direct") || strstr(pending, "ps5: ptpool:") || strstr(pending, "ps5: ram audit") || bad_kernel_line(pending))
        ps5log("G| %.950s", pending);
    else ++other_lines;
    if (bad_kernel_line(pending)) kernel_bug = 1;
    const char *bat = strstr(pending, "BAT:");
    if (bat) {
        last_bat = time(NULL);
        if (sscanf(bat, "BAT: SUMMARY pass=%u fail=%u skip=%u total=%u", &p, &f, &s, &t) == 4) {
            summary_seen = 1; pass_count = p; fail_count = f; skip_count = s; total_count = t;
        }
        if (strstr(bat, "BAT: DONE")) done_seen = 1;
    }
    used = 0;
}

static int read_new_log(lkl_u64 *cursor, unsigned *lost)
{
    struct lkl_ctl_log_read_args a;
    int rc;
    for (unsigned batch = 0; batch < 256; ++batch) {
        memset(&a, 0, sizeof(a));
        a.size = sizeof(a);
        a.buf = logbuf;
        a.buf_len = sizeof(logbuf);
        a.cursor = *cursor;
        rc = ps5wl_core_ctl(LKL_CTL_LOG_READ, &a);
        if (rc) return rc;
        *cursor = a.cursor;
        if (a.out_lost_bytes) {
            *lost += a.out_lost_bytes;
            ps5log("G| lost bytes=%u (total=%u)", a.out_lost_bytes, *lost);
            used = 0; /* old partial line may no longer have a continuation */
        }
        for (unsigned i = 0; i < a.out_len; ++i) {
            char c = logbuf[i];
            if (c == '\n') complete_line();
            else if (used + 1 < sizeof(pending)) pending[used++] = c;
            else { ++other_lines; used = 0; }
        }
        if (!a.out_len) break;
    }
    return 0;
}

int main(void)
{
    int fail = 0, rc, attached = 0, guest_stopped = 0;
    uint64_t rdx = 0, rax;
    unsigned char carry = 0;
    unsigned lost = 0;
    lkl_u64 cursor = 0;
    time_t deadline;
    const char *bound = getenv("BATTERY_DEADLINE_S");
    int max_s = bound ? atoi(bound) : 900;
    if (max_s < 1 || max_s > 3600) max_s = 900;
    syscall(SYS_thr_set_name, -1, "ml-app-battery");
    if (ps5log_init("ml-app-battery", 9530)) return 1;
    ps5log("ml-app-battery image=%s deadline=%d", ROOT_IMG, max_s);
    rc = ml_attach();
    ps5log("ml_attach rc=%d", rc);
    if (rc) { fail = 1; goto done; }
    attached = 1;
    uint64_t fw_table = ml_fw_table_kernel();
    if (!fw_table) { ps5log("retained firmware table missing or mismatched"); fail = 1; goto detach; }
    rax = ml_dispatch(2, (uint64_t)KERNEL_ADDRESS_TEXT_BASE, STAGE_CONTROL | ((uint64_t)(FLAG_ATTACH | FLAG_BIND) << 20), fw_table, (uint64_t)getpid(), CORE_ARG_MAGIC, &rdx, &carry);
    ps5log("stage 5 ATTACH|BIND rax=0x%llx rdx=0x%llx carry=%u", (unsigned long long)rax, (unsigned long long)rdx, carry);
    if (carry || (rdx >> 48) != 0x5035 || (rdx & 0xffffff)) { fail = 1; goto detach; }
#if BAT_DONATE_MIB
    ps5log("direct memory pool %lld bytes, available %lld", (long long)sceKernelGetDirectMemorySize(), (long long)sce_available());
#ifdef BAT_DMAP_GIB
    rc = alloc_gib(&don, BAT_DMAP_GIB);
    ps5log("allocate + map %d GiB of direct memory as 1 GiB-aligned 1 GiB extents (guest RAM %d MiB, the rest is the page-table reserve): rc=%d", BAT_DMAP_GIB, BAT_GUEST_MIB, rc);
#else
    rc = ps5wl_donation_alloc(&dmem_ops, &don, BAT_DONATE_MIB, BAT_EXTENT_MIB);
    ps5log("allocate + map %d MiB of direct memory (extents of %d MiB): rc=%d", BAT_DONATE_MIB, BAT_EXTENT_MIB, rc);
#endif
    if (rc) { fail = 1; goto detach; }
    donation_live = 1;
    rc = ps5wl_donation_donate_ex(&dmem_ops, &don, BAT_RAM_FLAGS);
    ps5log("donate to the core (LKL_CTL_RAM, flags %u) + unmap this process's views: rc=%d", BAT_RAM_FLAGS, rc);
    if (rc) { donation_live = 0; fail = 1; goto detach; }      /* the library released everything on failure */
#endif
    rc = ps5wl_probe_boot_root(ROOT_IMG, BAT_GUEST_MIB, 3);
    ps5log("BOOT root-battery %d MiB PID 1 rc=%d%s", BAT_GUEST_MIB, rc, BAT_DONATE_MIB ? " (donated RAM)" : "");
    if (rc && rc != -EIO) guest_stopped = 1;                  /* a BOOT that failed with an errno cleaned up after itself: no guest runs */
    if (rc) { fail = 1; goto halt; }
    /* BOOT succeeded; the ring is consumed incrementally below. */
    deadline = time(NULL) + max_s;
    last_bat = time(NULL);
    while (time(NULL) < deadline) {
        struct timespec ts = { 0, 150000000 };
        rc = read_new_log(&cursor, &lost);
        if (rc) { ps5log("LOG_READ rc=%d", rc); fail = 1; break; }
        if (done_seen) break;
        if (time(NULL) - last_bat >= 60) { ps5log("APP: no tick for 60 s"); fail = 1; break; }
        nanosleep(&ts, NULL);
    }
    if (!done_seen) { ps5log("APP: battery deadline or incomplete DONE"); fail = 1; }
    if (!summary_seen || !done_seen || fail_count || pass_count + fail_count + skip_count != total_count || kernel_bug || lost)
        fail = 1;
halt:
    rc = ps5wl_probe_halt();
    ps5log("HALT rc=%d", rc);
    (void)read_new_log(&cursor, &lost);                       /* the teardown lines of HALT (ps5: ptres ... empty again): the ring is the only place they exist */
    if (rc) fail = 1; else guest_stopped = 1;
#if BAT_DONATE_MIB
    if (donation_live) {
        if (guest_stopped) {
            rc = ps5wl_donation_return(&dmem_ops, &don);
            ps5log("RAM_RETURN + QUERY empty: rc=%d", rc);
            if (rc) fail = 1;
            else {
                rc = ps5wl_donation_release(&dmem_ops, &don);
                ps5log("release the direct memory: rc=%d", rc);
                if (rc) fail = 1;
                donation_live = 0;
            }
        } else {
            ps5log("HALT failed: the donated memory is NOT returned or released (the guest may still run on it; the BIND process_exit handler covers the app's exit)");
            fail = 1;
        }
    }
#endif
detach:
    if (attached) {
        uint8_t args[16] = { 0 }; args[0] = 0x10;
        rc = ps5wl_core_ctl(15, args); ps5log("ctl DETACH rc=%d", rc); if (rc) fail = 1;
        rc = ml_detach(); ps5log("ml_detach rc=%d", rc); if (rc) fail = 1;
    }
done:
    ps5log("Q-B BATTERY %s pass=%u fail=%u skip=%u total=%u kernel_bug=%d lost=%u other_lines=%u", fail ? "FAIL" : "PASS", pass_count, fail_count, skip_count, total_count, kernel_bug, lost, other_lines);
    ps5log("EXIT %d", fail);
    ps5log_flush_wait(3000);
    rc = sceSystemServiceLoadExec("exit", NULL);
    ps5log("sceSystemServiceLoadExec(exit) rc=0x%x", rc);
    for (;;) sleep(1);
}
