/* SPDX-License-Identifier: GPL-3.0-or-later
 * P3-10 (docs/ps5_p3/spawn.md, Ps5Core): the FOREGROUND APP attaches (stage 5 ATTACH|BIND) to the core the payload PREPAREd, BOOTs the SPAWN image (PID 1 = p3_spawn_init, stays alive), waits for
 * `P3S: init up`, then creates a SECOND Linux process through the core (LKL_CTL_SPAWN with the console relay, LKL_CTL_WAIT, LKL_CTL_CONSOLE: ps5/app/ps5wl_boot_spawn.c), prints everything,
 * HALTs, DETACHes and exits.  Bounded; log on TCP 9530; exit only via LoadExec("exit").  PASS = spawn pid > 0, Linux errno 0, exit status 7, console output has `P3S: hello`. */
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

#define TAG "P3-10"
#define ROOT_IMG "/data/lkl/root-spawn.img"
#define LOG_FILE "/data/lkl/log-P3-10.txt"

int sceSystemServiceLoadExec(const char *path, char *const argv[]);
int ps5wl_probe_boot_root(const char *path, unsigned ram_mib, int mode);
int ps5wl_probe_log(char *out, unsigned cap);
int ps5wl_probe_halt(void);
int ps5wl_probe_spawn_sequence(const char *path, const char *arg, unsigned *out_pid, int *out_errno, int *out_status, char *out, unsigned cap, unsigned timeout_ms);

#define CORE_ARG_MAGIC 0x3145524f434c4b4cULL
#define STAGE_CONTROL 5u
#define FLAG_ATTACH 0x80u
#define FLAG_BIND 0x100u
#define ROOT_MODE_INIT 3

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
static char spawn_out[8192];

int main(void)
{
  int fail = 0, rc, waited;
  uint64_t rdx = 0, rax;
  unsigned char carry = 0;
  unsigned pid = 0;
  int lerrno = 0, status = 0;
  syscall(SYS_thr_set_name, -1, "ml-app-spawn");
  if (ps5log_init("ml-app-spawn", 9530))
    return 1;
  ps5log("ml-app-spawn " TAG " pid=%d uid=%u image %s", getpid(), getuid(), ROOT_IMG);
  rc = ml_attach();
  ps5log("ml_attach rc=%d", rc);
  if (rc) {
    ps5log("Q-S " TAG " FAIL: attach refused (nothing changed)");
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
  rc = ps5wl_probe_boot_root(ROOT_IMG, 64, ROOT_MODE_INIT);
  ps5log("BOOT " TAG " (root disk %s, 64 MiB, PID 1 = p3_spawn_init): rc=%d", ROOT_IMG, rc);
  if (rc) {                                   /* the host log ring has the reason (`lkl-host: shmem_init ... failed step=N`, `RAM headroom probe`, ...): print it whole */
    int n = ps5wl_probe_log(guest_log, sizeof(guest_log));
    char *line = guest_log;
    ps5log("BOOT failed: host/kernel log %d bytes follow", n);
    while (n > 0 && *line) {
      char *eol = strchr(line, '\n');
      if (eol)
        *eol = 0;
      ps5log("BOOTLOG| %.200s", line);
      if (!eol)
        break;
      line = eol + 1;
    }
    fail = 1;
    goto halt;
  }
  for (waited = 0; waited < 100; ++waited) {          /* up to 10 s for PID 1 to log `P3S: init up` */
    struct timespec ts = { 0, 100 * 1000 * 1000 };
    rc = ps5wl_probe_log(guest_log, sizeof(guest_log));
    if (rc > 0 && strstr(guest_log, "P3S: init up"))
      break;
    nanosleep(&ts, NULL);
  }
  ps5log("waited %d x 100 ms for `P3S: init up`: %s", waited, waited < 100 ? "found" : "NOT found (continuing)");
  rc = ps5wl_probe_spawn_sequence("/sbin/p3_hello", "proof", &pid, &lerrno, &status, spawn_out, sizeof(spawn_out), 10000);
  ps5log("SPAWN /sbin/p3_hello: sequence rc=%d pid=%u linux_errno=%d raw_status=0x%x (exit code %d, signal %d)", rc, pid, lerrno, (unsigned)status, (status >> 8) & 0xff, status & 0x7f);
  {
    char *line = spawn_out;
    while (*line) {
      char *eol = strchr(line, '\n');
      if (eol)
        *eol = 0;
      ps5log("CON| %.200s", line);
      if (!eol)
        break;
      line = eol + 1;
    }
  }
  if (rc)
    fail = 1;
  rc = ps5wl_probe_log(guest_log, sizeof(guest_log));
  ps5log("guest kernel log: %d bytes", rc);
  if (rc > 0) {
    int out = open(LOG_FILE, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    char *line = guest_log;
    unsigned lines = 0;
    if (out >= 0) {
      (void)write(out, guest_log, (size_t)rc);
      close(out);
    }
    while (*line && lines < 2000) {
      char *eol = strchr(line, '\n');
      if (eol)
        *eol = 0;
      if (strstr(line, "P3S") || strstr(line, "I/O error") || strstr(line, "Kernel panic") || strstr(line, "BUG") || strstr(line, "EXT4-fs"))
        ps5log("LOG| %.200s", line);
      ++lines;
      if (!eol)
        break;
      line = eol + 1;
    }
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
  ps5log("Q-S " TAG " %s", fail ? "FAIL" : "PASS");
done:
  ps5log("EXIT %d", fail);
  ps5log_flush_wait(3000);
  rc = sceSystemServiceLoadExec("exit", NULL);
  ps5log("sceSystemServiceLoadExec(exit) rc=0x%x", rc);
  for (;;)
    sleep(1);
}
