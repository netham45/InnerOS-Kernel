/* SPDX-License-Identifier: GPL-3.0-or-later
 * P3 ladder rungs L1a/L1b (docs/ps5_p3/ladder.md, Ps5Core): the FOREGROUND APP attaches (stage 5 ATTACH|BIND) to the core the payload PREPAREd, BOOTs with a REAL root disk image
 * (ps5/app/ps5wl_boot_root.c: MODE_L1A = disk added read-only, no root mount, no init; MODE_L1B = read-only ext4 root mount, no init), prints the guest kernel log (body.log + a file),
 * HALTs, DETACHes and exits.  No fork/exec/thread/allocation by the app.  Bounded; log on TCP 9530; exit only via LoadExec("exit").
 * PASS = BOOT rc 0 RUNNING, the log has the virtio_blk capacity line (and, for L1B, the ro ext4 root mount), NO "I/O error". */
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <string.h>
#include <time.h>
#include <sys/syscall.h>
#include <unistd.h>
#include <ps5/kernel.h>
#include "ps5log.h"
#include "ml_lib.h"
#include "lkl_core_abi.h"

#if !defined(MODE_L1A) && !defined(MODE_L1B) && !defined(MODE_L1C) && !defined(MODE_L2) && !defined(MODE_L2F)
#error "define MODE_L1A, MODE_L1B or MODE_L1C (read-write ext4 root of the SCRATCH image, no init)"
#endif
#if defined(MODE_L1A)
#define ROOT_MODE 0
#define TAG "L1a"
#define ROOT_IMG "/data/lkl/root.img"
#elif defined(MODE_L1B)
#define ROOT_MODE 1
#define TAG "L1b"
#define ROOT_IMG "/data/lkl/root.img"
#elif defined(MODE_L1C)
#define ROOT_MODE 2
#define TAG "L1c"
#define ROOT_IMG "/data/lkl/root-scratch.img"
#elif defined(MODE_L2F)
#define ROOT_MODE 3
#define TAG "L2f"
#define ROOT_IMG "/data/lkl/root-faults.img"
#else
#define ROOT_MODE 3
#define TAG "L2"
#define ROOT_IMG "/data/lkl/root-l2.img"
#endif

int sceSystemServiceLoadExec(const char *path, char *const argv[]);
int ps5wl_probe_boot_root(const char *path, unsigned ram_mib, int mode);
int ps5wl_probe_log(char *out, unsigned cap);
int ps5wl_probe_halt(void);
int ps5wl_probe_wait_stopped(unsigned ms);

#define CORE_ARG_MAGIC 0x3145524f434c4b4cULL
#define STAGE_CONTROL 5u
#define FLAG_ATTACH 0x80u
#define FLAG_BIND 0x100u
#define LOG_FILE "/data/lkl/log-" TAG ".txt"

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

static char guest_log[262144];

