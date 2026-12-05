/* SPDX-License-Identifier: GPL-3.0-or-later
 * Stage-D gates (Ps5Mem, docs/PS5_FULL_SYSTEM_RAM_DESIGN.md 10): the FOREGROUND APP donates REAL direct memory to the core the plain payload INIT'd and PREPAREd, and the guest boots on it.
 * The app allocates direct memory with sceKernelAllocateDirectMemory (type 12 = CPU write-back; the foreground app's 12 GiB pool), maps it into its own address space, donates the virtual extents
 * with LKL_CTL_RAM (syscall 210), unmaps its own views, and then (library: ps5wl_donate.c):
 *   MODE_D1: BOOTs a bare guest on the donated frames, HALTs it, RAM_RETURNs, releases the direct memory, DETACHes, ml_detach, exits normally.
 *   MODE_D3: attaches with BIND, donates, exits at once (no BOOT): the app's process_exit handler (ps5_exit.c) returns the table before the kernel frees the app's direct memory.   [after F5]
 *   MODE_D2: attaches with BIND, donates, BOOTs, exits WITH THE GUEST RUNNING on the donated memory: the handler must DEAD + HALT the guest, drop the kernel arena, return the table and audit
 *            (`ps5: ram audit ... CLEAN` in the payload's next ring) before the kernel frees the app's direct memory.   [after F5 and D3]
 * No fork, no exec, no thread.  Bounded; log on TCP 9530; exit only via sceSystemServiceLoadExec("exit").  Arguments by build flags: -DDONATE_MIB=64 -DEXTENT_MIB=16. */
#include <errno.h>
#pragma clang diagnostic ignored "-Wunused-label"
#include <stdint.h>
#include <signal.h>
#include <string.h>
#include <sys/syscall.h>
#include <unistd.h>
#include <ps5/kernel.h>
#include "ps5log.h"
#include "ml_lib.h"
#include "lkl_core_abi.h"
#include "ps5wl_donate.h"

#if !defined(MODE_D1) && !defined(MODE_D2) && !defined(MODE_D3) && !defined(MODE_D4)
#error "define MODE_D1 (donate, BOOT, HALT, return, release, detach), MODE_D3 (BIND, donate, exit) or MODE_D2 (BIND, donate, BOOT, exit with the guest running)"
#endif
#ifndef DONATE_MIB
#define DONATE_MIB 64
#endif
#ifndef DONATE_FLAGS
#define DONATE_FLAGS 2      /* LKL_RAM_F_*: 2 = DMAP (RAM addressed through the DMAP; BOOT fails if the DMAP does not cover it), 4 = KLEAVES */
#endif
#ifndef EXTENT_MIB
#define EXTENT_MIB 16
#endif

int sceSystemServiceLoadExec(const char *path, char *const argv[]);
/* libkernel (declared by Mesa's ps5_sce.h; the SDK stubs exist, its headers do not declare them) */
int32_t sceKernelAllocateDirectMemory(int64_t search_start, int64_t search_end, size_t length, size_t alignment, int memory_type, int64_t *physical_start);
int32_t sceKernelReleaseDirectMemory(int64_t start, size_t length);
int32_t sceKernelMapDirectMemory(void **address, size_t length, int protection, int flags, int64_t direct_start, size_t alignment);
int64_t sceKernelGetDirectMemorySize(void);
int32_t sceKernelAvailableDirectMemorySize(int64_t search_start, int64_t search_end, size_t alignment, int64_t *physical_start, size_t *available);
int32_t sceKernelMunmap(void *address, size_t length);
int ps5wl_probe_boot_bare(unsigned ram_mib);
int ps5wl_probe_halt(void);

#define CORE_ARG_MAGIC 0x3145524f434c4b4cULL
#define STAGE_CONTROL 5u
#define FLAG_ATTACH 0x80u
#define FLAG_BIND 0x100u
#define CTL_SYSCALL 210

/* the recipe's shim: syscall(210, op, args): 0 or -errno */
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

