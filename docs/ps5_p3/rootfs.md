# P3 root image: the first Linux user program on the PS5 core

Owner: Ps5Core / P3Image. Status: **offline**. Nothing here has touched a console; the host test below is the only run.
Evidence labels: **host-proven** (ran in this repo's host test), **source-proven** (read in the named source file), **inferred**
(not observed; stated as an expectation).

## What is built

`tools/ps5-p3-rootfs.py` compiles two freestanding static x86-64 Linux ELFs (no libc, raw `syscall`, entry `_start`) and puts one of
them at `/sbin/init` of an ext4 image:

| File | Source | Size (host build) | Role |
|---|---|---|---|
| `build/ps5core-p3/p3_init` | `fixtures/ps5/p3_init.c` | 4144 B | PID 1 smoke program (steps below) |
| `build/ps5core-p3/p3_faults` | `fixtures/ps5/p3_faults.c` | 5664 B | PID 1 fault/signal exerciser for the E27/trap tests |
| `build/ps5core-p3/root.img` | `--init init` (default) | 16 MiB | root disk with `p3_init` |
| `build/ps5core-p3/root-faults.img` | `--init faults` | 16 MiB | root disk with `p3_faults` |

Compile flags: `-O1 -static -nostdlib -ffreestanding -fno-stack-protector -fno-builtin -mgeneral-regs-only -fno-asynchronous-unwind-tables
-fcf-protection=none -Wl,--build-id=none -Wl,-z,noexecstack -Wl,-z,noseparate-code -s`. Result (host-proven, `readelf`): ET_EXEC, two
PT_LOAD segments (R+X text+rodata at 0x400000, RW data/bss at 0x401e00) plus GNU_STACK, no INTERP, no DYNAMIC, `readelf -d` empty. No
SSE/FPU registers are used (`-mgeneral-regs-only`), so a trap test never depends on FPU state.

Image tree (host-proven by the test through `debugfs`; every inode uid/gid 0, every timestamp 2023-11-14 15:13:20 UTC = epoch 1700000000):

```
/            0755  lost+found 0700 (mke2fs)
/sbin        0755
/sbin/init   0755  the static ELF (byte-identical to build/ps5core-p3/p3_<init>)
/dev /run /mnt  0755 | /proc /sys  0555 | /tmp  1777 | /root  0700     (all empty)
```

ext4, label `PS5P3`, 4 KiB blocks, **no journal**, features pinned by a generated `mke2fs-p3.conf`
(`ext_attr dir_index filetype sparse_super large_file extent huge_file flex_bg dir_nlink extra_isize metadata_csum`; the core kernel config has
`CONFIG_EXT4_FS=y`, `CRYPTO_CRC32C=y`, `LIBCRC32C=y`, source-proven in `config/mn-kernel.config`; the config actually used for the PS5 blob was not checked here). Size default 16 MiB, `--size-mib N`
(>= 8) changes it; the size is always a multiple of 512 (the BOOT ABI requires it).

Determinism (host-proven: two builds with a 1.2 s gap give the same sha256): fixed uuid `50533350-3350-4533-8050-533350335033`, hash seed
`50533351-3351-4533-8051-533350335033`, pinned `mke2fs.conf`, staged mtimes set to the epoch, and a generated `LD_PRELOAD` shim
(`p3_faketime.so`, built by the tool) that pins `time()/gettimeofday()/clock_gettime()` for `mke2fs`/`debugfs` because e2fsprogs 1.47.0 ignores
`E2FSPROGS_FAKE_TIME`/`SOURCE_DATE_EPOCH` for the superblock and the inode times. `mke2fs -d` copies owners and ctime/atime from the staged files,
so the tool rewrites uid, gid, atime, ctime, mtime, crtime of every inode with `debugfs -w` afterwards. No root, no `fakeroot`, no loop mount.

Validation done by the tool on every build: `e2fsck -fn` (must exit 0) and `debugfs -R 'ls -l /sbin'` (must list `init`); it prints
`elf <name> size= sha256=` for each ELF and `image <path> init=p3_<x> size=<bytes> sha256=<hex>`.

Reference values of the current sources (host-proven, this machine, gcc 13.3.0 / e2fsprogs 1.47.0; they change with any source, compiler or
e2fsprogs change; the test asserts stability, not these literals):

| Artifact | Size | sha256 |
|---|---|---|
| `p3_init` | 4144 | `939eac8c19af41b28e82086aa3cc7ceea10557d022e387ab5a13d7a8c4f82a36` |
| `p3_faults` | 5664 | `32f82efb0ba498cbb3ee1c4103fdd3bc13d97633c4213c43372a929e4a61359a` |
| `root.img` | 16777216 | `be9a4df673d60c414de33d745d3b922f86e15d17879a850cca2ff4bffb8bd9a8` |
| `root-faults.img` | 16777216 | `a71826c9bc727e3199babcbe6fcb33ebf860eb54c502153af5ab2ce3b45d035b` |

## Build and test

```
python3 tools/ps5-p3-rootfs.py                       # build/ps5core-p3/root.img  (p3_init as /sbin/init)
python3 tools/ps5-p3-rootfs.py --init faults         # build/ps5core-p3/root-faults.img
python3 tools/ps5-p3-rootfs.py --size-mib 32 --out build/ps5core-p3 --image root32.img -v
python3 tests/ps5_p3_rootfs_host.py                  # builds, checks, runs both ELFs natively (~6 s), prints PASS
```

`tests/ps5_p3_rootfs_host.py` checks: `e2fsck -fn` clean, `/sbin/init` byte-identical to the compiled ELF, ET_EXEC / no INTERP / no
dynamic section / < 8 KiB, directory modes and owners, size multiple of 512, label, no journal, two builds equal. It then **runs** the ELFs
natively, only under `unshare --user --map-root-user --pid --fork` (new PID namespace: the program is the namespace's init, `getpid() == 1`;
`reboot(POWER_OFF)` ends only that namespace's init, observed: the child is killed by SIGINT, return code -2). It refuses to run as real root and
skips with a message when the unshare probe fails. The test sets `P3_TMPDIR=build/ps5core-p3/host-tmp` so step (g) never writes to the host
`/tmp`, and `P3_HOST=1` so a `reboot()` error ends in `exit(0)` instead of sleeping for ever.

## What the programs print

Each line is written to `/dev/kmsg` (as `<6>P3: ...`, so it is a printk at level 6 in the Linux log buffer) **and** to fd 2. If fd 2 is not open
the program opens `/dev/console` and installs it as fd 0/1/2 first; if `/dev/kmsg` or `/dev/console` is missing (no devtmpfs: BOOT without
`LKL_BOOT_F_EARLY_MOUNTS`) it tries `mknodat` (char 1:11 / 5:1) once. A step failure never stops the run; the failure code is a positive Linux errno
or one of ours: 1001 data mismatch, 1002 clock went backwards, 1003 wrong child status, 1004 readback mismatch, 2000+n `getpid()` returned n.

`p3_init`, expected lines in this order (all `ok` is the success case; the host run printed exactly these, host-proven):

| Line | Step | What it exercises |
|---|---|---|
| `P3: BEGIN` | log setup | `/dev/kmsg` open, `/dev/console` |
| `P3: getpid ok` | (a) `getpid() == 1` | PID 1 identity (a failure prints `FAIL(2000+n)`) |
| `P3: mmap ok` | (b) anonymous 64 KiB RW mmap, read-touch each of the 16 pages (must be zero), write every word of each 4 KiB page, read back | user page faults + page projection |
| `P3: mprotect ok` | (c) pages 4..7 (the second 16 KiB) to PROT_READ, content intact, then PROT_READ\|PROT_WRITE, rewrite + verify | PROTECT |
| `P3: munmap ok` | (d) `munmap` of the 64 KiB | UNMAP |
| `P3: clock ok` | (e) `clock_gettime(CLOCK_MONOTONIC)` twice, second >= first | time path |
| `P3: fork ok` | (f) `clone(SIGCHLD)` (fork semantics, syscall 56) of a child that `exit_group(7)`s; `wait4` returns that pid with status 7 | process creation (FAIL(errno) if unsupported) |
| `P3: tmpfile ok` | (g) create `$P3_TMPDIR` (default `/tmp`)`/p3_init.txt`, write 3 lines, read back, compare, unlink | writable rootfs (the image root is ext4 read-write unless the disk is passed `LKL_BOOT_F_DISK_RO`; then `FAIL(30)` EROFS or `FAIL(13)`) |
| `P3: DONE` | (h) | all steps ran |

Then `reboot(0xfee1dead, 672274793, 0x4321fedc)` (`LINUX_REBOOT_CMD_POWER_OFF`). On success PID 1 leaves with exit_signal 0 = the core's orderly halt
(source-proven: `core/proc/proc_exit.c:32` `orderly = exit_signal == 0 && pid == 1`, `core/entry/boot.c on_pid1_exit` sets `lkl_keep.pid1_orderly`; the
controller's HALT then completes the stop). If `reboot()` returns an error, the line `P3: reboot FAIL(errno)` follows and PID 1 sleeps
for ever (it must not exit as a crash: `on_pid1_exit` outside HALTING and non-orderly = `LKL_CORE_DEAD_PID1`); with `P3_HOST=1` it exits 0.

`p3_faults` (second image, `--init faults`): installs `rt_sigaction(SA_SIGINFO|SA_RESTORER)` handlers with a raw `rt_sigreturn` restorer for SIGSEGV,
SIGFPE, SIGILL, SIGTRAP, SIGBUS, SIGUSR1 (`P3F: sigaction <NAME> ok`), sets up a 16 KiB `sigaltstack` (`P3F: sigaltstack ok|FAIL(errno)`), then triggers
one at a time. The handler logs
`P3F: <NAME> signo=<n> code=<c> addr=0x<hex> trapno=<n> err=0x<hex> cr2=0x<hex>` (signo/code/addr from siginfo; trapno/err/cr2 from the ucontext
`gregs[REG_TRAPNO=20]`, `[REG_ERR=19]`, `[REG_CR2=22]`, i.e. what the kernel/core reconstructed for the frame; for `usr1_self` they are stale values of the
previous frame, not meaningful) and resumes at a label after the faulting instruction by writing RIP in the ucontext (`REG_RIP=16`). It also clears TF in
the saved RFLAGS (`REG_EFL=17`) and, for `ss_noncanon`, restores RSP (`REG_RSP=15`). Host output (Linux 6.6, host-proven; the host values are the Linux
reference) and the expectation checked per trigger:

| Trigger | Handler line on the host (`trapno err cr2` as logged) | `P3F: <trigger> ok` requires |
|---|---|---|
| `segv_unmapped`: read of a mapped-then-munmap'd page | `SIGSEGV signo=11 code=1 addr=<page> trapno=14 err=0x4 cr2=<page>` | SIGSEGV, SEGV_MAPERR (1) |
| `segv_accerr`: store to a PROT_READ page | `SIGSEGV signo=11 code=2 addr=<page> trapno=14 err=0x7 cr2=<page>` | SIGSEGV, SEGV_ACCERR (2) |
| `fpe_idiv0`: `idiv` by zero | `SIGFPE signo=8 code=1 addr=<rip> trapno=0 err=0x0` | SIGFPE, FPE_INTDIV (1) |
| `ill_ud2`: `ud2` | `SIGILL signo=4 code=2 addr=<rip> trapno=6 err=0x0` | SIGILL |
| `trap_int3`: `int3` | `SIGTRAP signo=5 code=128 addr=0x0 trapno=3 err=0x0` | SIGTRAP |
| `gp_noncanon`: store to 0xdead000000000000 (#GP) | `SIGSEGV signo=11 code=128 addr=0x0 trapno=13 err=0x0` (SI_KERNEL) | SIGSEGV or SIGBUS |
| `usr1_self`: `kill(getpid(), SIGUSR1)` | `SIGUSR1 signo=10 code=0 addr=<junk>` (SI_USER, si_addr/trapno/err/cr2 not meaningful) | SIGUSR1, SI_USER (0) |
| `ss_noncanon`: `mov $0xdead000000000000,%rsp; push %rax` (#SS), SIGBUS/SIGSEGV handlers temporarily on the sigaltstack, RSP restored by the handler | `SIGBUS signo=7 code=128 addr=0x0 trapno=12 err=0x0` | SIGBUS or SIGSEGV (`FAIL(1006)` = no sigaltstack, case not run) |
| `single_step`: `pushfq; orq $0x100,(%rsp); popfq; nop` (TF) | `SIGTRAP signo=5 code=2 addr=<rip after nop> trapno=1 err=0x0` | exactly one SIGTRAP, TRAP_TRACE (2) |
| `int80`: `int $0x80` with eax=20 (i386 getpid) | host kernel has IA32 emulation: **no signal**, the syscall is served | SIGSEGV -> `P3F: int80 ok`; no signal -> `P3F: int80 served eax=0x<result>` (neither ok nor FAIL: documents what the kernel does; expectation on a 64-bit-only kernel is SIGSEGV) |
| `x87_div0`: `fldcw 0x37b` (ZE unmasked); `fld1; fldz; fdivp; fwait`, then `fnclex; fninit` | `SIGFPE signo=8 code=3 addr=<rip of fwait> trapno=16 err=0x0` | SIGFPE, FPE_FLTDIV (3) |
| `sse_div0`: `ldmxcsr 0x1d80` (ZM unmasked); `divss` 1.0/0.0 (#XM), then `ldmxcsr 0x1f80` | `SIGFPE signo=8 code=3 addr=<rip of divss> trapno=19 err=0x0` | SIGFPE, FPE_FLTDIV (3) |
| `sigbus_eof`: 1-byte file `$P3_TMPDIR/p3_faults.txt` (default `/tmp`), `mmap` 8 KiB `MAP_SHARED`, read page 1 | `SIGBUS signo=7 code=2 addr=<page 1> trapno=14 err=0x4 cr2=<page 1>` | SIGBUS, BUS_ADRERR (2); `P3F: sigbus_eof SKIP(<errno>)` if the file cannot be created or mapped (not a FAIL) |

Failure codes: positive errno, 1001 = wrong signo / handler not run exactly once (or the first mapped byte wrong), 1002 = wrong si_code, 1006 = sigaltstack unavailable;
`SKIP(errno)` and `served eax=` are informational. SIGBUS now has a trigger (`sigbus_eof`, plus the #SS case when Linux reports it as SIGBUS). The ELF is 5664 B
(still no libc, no dynamic section; x87/SSE exist only as inline asm, the compiler still uses general registers only). It ends
with `P3F: DONE` and the same power-off as `p3_init`. Whether the PS5 core reproduces the host's si_code/si_addr/trapno values for each trap is exactly what
the E27 run measures; the PS5 results are **not yet known**.

## How the core's BOOT consumes the image (source-proven: `core/include/lkl_core_abi.h` `lkl_ctl_boot_args`, `core/entry/boot.c`, `core/entry/rootfs.c`)

BOOT arguments for the P3 run:

| Field | Value |
|---|---|
| `flags` | `LKL_BOOT_F_MOUNT_ROOT \| LKL_BOOT_F_EARLY_MOUNTS` (EARLY_MOUNTS is rejected with EINVAL without MOUNT_ROOT) |
| `ram_bytes` | multiple of 16 KiB, 16 MiB .. 64 GiB (`boot.c` validation) |
| `ndisks`, `disks[0]` | 1; `{ .fd = <open descriptor of root.img in the controller>, .flags = 0 (or LKL_BOOT_F_DISK_RO), .size = 16777216 }`. `size` is REQUIRED, a nonzero multiple of 512 (the core has no fstat import; `lklctl` fstat()s the file). The core `fget`s the descriptor and installs its own reference in the kproc; the controller may close it after BOOT returns |
| `root_disk` | 0 |
| `root_fstype` | `"ext4"` (NULL also means ext4) |
| `root_part`, `root_reserved`, `root_opts` | 0, 0, NULL (the image is an unpartitioned whole-disk filesystem) |
| `init_path` | `"/sbin/init"` (NULL also means `/sbin/init`; without `init_path` BOOT stops at bare LKL, K1: no PID 1 is started — `boot.c` ~line 986) |
| `argc/argv_buf`, `envc/envp_buf` | none needed (argc 0 makes `argv[0] = init_path`); optional env `P3_TMPDIR=/tmp`, `P3_HOST=1` are not needed in the guest |
| `cmdline` | NULL (default) or anything without `console=`; the kernel's only console is `lkl_console` -> host print -> log ring (`boot.c:420`) |
| `nmounts`, `nxmounts` | 0. To get a tmpfs `/tmp` instead of the ext4 directory add `{ .flags = LKL_BOOT_MOUNT_F_TMPFS, .fstype = "tmpfs", .path = "/tmp" }` (MKDIR is not needed: `/tmp` exists in the image) |

What BOOT does with it (`core/entry/rootfs.c`): mount sysfs at `/sysfs` of the boot ramfs, create the virtio-blk device node, mount the disk
at `/root`, then chdir `/root`, `MS_MOVE .` onto `/`, `chroot .`, `chdir /`; with EARLY_MOUNTS it then mounts, in the new root, proc on `/proc`, sysfs
on `/sys`, devtmpfs on `/dev` (this is where `/dev/kmsg` and `/dev/console` come from), devpts on `/dev/pts` and cgroup2 on `/sys/fs/cgroup`
(mkdir first; an existing/unwritable directory is fine, a failing mount is an error). The image therefore ships `/dev /proc /sys` empty on purpose.
Only afterwards PID 1 is created (a native endpoint process running the ELF through the Linux exec path) and inherits that root. The root is
read-only iff the disk is passed read-only.

The current PS5 stage code (`core/target/ps5/ps5_stage.c`) does not yet issue a BOOT with a root disk (no `MOUNT_ROOT`/`init_path` reference in
`core/target/ps5/` or `ps5/*.py` at the time of writing); wiring the disk file descriptor from the loader is the loader/stage owner's task. This image and its
`size` (16777216) are the inputs for it.

## Expected output in the ring (inferred, console proof pending)

After a successful BOOT with the disk above, the Linux log ring (`LKL_CTL_LOG_READ`, `lklctl log`) should contain, besides the kernel's own boot
messages (virtio-blk probe, ext4 mount of `vda`), the lines `P3: BEGIN`, `P3: getpid ok`, `P3: mmap ok`, `P3: mprotect ok`, `P3: munmap ok`,
`P3: clock ok`, `P3: fork ok`, `P3: tmpfile ok`, `P3: DONE` in that order. They enter the ring through printk at level 6, which the default console
loglevel (7) prints; a `quiet`/`loglevel=<=6` command line hides them from the console ring but not from the kernel log buffer. Lines written to fd 2
through `/dev/console` also reach the ring via `lkl_console`. After `P3: DONE` PID 1 leaves orderly (`lkl_keep.pid1_orderly = 1`), the guest halts, and
the controller's `LKL_CTL_HALT` completes the stop (state HALTED, not DEAD). A `P3: <step> FAIL(<code>)` line names the first unsupported mechanism; the run
continues to DONE regardless.