int main(void)
{
  int fail = 0, rc;
  uint64_t rdx = 0, rax;
  unsigned char carry = 0;
  syscall(SYS_thr_set_name, -1, "ml-app-root");
  if (ps5log_init("ml-app-root", 9530))
    return 1;
  ps5log("ml-app-root " TAG " pid=%d uid=%u image %s", getpid(), getuid(), ROOT_IMG);
  rc = ml_attach();
  ps5log("ml_attach rc=%d", rc);
  if (rc) {
    ps5log("Q-L " TAG " FAIL: attach refused (nothing changed)");
    fail = 1;
    goto done;
  }
  uint64_t fw_table = ml_fw_table_kernel();
  if (!fw_table) { ps5log("retained firmware table missing or mismatched"); fail = 1; goto detach; }
  rax = ml_dispatch(2, (uint64_t)KERNEL_ADDRESS_TEXT_BASE, STAGE_CONTROL | ((uint64_t)(FLAG_ATTACH | FLAG_BIND) << 20), fw_table, (uint64_t)getpid(), CORE_ARG_MAGIC, &rdx, &carry);
  ps5log("504 stage 5 CONTROL ATTACH|BIND: rax=0x%llx rdx=0x%llx carry=%u", (unsigned long long)rax, (unsigned long long)rdx, carry);
  if (carry || (rdx >> 48) != 0x5035 || (rdx & 0xffffff)) {
    fail = 1;
    goto detach;
  }
  rc = ps5wl_probe_boot_root(ROOT_IMG, 64, ROOT_MODE);
  ps5log("BOOT " TAG " (root disk %s, 64 MiB): rc=%d", ROOT_IMG, rc);
  if (rc) {
    int n = ps5wl_probe_log(guest_log, sizeof(guest_log));
    ps5log("BOOT failed: log %d bytes", n);
    if (n > 0) {
      char *line = guest_log;
      while (*line) {
        char *eol = strchr(line, '\n');
        if (eol)
          *eol = 0;
        ps5log("BOOTLOG| %.200s", line);
        if (!eol)
          break;
        line = eol + 1;
      }
    }
    fail = 1;
    goto halt;
  }
#ifdef MODE_L2
  rc = ps5wl_probe_wait_stopped(30000);
  ps5log("L2: waited for PID 1 to power the guest off: core state %d (2 RUNNING, 3 HALTING, 4 HALTED, 5 DEAD)", rc);
#endif
#ifdef MODE_L2F
  {   /* P3-9 fault delivery: the core stays RUNNING after init's POWER_OFF; poll for DONE or a bounded LOOP verdict, then read the log. */
    int waited;
    for (waited = 0; waited < 120; ++waited) {
      struct timespec ts = { 0, 100 * 1000 * 1000 };
      rc = ps5wl_probe_log(guest_log, sizeof(guest_log));
      if (rc > 0 && (strstr(guest_log, "P3F: DONE") || strstr(guest_log, "P3F: LOOP")))
        break;
      nanosleep(&ts, NULL);
    }
    ps5log("L2f: waited %d x 100 ms for `P3F: DONE` or `P3F: LOOP`: %s", waited, rc > 0 && (strstr(guest_log, "P3F: DONE") || strstr(guest_log, "P3F: LOOP")) ? "found" : "NOT found");
  }
#endif
  rc = ps5wl_probe_log(guest_log, sizeof(guest_log));
  ps5log("guest kernel log: %d bytes", rc);
  if (rc > 0) {
    int out = open(LOG_FILE, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    char *line = guest_log;
    unsigned lines = 0;
    int blk = 0, ioerr = 0, ext4 = 0, p3 = 0;
    if (out >= 0) {
      (void)write(out, guest_log, (size_t)rc);
      close(out);
    }
    while (*line && lines < 2000) {
      char *eol = strchr(line, '\n');
      if (eol)
        *eol = 0;
      if (strstr(line, "virtio_blk") || strstr(line, "vda") || strstr(line, "EXT4") || strstr(line, "ext4") || strstr(line, "VFS") || strstr(line, "I/O error") || strstr(line, "P3:") || strstr(line, "P3F") ||
          strstr(line, "blk_update") || strstr(line, "Kernel panic") || strstr(line, "BUG"))
        ps5log("LOG| %.200s", line);
      if (strstr(line, "virtio_blk virtio0: [vda]"))
        blk = 1;
      if (strstr(line, "P3:") && strstr(line, "ok"))
        p3 = 1;
      if (strstr(line, "I/O error") || strstr(line, "blk_update_request"))
        ioerr = 1;
      if (strstr(line, "EXT4-fs (vda): mounted") || strstr(line, "VFS: Mounted root (ext4 filesystem)"))
        ext4 = 1;
      ++lines;
      if (!eol)
        break;
      *eol = '\n';
      line = eol + 1;
    }
    ps5log("log scan: virtio_blk capacity line=%d ext4 root mounted=%d P3 ok line=%d I/O error=%d", blk, ext4, p3, ioerr);
    if (!blk || ioerr)
      fail = 1;
#if defined(MODE_L1B) || defined(MODE_L1C) || defined(MODE_L2) || defined(MODE_L2F)
    if (!ext4)
      fail = 1;
#endif
#ifdef MODE_L2
    if (!p3)
      fail = 1;
#endif
#ifdef MODE_L2F
    if (!strstr(guest_log, "P3F: DONE") && !strstr(guest_log, "P3F: LOOP"))
      fail = 1;
#endif
  } else {
    fail = 1;
  }
halt:
  rc = ps5wl_probe_halt();
  ps5log("HALT + STATE==HALTED: rc=%d", rc);
  if (rc)
    fail = 1;
detach:
  {
    uint8_t detach_args[16];
    memset(detach_args, 0, sizeof(detach_args));
    detach_args[0] = 0x10;
    int e = ps5wl_core_ctl(15, detach_args);
    ps5log("ctl DETACH: rc=%d", e);
    if (e)
      fail = 1;
    rc = ml_detach();
    ps5log("ml_detach rc=%d", rc);
    if (rc)
      fail = 1;
  }
  ps5log("Q-L " TAG " %s", fail ? "FAIL" : "PASS");
done:
  ps5log("EXIT %d", fail);
  ps5log_flush_wait(3000);
  rc = sceSystemServiceLoadExec("exit", NULL);
  ps5log("sceSystemServiceLoadExec(exit) rc=0x%x", rc);
  for (;;)
    sleep(1);
}