static int sce_alloc(size_t len, size_t align, int64_t *phys)
{
  return sceKernelAllocateDirectMemory(0, sceKernelGetDirectMemorySize(), len, align, PS5WL_DMEM_TYPE_CPU, phys);
}
static int sce_map(void **va, size_t len, int64_t phys, size_t align)
{
  return sceKernelMapDirectMemory(va, len, PS5WL_PROT_CPU_RW, 0, phys, align);
}
static int sce_unmap(void *va, size_t len)
{
  return sceKernelMunmap(va, len);
}
static int sce_release(int64_t phys, size_t len)
{
  return sceKernelReleaseDirectMemory(phys, len);
}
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

/* DMAP-WB rungs: the core switches the DMAP's 1 GiB UC leaves of the donated run to write-back, so the run must be WHOLE, 1 GiB-ALIGNED GiB of physically contiguous direct memory.  Each extent is one
 * GiB allocated with 1 GiB alignment (sceKernelAllocateDirectMemory's alignment argument); the physical address is CHECKED, an unaligned or non-contiguous answer fails before anything is donated. */
#define GIB (1ull << 30)
static int alloc_gib(struct ps5wl_donation *d, unsigned count)
{
  unsigned i;
  int64_t expect = -1;

  memset(d, 0, sizeof(*d));
  if (count == 0 || count > PS5WL_DONATE_MAX_EXTENTS)
    return -EINVAL;
  for (i = 0; i < count; i++) {
    int64_t phys = -1;
    void *va = NULL;
    int r = sce_alloc(GIB, GIB, &phys);

    if (r != 0) {
      ps5log("gib alloc %u/%u failed: 0x%x", i + 1, count, (unsigned)r);
      d->n = i;
      (void)ps5wl_donation_release(&ops, d);
      return -ENOMEM;
    }
    d->ext[i].phys = phys;
    d->ext[i].len = GIB;
    d->ext[i].va = NULL;
    d->n = i + 1;
    d->allocated |= 1u << i;
    ps5log("gib extent %u: phys 0x%llx", i, (unsigned long long)phys);
    if (((uint64_t)phys & (GIB - 1)) != 0 || (expect >= 0 && phys != expect)) {
      ps5log("gib extent %u is not 1 GiB aligned / not contiguous with the previous one (expected 0x%llx): giving up before donating", i, (unsigned long long)expect);
      (void)ps5wl_donation_release(&ops, d);
      return -ENOMEM;
    }
    expect = phys + (int64_t)GIB;
    r = sce_map(&va, GIB, phys, 0x200000);
    if (r != 0 || va == NULL) {
      ps5log("gib map %u failed: 0x%x", i, (unsigned)r);
      (void)ps5wl_donation_release(&ops, d);
      return -ENOMEM;
    }
    d->ext[i].va = va;
    d->mapped |= 1u << i;
    d->total += GIB;
  }
  return 0;
}

