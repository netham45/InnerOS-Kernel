/* SPDX-License-Identifier: GPL-3.0-or-later
 * Q-L2 10.60-only probe: READ-ONLY kernel access from inside the hbldr-launched foreground app.
 * These historical data offsets have not been table-bound. Refuse another firmware before reading them.
 * Bounded diagnostic ELF for ps5_wayland's launcher (`launcher/test.sh --diagnostic-elf` flow, log on TCP 9530): no fork, no VideoOut,
 * no kernel write, no module; ends with sceSystemServiceLoadExec("exit") (the only legal foreground exit, PS5-DEV-GUIDE rule 3). */
#include <stdint.h>
#include <sys/syscall.h>
#include <unistd.h>
#include <ps5/kernel.h>
#include "ps5log.h"

int sceSystemServiceLoadExec(const char *path, char *const argv[]);

/* data offsets of the retail 10.60 profile (loader_core_mode1060.inc: CORE_DATA_*), read-only */
#define DATA_HZ 0x37a4030UL
#define DATA_MP_NCPUS 0x3b73d1cUL
#define DATA_TICKS 0x3c4b1b8UL
#define ALLPROC_OFFSET 0x3425d70UL

int main(void)
{
  syscall(SYS_thr_set_name, -1, "ml-app-probe");
  if (ps5log_init("ml-app-probe", 9530))
    return 1;
  ps5log("ml-app-probe pid=%d uid=%u euid=%u", getpid(), getuid(), geteuid());
  const uint32_t fw = kernel_get_fw_version();
  ps5log("kernel_get_fw_version=0x%x (want 0x10600006)", fw);
  if (fw != 0x10600006U) {
    ps5log("Q-L2 UNSUPPORTED: this diagnostic uses only 10.60 data offsets");
    ps5log("EXIT 1");
    ps5log_flush_wait(3000);
    sceSystemServiceLoadExec("exit", NULL);
    for (;;) sleep(1);
  }
  ps5log("KERNEL_ADDRESS_DATA_BASE=0x%lx ALLPROC=0x%lx (allproc-DATA_BASE=0x%lx, want 0x%lx)", (unsigned long)KERNEL_ADDRESS_DATA_BASE,
         (unsigned long)KERNEL_ADDRESS_ALLPROC, (unsigned long)(KERNEL_ADDRESS_ALLPROC - KERNEL_ADDRESS_DATA_BASE), ALLPROC_OFFSET);
  const intptr_t proc = kernel_get_proc(getpid());
  ps5log("kernel_get_proc(self)=0x%lx", (unsigned long)proc);
  uint64_t head = 0;
  int rc = kernel_copyout(KERNEL_ADDRESS_ALLPROC, &head, sizeof(head));
  ps5log("copyout(allproc) rc=%d first proc=0x%lx", rc, (unsigned long)head);
  uint32_t hz = 0, ncpu = 0, ticks = 0;
  const int rc_hz = kernel_copyout(KERNEL_ADDRESS_DATA_BASE + DATA_HZ, &hz, sizeof(hz));
  const int rc_n = kernel_copyout(KERNEL_ADDRESS_DATA_BASE + DATA_MP_NCPUS, &ncpu, sizeof(ncpu));
  const int rc_t = kernel_copyout(KERNEL_ADDRESS_DATA_BASE + DATA_TICKS, &ticks, sizeof(ticks));
  ps5log("copyout hz rc=%d value=%u | mp_ncpus rc=%d value=%u | ticks rc=%d value=%u", rc_hz, hz, rc_n, ncpu, rc_t, ticks);
  uint64_t self_head = 0;
  const int rc_p = proc ? kernel_copyout(proc, &self_head, sizeof(self_head)) : -1;
  ps5log("copyout(self proc +0 = p_list.le_next) rc=%d value=0x%lx", rc_p, (unsigned long)self_head);
  const int ok = fw == 0x10600006U && proc && !rc && !rc_hz && !rc_n && !rc_t && !rc_p && hz && ncpu;
  ps5log("Q-L2 %s: kernel read access inside the foreground app", ok ? "PASS" : "FAIL");
  ps5log("EXIT %d", ok ? 0 : 1);
  ps5log_flush_wait(3000);
  const int exit_rc = sceSystemServiceLoadExec("exit", NULL);
  ps5log("sceSystemServiceLoadExec(exit) rc=0x%x; shell termination is asynchronous", exit_rc);
  for (;;)
    sleep(1);
}
