# P3 guest images on the FreeBSD tier: reference results (Ia32Exec2)

One boot of each image, 2026-11-20, FreeBSD 14.4 VM (slot 4, 2 vCPU), **PROD blob `build/tlsfix-ro/build/core/lkl-core.bin` sha256 `946e7838b7400f38ef5ec12d3c5f0a5bfe4b08835e47fbd39d208f4a3aa8f233`** (HEAD-era 0d9d6c97a content: no PS5-specific build, no rung-6/i386 patches), loader/`lklctl` built on the VM from `build/tlsfix-ro`. No kernel rebuild, no PS5 contact.
Images: `build/ps5core-p3/root.img` (sha256 `be9a4df6...bd9a8`, PID 1 = `p3_init`) and `root-faults.img` (`a71826c9...3b035b`), copied to the VM and booted read-write on a copy:
`lklctl boot --ram-mib 256 --cmdline "loglevel=7" --disk-rw <copy> --mount-root --root-disk 0 --root-fstype ext4 --init /sbin/init --init-arg /sbin/init --trace`.
Evidence: `artifacts/ps5core/p3-ref-freebsd/` (`root-logs.txt`, `faults-logs.txt` = the core's log ring via `lklctl logs`; `faults-console.txt` = the guest's console (fd 2) via `lklctl console read-out`; `*-trace.jsonl` syscall/process trace; `*-snapshot-core.json`, `*-snapshot-ext-user.json`; `faults-devkmsg-on-logs.txt` = one extra faults boot, see finding 1).

## Results

**root.img (`p3_init`)**: all seven steps ok, PID 1 reached `P3: DONE` 51 ms after boot (guest clock):
```
P3: BEGIN / P3: getpid ok / P3: mmap ok / P3: mprotect ok / P3: munmap ok / P3: clock ok / P3: fork ok / P3: tmpfile ok / P3: DONE
```
`reboot(LINUX_REBOOT_CMD_POWER_OFF)` did not return an error (no `P3: reboot FAIL` line): the trace ends with `linux_process_exit linux_pid 1 requested_wait_status 0`, `snapshot core` has `proc_pid1_exits 1`, `proc_exits 2 = proc_reaped 2` (PID 1 + the fork child), `snapshot tasks` count 0. **The core stays in state 2 (RUNNING) after PID 1 exited** (checked 15 s later: `nkthread 48`, no halt, no `Kernel panic`/`reboot:` line in the ring); `lklctl halt` then ends in state 4 (HALTED), `unload_ok 1`, `nkthread 0`. So the orderly PID 1 exit is "all processes gone, core idle until HALT": the PS5 FINI/HALT path is what stops it. Counters: `vec_syscalls 40`, `vec_page_faults 42`, `vec_exceptions 0`, `vec_ext_errors 0`, `vec_no_task 0`.