int main(void)
{
  int fail = 0, rc;
  uint64_t rdx = 0, rax;
  unsigned char carry = 0;
  static struct ps5wl_donation don;
  syscall(SYS_thr_set_name, -1, "ml-app-donate");
  if (ps5log_init("ml-app-donate", 9530))
    return 1;
#if defined(MODE_D1)
  ps5log("ml-app-dmap D1 (attach|BIND, donate %d MiB DMAP, BOOT, HALT, return, release, DETACH) pid=%d uid=%u", DONATE_MIB, getpid(), getuid());
  const uint64_t flags = FLAG_ATTACH | FLAG_BIND;   /* BOUND: the process-exit handler restores the DMAP before the kernel frees the direct memory, whatever happens to the app */
#elif defined(MODE_D3)
  ps5log("ml-app-donate D3 (attach|BIND, donate %d MiB, exit without BOOT) pid=%d uid=%u", DONATE_MIB, getpid(), getuid());
  const uint64_t flags = FLAG_ATTACH | FLAG_BIND;
#else
  ps5log("ml-app-donate D2 (attach|BIND, donate %d MiB, BOOT, exit WITH the guest running) pid=%d uid=%u", DONATE_MIB, getpid(), getuid());
  const uint64_t flags = FLAG_ATTACH | FLAG_BIND;
#endif
  ps5log("direct memory pool %lld bytes, available %lld", (long long)sceKernelGetDirectMemorySize(), (long long)sce_available());
  rc = ml_attach();
  ps5log("ml_attach rc=%d", rc);
  if (rc) {
    ps5log("Q-D FAIL: attach refused (nothing changed)");
    goto done;
  }
  uint64_t fw_table = ml_fw_table_kernel();
  if (!fw_table) { ps5log("retained firmware table missing or mismatched"); fail = 1; goto detach; }
  rax = ml_dispatch(2, (uint64_t)KERNEL_ADDRESS_TEXT_BASE, STAGE_CONTROL | (flags << 20), fw_table, (uint64_t)getpid(), CORE_ARG_MAGIC, &rdx, &carry);
  ps5log("504 stage 5 CONTROL flags=0x%x: rax=0x%llx rdx=0x%llx carry=%u", (unsigned)flags, (unsigned long long)rax, (unsigned long long)rdx, carry);
  if (carry || (rdx >> 48) != 0x5035 || (rdx & 0xffffff)) {
    fail = 1;
    goto detach;
  }
  rc = alloc_gib(&don, DONATE_MIB / 1024);
  ps5log("allocate + map %d GiB of direct memory as 1 GiB-aligned 1 GiB extents: rc=%d", DONATE_MIB / 1024, rc);
  if (rc) {
    fail = 1;
    goto detach;
  }
  rc = ps5wl_donation_donate_ex(&ops, &don, DONATE_FLAGS);
  ps5log("donate to the core (LKL_CTL_RAM) + unmap this process's views: rc=%d", rc);
  if (rc) {
    fail = 1;
    goto detach;
  }
#ifdef MODE_D3
  ps5log("Q-D D3 ok so far: %d MiB donated, nothing booted; the app now exits BOUND without returning anything (its process_exit handler must return the table)", DONATE_MIB);
  goto done;
#endif
  rc = ps5wl_probe_boot_bare(DONATE_MIB);
  ps5log("BOOT from the app on the donated RAM (%d MiB) + STATE==RUNNING: rc=%d", DONATE_MIB, rc);
  /* a BOOT that failed with an errno cleaned up after itself (no guest); -EIO means BOOT returned 0 but the state was not RUNNING: assume a guest may run */
  int guest_may_run __attribute__((unused)) = rc == 0 || rc == -EIO;
  if (rc)
    fail = 1;
#if defined(MODE_D2) || defined(MODE_D4)
  if (rc)
    goto done;
#ifdef MODE_D4
  ps5log("Q-D D4 ok so far: guest RUNNING on %d MiB of the app's direct memory (pid=%d); the app SIGKILLs ITSELF in 3 s (exact own PID, no external kill): the kernel's process_exit handler must stop the core and return the table", DONATE_MIB, getpid());
  sleep(3);
  kill(getpid(), SIGKILL);
  sleep(5);
  ps5log("Q-D D4 FAIL: still alive after SIGKILL");
  fail = 1;
  goto done;
#endif
  ps5log("Q-D D2 ok so far: guest RUNNING on %d MiB of the app's direct memory; the app now exits WITHOUT halt/return/release; its process_exit handler must stop the core and return the table before the kernel frees the direct memory", DONATE_MIB);
  goto done;
#else
  if (guest_may_run) {
    rc = ps5wl_probe_halt();
    ps5log("HALT (BOUND_BODY, 3000 ms) + STATE==HALTED: rc=%d", rc);
    if (rc)
      fail = 1;
    else
      guest_may_run = 0;
  }
  if (!guest_may_run) {
    rc = ps5wl_donation_return(&ops, &don);
    ps5log("RAM_RETURN + QUERY empty: rc=%d", rc);
    if (rc)
      fail = 1;
    else {
      rc = ps5wl_donation_release(&ops, &don);
      ps5log("release the direct memory: rc=%d", rc);
      if (rc)
        fail = 1;
    }
  } else {
    ps5log("HALT failed: the donated memory is NOT returned or released (the guest may still run on it)");
  }
#endif
detach:
#ifdef MODE_D1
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
  ps5log("Q-D D1 %s: the app donated %d MiB of direct memory, the guest booted on it, halted, the memory came back and was released", fail ? "FAIL" : "PASS", DONATE_MIB);
#endif
done:
  ps5log("EXIT %d", fail);
  ps5log_flush_wait(3000);
  rc = sceSystemServiceLoadExec("exit", NULL);
  ps5log("sceSystemServiceLoadExec(exit) rc=0x%x; shell termination is asynchronous", rc);
  for (;;)
    sleep(1);
}
