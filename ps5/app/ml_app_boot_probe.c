/* SPDX-License-Identifier: GPL-3.0-or-later
 * Stage-A gates G1/G2 (Ps5Core's suggestion, user rule 2026-11-20): the FOREGROUND APP attaches to the core the plain payload INIT'd and PREPAREd, BOOTs a bare guest from the app
 * (kthreads only, inside the existing kproc `lkl`), and either
 *   MODE_G1: HALTs it, DETACHes, ml_detach, exits normally   (then the payload re-inits: FINI of a prepared, HALTED core), or
 *   MODE_G2: attaches with BIND and exits WITH THE GUEST RUNNING (the app's process_exit handler must stop the core inside the app's exit1; the payload's next re-init shows it in ring0).
 *   MODE_G2A: BIND, BOOT, HALT, exit (the handler has nothing to stop). MODE_G2B: BIND, exit at once (no BOOT).  Both narrow the FINI-after-bound-exit crash seen in G2.
 * No fork, no exec, no thread, no allocation by the app.  Bounded; log on TCP 9530; exit only via sceSystemServiceLoadExec("exit"). */
#include <errno.h>
#include <stdint.h>
#include <string.h>
#include <sys/syscall.h>
#include <unistd.h>
#include <ps5/kernel.h>
#include "ps5log.h"
#include "ml_lib.h"
#include "lkl_core_abi.h"

#if !defined(MODE_G1) && !defined(MODE_G2) && !defined(MODE_G2A) && !defined(MODE_G2B)
#error "define MODE_G1, MODE_G2, MODE_G2A (BIND, BOOT, HALT, exit) or MODE_G2B (BIND, exit, no BOOT)"
#endif
#if defined(MODE_G2A) || defined(MODE_G2B)
#define MODE_G2_FAMILY
#endif

int sceSystemServiceLoadExec(const char *path, char *const argv[]);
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

int main(void)
{
  int fail = 0, rc;
  uint64_t rdx = 0, rax;
  unsigned char carry = 0;
  syscall(SYS_thr_set_name, -1, "ml-app-boot");
  if (ps5log_init("ml-app-boot", 9530))
    return 1;
#if defined(MODE_G1)
  ps5log("ml-app-boot G1 (attach, BOOT, HALT, DETACH) pid=%d uid=%u", getpid(), getuid());
#elif defined(MODE_G2A)
  ps5log("ml-app-boot G2A (attach|BIND, BOOT, HALT, exit) pid=%d uid=%u", getpid(), getuid());
#elif defined(MODE_G2B)
  ps5log("ml-app-boot G2B (attach|BIND, exit at once) pid=%d uid=%u", getpid(), getuid());
#else
  ps5log("ml-app-boot G2 (attach|BIND, BOOT, exit WITH the guest running) pid=%d uid=%u", getpid(), getuid());
#endif
  rc = ml_attach();
  ps5log("ml_attach rc=%d", rc);
  if (rc) {
    ps5log("Q-B FAIL: attach refused (nothing changed)");
    goto done;
  }
#ifdef MODE_G1
  const uint64_t flags = FLAG_ATTACH;
#else
  const uint64_t flags = FLAG_ATTACH | FLAG_BIND;
#endif
  uint64_t fw_table = ml_fw_table_kernel();
  if (!fw_table) { ps5log("retained firmware table missing or mismatched"); fail = 1; goto detach; }
  rax = ml_dispatch(2, (uint64_t)KERNEL_ADDRESS_TEXT_BASE, STAGE_CONTROL | (flags << 20), fw_table, (uint64_t)getpid(), CORE_ARG_MAGIC, &rdx, &carry);
  ps5log("504 stage 5 CONTROL flags=0x%x: rax=0x%llx rdx=0x%llx carry=%u", (unsigned)flags, (unsigned long long)rax, (unsigned long long)rdx, carry);
  if (carry || (rdx >> 48) != 0x5035 || (rdx & 0xffffff)) {
    fail = 1;
    goto detach;
  }
#ifdef MODE_G2B
  ps5log("Q-B G2B ok so far: attached with BIND, nothing booted; the app now exits");
  goto done;
#endif
  rc = ps5wl_probe_boot_bare(64);
  ps5log("BOOT from the app (bare, 64 MiB) + STATE==RUNNING: rc=%d", rc);
  if (rc) {
    fail = 1;
#ifdef MODE_G1
    goto detach;
#else
    goto done;
#endif
  }
#ifdef MODE_G1
  rc = ps5wl_probe_halt();
  ps5log("HALT (BOUND_BODY, 3000 ms) + STATE==HALTED: rc=%d", rc);
  if (rc)
    fail = 1;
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
  ps5log("Q-B G1 %s: the app BOOTed a bare guest inside the payload's kproc, halted it, detached", fail ? "FAIL" : "PASS");
#elif defined(MODE_G2A)
  rc = ps5wl_probe_halt();
  ps5log("HALT (BOUND_BODY, 3000 ms) + STATE==HALTED: rc=%d", rc);
  if (rc)
    fail = 1;
detach:
  ps5log("Q-B G2A %s so far: guest HALTED, the app now exits bound (no detach)", fail ? "FAIL" : "ok");
#else
detach:
  ps5log("Q-B G2 %s so far: guest RUNNING, the app now exits WITHOUT halt/detach; its process_exit handler must stop the core inside exit1", fail ? "FAIL" : "ok");
#endif
done:
  ps5log("EXIT %d", fail);
  ps5log_flush_wait(3000);
  rc = sceSystemServiceLoadExec("exit", NULL);
  ps5log("sceSystemServiceLoadExec(exit) rc=0x%x; shell termination is asynchronous", rc);
  for (;;)
    sleep(1);
}