**root-faults.img (`p3_faults`)**: runs to `P3F: DONE`, every case `ok`, PID 1 exit as above. Counters: `vec_syscalls 109`, `vec_page_faults 14`, `vec_exceptions 8` (the eight non-#PF traps), `vec_kicks 12`, `vec_int80_served 1`, `proc_pid1_exits 1`.

Expected line per case on this tier (from `faults-console.txt`; `<page>` = the munmap'd/protected page; cr2 of non-#PF cases is the STALE value of the last #PF in the thread, as on Linux):

| case | FreeBSD-tier line | differs from the host-Linux table in `rootfs.md`? |
|---|---|---|
| segv_unmapped | `SIGSEGV signo=11 code=1 addr=<page> trapno=14 err=0x4 cr2=<page>` | no |
| segv_accerr | `SIGSEGV signo=11 code=2 addr=<page> trapno=14 err=0x6 cr2=<page>` | **err 0x6, host 0x7**: the write hit a page that was not present in the native pmap yet (lazy projection: Linux decides ACCERR from the VMA); si_code is the same. PS5 will show 0x6 or 0x7 depending on prior residency; accept both |
| fpe_idiv0 | `SIGFPE signo=8 code=1 addr=<rip> trapno=0 err=0x0` | no |
| ill_ud2 | `SIGILL signo=4 code=2 addr=<rip> trapno=6 err=0x0` | no |
| trap_int3 | `SIGTRAP signo=5 code=128 addr=0x0 trapno=3 err=0x0` | no |
| gp_noncanon | `SIGSEGV signo=11 code=128 addr=0x0 trapno=13 err=0x0` | no (the core's explicit #GP remap) |
| usr1_self | `SIGUSR1 signo=10 code=0 addr=0x1 trapno=13 err=0x0` | trapno/addr are stale/junk (documented as not meaningful) |
| ss_noncanon | `SIGBUS signo=7 code=2 addr=<rip> trapno=12 err=0x0` | **code 2 / addr = rip, host code 128 / addr 0**: FreeBSD passes its BUS_ADRERR + rip through for #SS (the known note in `docs/ps5_ad/e27.md` 7.2); the test accepts it (SIGBUS) |
| single_step | `SIGTRAP signo=5 code=2 addr=<rip after nop> trapno=1 err=0x0` | no |
| int80 | `P3F: int80 served eax=0x1` | same as the host (served); **on the PS5 `int $0x80` is a #GP (gate DPL 0, no ia32 stub): expect SIGSEGV code 128 / `P3F: int80 ok`**, unless the i386 patch (`artifacts/ps5core/i386-int80-core-vs-HEAD.patch`) is applied |
| x87_div0 | `SIGFPE signo=8 code=3 addr=<rip of fwait> trapno=16 err=0x0` | no |
| sse_div0 | `SIGFPE signo=8 code=3 addr=<rip of divss> trapno=19 err=0x0` | no |
| sigbus_eof | `SIGBUS signo=7 code=2 addr=<page 1> trapno=14 err=0x4 cr2=<page 1>` | no (the 1-byte file in `/tmp` was creatable) |

Kernel-side lines in the core ring for the same faults (ring lines of the Linux guest kernel, useful next to the PS5 ring): `ext_user_pid1_signal signo=<n> code=<c> addr=... rip=... rsp=...` for each of the 13 signals, `init[1]: segfault at ... error 4|6`, `traps: init[1] trap <n> ip:... error:0` with n = 0, 6, 3, 13, 12, 1, 16 for the non-#PF cases. The FreeBSD-side `ksiginfo` / `trapframe` values themselves are not exported by the harness (the trace ring has no FAULT records unless a task dies of the fault); `vec_exceptions 8`, `vec_page_faults 14` and the `ext_user_pid1_signal` lines are what the core hands to Linux, i.e. what `docs/ps5_ad/e27.md` section 8 predicted (rows 1-5, 8, 13).

## Findings

1. **`/dev/kmsg` is rate-limited by the guest kernel (printk.devkmsg=ratelimit): the faults image loses lines in the log ring.** `faults-logs.txt` shows only the first 10 `P3F:` lines (BEGIN ... `segv_unmapped ok`); everything after is missing from the ring although the program runs on (the console fd 2 has all 34 lines). With `--cmdline "loglevel=7 printk.devkmsg=on"` (one extra boot, `faults-devkmsg-on-logs.txt`) all 34 `P3F:` lines are in the ring. **The PS5 BOOT cmdline for root-faults.img must carry `printk.devkmsg=on`** (or the harness must read the guest console, not the ring). `p3_init` writes 9 lines and is unaffected.
2. 16 MiB images: mount ok (`EXT4-fs (vda): mounted filesystem 50533350-... r/w without journal`), `/tmp` writes work (tmpfile step), nothing needs more space. The programs behave (all steps ok, no stray signals, PID 1 never crashed).
3. No bug in the images or programs found. `p3_init` / `p3_faults` run as `/sbin/init`; the kernel logs `Run /init as init process` (the core's `--init` path), not `/sbin/init`: cosmetic.
4. After PID 1 exits the core does NOT halt by itself (state RUNNING, 0 tasks): any PS5 run script must follow with FINI/HALT and must not wait for a state change.
