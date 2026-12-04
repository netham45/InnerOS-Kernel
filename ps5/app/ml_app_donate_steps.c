/* SPDX-License-Identifier: GPL-3.0-or-later
 * Stage-D0 ladder (Ps5Mem; after the first real-direct-memory BOOT, D1, crashed the console): the foreground app donates real direct memory and walks the core's mapping of it in STAGED, single-call
 * steps with a log line before and after each, so a crash localises to ONE platform call.  Everything after the app's own unmap is the core's work on memory the app no longer maps.
 * Build flags (one probe ELF per rung; same attach/exit skeleton as ml_app_donate_probe.c, DETACH at the end, never BIND):
 *   -DD0_MASK=0   donate, RAM_RETURN, release                                   (D0a: the donation walk over real dmem mappings; no kernel mapping at all)
 *   -DD0_MASK=1   + ARENA_MAP, ARENA_UNMAP                                      (D0b: kernel mapping with 16 KiB groups only, never touched)
 *   -DD0_MASK=3   + ARENA_TOUCH between them                                    (D0c: the first CPU write/read through the kernel arena of dmem frames)
 *   -DD0_MASK=7   + ARENA_DMAP after the touch                                  (D0d: DMAP cross-check; the DMAP may not cover direct memory: a fault here IS the answer)
 *   -DD0_FLAGS=1 donate with LKL_RAM_F_LEAVES (2 MiB leaves in the kernel arena; its own rung, after D0b/D0c passed without)
 * -DDONATE_MIB=64 -DEXTENT_MIB=16.  Bounded; log TCP 9530; exit via sceSystemServiceLoadExec("exit"). */
#include <errno.h>
#include <stdint.h>
#include <string.h>
#include <sys/syscall.h>
#include <unistd.h>
#include <ps5/kernel.h>
#include "ps5log.h"
#include "ml_lib.h"
#include "lkl_core_abi.h"
#include "ps5wl_donate.h"

#ifndef D0_MASK
#define D0_MASK 0
#endif
#ifndef D0_FLAGS
#define D0_FLAGS 0          /* LKL_RAM_F_* of the donation: 0 groups (proven), 4 KLEAVES (the core removes 2 MiB leaves itself), 2 DMAP */
#endif
#ifndef DONATE_MIB
#define DONATE_MIB 64
#endif
#ifndef EXTENT_MIB
#define EXTENT_MIB 16
#endif

int sceSystemServiceLoadExec(const char *path, char *const argv[]);
int32_t sceKernelAllocateDirectMemory(int64_t search_start, int64_t search_end, size_t length, size_t alignment, int memory_type, int64_t *physical_start);
int32_t sceKernelReleaseDirectMemory(int64_t start, size_t length);
int32_t sceKernelMapDirectMemory(void **address, size_t length, int protection, int flags, int64_t direct_start, size_t alignment);
int64_t sceKernelGetDirectMemorySize(void);
int32_t sceKernelAvailableDirectMemorySize(int64_t search_start, int64_t search_end, size_t alignment, int64_t *physical_start, size_t *available);
int32_t sceKernelMunmap(void *address, size_t length);

#define CORE_ARG_MAGIC 0x3145524f434c4b4cULL
#define STAGE_CONTROL 5u
#define FLAG_ATTACH 0x80u
#define CTL_SYSCALL 210

int ps5wl_core_ctl(unsigned op, void *args)
{
  register uint64_t rax __asm__("rax") = CTL_SYSCALL;
  register uint64_t rdi __asm__("rdi") = op;
  register uint64_t rsi __asm__("rsi") = (uint64_t)(uintptr_t)args;
  register uint64_t rdx __asm__("rdx") = 0;
  unsigned char cf;
  __asm__ volatile("syscall\n\tsetc %[cf]" : "+a"(rax), "+D"(rdi), "+S"(rsi), "+d"(rdx), [cf] "=qm"(cf) : : "rcx", "r8", "r9", "r10", "r11", "memory", "cc");
  return cf ? -(int)rax : 0;
}

static int sce_alloc(size_t len, size_t align, int64_t *phys) { return sceKernelAllocateDirectMemory(0, sceKernelGetDirectMemorySize(), len, align, PS5WL_DMEM_TYPE_CPU, phys); }
static int sce_map(void **va, size_t len, int64_t phys, size_t align) { return sceKernelMapDirectMemory(va, len, PS5WL_PROT_CPU_RW, 0, phys, align); }
static int sce_unmap(void *va, size_t len) { return sceKernelMunmap(va, len); }
static int sce_release(int64_t phys, size_t len) { return sceKernelReleaseDirectMemory(phys, len); }
static int64_t sce_available(void)
{
  int64_t start = -1;
  size_t avail = 0;
  const int64_t pool = sceKernelGetDirectMemorySize();
  if (pool <= 0 || sceKernelAvailableDirectMemorySize(0, pool, 0x4000, &start, &avail) != 0)
    return -1;
  return (int64_t)avail;
}
static const struct ps5wl_dmem_ops ops = { sce_alloc, sce_map, sce_unmap, sce_release, ps5wl_core_ctl, ps5log, NULL, NULL };

