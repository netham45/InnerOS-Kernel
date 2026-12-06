/* SPDX-License-Identifier: GPL-3.0-or-later
 * Stage-A gate (docs/PS5_WAYLAND_VENUS_PULSE_PLAN.md 6.2, user rule 2026-11-20): the FOREGROUND APP only ATTACHES to a module that the plain-payload loader
 * (system area) installed and left ACTIVE. No fork, no thread, no process creation, no kernel allocation by the app.
 * Sequence: ml_attach -> 504 core stage 5 (CONTROL) with the ATTACH flag (no INIT/BOOT/kproc: the core installs its ctl vector + syscall 210 on this process) -> syscall(210) STATE
 * -> syscall(210) DETACH (core hands the loader's clone vector back) -> ml_detach -> LoadExec("exit"). Bounded; log on TCP 9530. */
#include <stdint.h>
#include <string.h>
#include <sys/syscall.h>
#include <unistd.h>
#include <ps5/kernel.h>
#include "ps5log.h"
#include "ml_lib.h"

int sceSystemServiceLoadExec(const char *path, char *const argv[]);

#define CORE_ARG_MAGIC 0x3145524f434c4b4cULL   /* "LKLCORE1" */
#define STAGE_CONTROL 5u                         /* Ps5Core: stage 5 = attach to the existing (INIT'd) core, controller steps only */
#define STAGE_FLAG_ATTACH 0x80u                  /* rdx = stage | MiB << 8 | flags << 20 (Ps5Core ps5_abi.h PS5_STAGE_F_ATTACH) */
#define CTL_SYSCALL 210

static uint64_t sys210(uint64_t op, void *buf, unsigned char *carry)
{
  register uint64_t rax __asm__("rax") = CTL_SYSCALL;
  register uint64_t rdi __asm__("rdi") = op;
  register uint64_t rsi __asm__("rsi") = (uint64_t)(uintptr_t)buf;
  register uint64_t rdx __asm__("rdx") = 0;
  unsigned char cf;
  __asm__ volatile("syscall\n\tsetc %[cf]" : "+a"(rax), "+D"(rdi), "+S"(rsi), "+d"(rdx), [cf] "=qm"(cf) : : "rcx", "r8", "r9", "r10", "r11", "memory", "cc");
  *carry = cf;
  return rax;
}

int main(void)
{
  int fail = 0;
  syscall(SYS_thr_set_name, -1, "ml-app-attach");
  if (ps5log_init("ml-app-attach", 9530))
    return 1;
  ps5log("ml-app-attach pid=%d uid=%u", getpid(), getuid());
  int rc = ml_attach();
  ps5log("ml_attach rc=%d", rc);
  if (rc) {
    ps5log("Q-A FAIL: attach refused (nothing changed)");
    goto done;
  }
  uint64_t rdx = 0;
  unsigned char carry = 0;
  uint64_t fw_table = ml_fw_table_kernel();
  if (!fw_table) {
    ps5log("Q-A FAIL: retained firmware table missing or mismatched");
    fail = 1;
    goto detach;
  }
  uint64_t rax = ml_dispatch(2 /* hello */, (uint64_t)KERNEL_ADDRESS_TEXT_BASE, STAGE_CONTROL | ((uint64_t)STAGE_FLAG_ATTACH << 20), fw_table,
                             (uint64_t)getpid(), CORE_ARG_MAGIC, &rdx, &carry);
  ps5log("504 core stage 5 (CONTROL) + ATTACH: rax=0x%llx rdx=0x%llx carry=%u", (unsigned long long)rax, (unsigned long long)rdx, carry);
  if (carry || (rdx >> 48) != 0x5035 || (rdx & 0xffffff))
    fail = 1;
  if (!fail) {
    uint8_t state[0x28];
    memset(state, 0, sizeof(state));
    state[0] = 0x28;
    uint64_t e = sys210(4 /* STATE */, state, &carry);
    uint32_t st;
    memcpy(&st, state + 8, 4);
    ps5log("syscall 210 STATE: rax=%llu carry=%u state=%u", (unsigned long long)e, carry, st);
    if (carry || e)
      fail = 1;
    uint8_t detach[16];
    memset(detach, 0, sizeof(detach));
    detach[0] = 0x10;
    e = sys210(15 /* DETACH */, detach, &carry);
    uint32_t was;
    memcpy(&was, detach + 8, 4);
    ps5log("syscall 210 DETACH: rax=%llu carry=%u was_attached=%u", (unsigned long long)e, carry, was);
    if (carry || e || !was)
      fail = 1;
  }
detach:
  rc = ml_detach();
  ps5log("ml_detach rc=%d", rc);
  if (rc)
    fail = 1;
  ps5log("Q-A %s: the app attached, drove the core through 504 and syscall 210, and detached", fail ? "FAIL" : "PASS");
done:
  ps5log("EXIT %d", fail);
  ps5log_flush_wait(3000);
  const int exit_rc = sceSystemServiceLoadExec("exit", NULL);
  ps5log("sceSystemServiceLoadExec(exit) rc=0x%x; shell termination is asynchronous", exit_rc);
  for (;;)
    sleep(1);
}