/* a step: the line BEFORE is flushed to the TCP client before the call (a crash inside the call cannot take it with it) */
static int step(const char *name, unsigned arena_step)
{
  ps5log("STEP %s: calling", name);
  ps5log_flush_wait(150);
  const int rc = ps5wl_donation_arena_step(&ops, arena_step);
  ps5log("STEP %s: returned rc=%d", name, rc);
  ps5log_flush_wait(100);
  return rc;
}

int main(void)
{
  int fail = 0, rc;
  uint64_t rdx = 0, rax;
  unsigned char carry = 0;
  static struct ps5wl_donation don;
  syscall(SYS_thr_set_name, -1, "ml-app-d0");
  if (ps5log_init("ml-app-d0", 9530))
    return 1;
  ps5log("ml-app-donate D0 mask=%d flags=%d (%d MiB, extents of %d MiB) pid=%d", D0_MASK, D0_FLAGS, DONATE_MIB, EXTENT_MIB, getpid());
  ps5log("direct memory pool %lld bytes, available %lld", (long long)sceKernelGetDirectMemorySize(), (long long)sce_available());
  rc = ml_attach();
  ps5log("ml_attach rc=%d", rc);
  if (rc)
    goto done;
  uint64_t fw_table = ml_fw_table_kernel();
  if (!fw_table) { ps5log("retained firmware table missing or mismatched"); fail = 1; goto detach; }
  rax = ml_dispatch(2, (uint64_t)KERNEL_ADDRESS_TEXT_BASE, STAGE_CONTROL | ((uint64_t)FLAG_ATTACH << 20), fw_table, (uint64_t)getpid(), CORE_ARG_MAGIC, &rdx, &carry);
  ps5log("504 stage 5 CONTROL/ATTACH: rax=0x%llx rdx=0x%llx carry=%u", (unsigned long long)rax, (unsigned long long)rdx, carry);
  if (carry || (rdx >> 48) != 0x5035 || (rdx & 0xffffff)) {
    fail = 1;
    goto detach;
  }
  ps5log("STEP alloc+map: calling");
  ps5log_flush_wait(150);
  rc = ps5wl_donation_alloc(&ops, &don, DONATE_MIB, EXTENT_MIB);
  ps5log("STEP alloc+map: returned rc=%d", rc);
  ps5log_flush_wait(100);
  if (rc) {
    fail = 1;
    goto detach;
  }
  ps5log("STEP donate (flags=%d): calling", D0_FLAGS);
  ps5log_flush_wait(150);
  rc = ps5wl_donation_donate_ex(&ops, &don, D0_FLAGS);
  ps5log("STEP donate: returned rc=%d (the app's own views are unmapped)", rc);
  ps5log_flush_wait(100);
  if (rc) {
    fail = 1;
    goto detach;
  }
#if D0_MASK & 8
  rc = step("arena DMAPWALK (read-only)", LKL_RAM_ARENA_DMAPWALK);
  if (rc)
    ps5log("DMAPWALK: not covered (rc=%d): the DMAP view is not available for this memory", rc);
#endif
#if D0_MASK & 1
  rc = step("arena MAP (no touch)", LKL_RAM_ARENA_MAP);
  if (rc) {
    fail = 1;
    goto give_back;
  }
#if D0_MASK & 2
  rc = step("arena TOUCH (write+read through the kernel mapping)", LKL_RAM_ARENA_TOUCH);
  if (rc)
    fail = 1;
#endif
#if D0_MASK & 4
  if (!fail) {
    rc = step("arena DMAP cross-check", LKL_RAM_ARENA_DMAP);
    if (rc)
      fail = 1;
  }
#endif
  rc = step("arena UNMAP", LKL_RAM_ARENA_UNMAP);
  if (rc)
    fail = 1;
#endif
give_back:
  ps5log("STEP return+release: calling");
  ps5log_flush_wait(150);
  rc = ps5wl_donation_return(&ops, &don);
  ps5log("RAM_RETURN rc=%d", rc);
  if (rc)
    fail = 1;
  else {
    rc = ps5wl_donation_release(&ops, &don);
    ps5log("release the direct memory rc=%d", rc);
    if (rc)
      fail = 1;
  }
detach:
  {
    uint8_t detach_args[16];
    memset(detach_args, 0, sizeof(detach_args));
    detach_args[0] = 0x10;
    int e = ps5wl_core_ctl(15 /* LKL_CTL_DETACH */, detach_args);
    uint32_t was;
    memcpy(&was, detach_args + 8, 4);
    ps5log("ctl DETACH: rc=%d was_attached=%u", e, was);
    if (e || !was)
      fail = 1;
    rc = ml_detach();
    ps5log("ml_detach rc=%d", rc);
    if (rc)
      fail = 1;
  }
  ps5log("Q-D0 mask=%d flags=%d %s", D0_MASK, D0_FLAGS, fail ? "FAIL" : "PASS");
done:
  ps5log("EXIT %d", fail);
  ps5log_flush_wait(3000);
  rc = sceSystemServiceLoadExec("exit", NULL);
  ps5log("sceSystemServiceLoadExec(exit) rc=0x%x; shell termination is asynchronous", rc);
  for (;;)
    sleep(1);
}
