# The host's file tree and programs: innerhostfs and binfmt_host

The guest sees its host's files as a filesystem and can run the host's own programs.  Nothing in the guest's disk image or distro changes: both are built into the guest kernel
(`CONFIG_INNERHOSTFS_FS`, `CONFIG_BINFMT_HOST`, `config/lkl-systemd.config`).  The platform is hidden behind the one **host backend interface**
(`core/include/lkl_host_backend.h`, below).  Status of what was actually run is at the end.

## The host backend interface (short)

`struct lkl_host_backend` is one table of function pointers per platform.  The guest's host-view ops (HostProc: `/proc/host`, ops `0x100-0x17f`; see `docs/HOST_VIEW.md`)
and the ones here (HostFs: `0x180-0x1ff`) all go through it; a platform omits what it cannot do by leaving the member `NULL`, and the guest then gets `ENOSYS`.

| member | header | what |
|---|---|---|
| `fs` | `lkl_host_fs.h` (`struct lkl_host_fs_ops`) | the file tree: `stat readdir open read write truncate mkdir rmdir unlink rename symlink readlink fsync` |
| `exec` | `lkl_host_exec.h` (`struct lkl_host_exec_ops`) | host programs: `probe start poll close` |

* FreeBSD backend: `kmod/lkl_loader/lkl_hostfs.c`, native kernel code compiled against the running release's headers (11.4 and 14.x), reached through
  `lkl_native_host_backend` (`lkl_hostbe.c`) and `kimports->host_backend`.
* PS5 backend: `core/target/ps5/ps5_hostfs.c` (file tree and host programs), reached through `lkl_ps5_host_backend` (`ps5_hostbe.c`).

Calling convention of every member: `td` is the calling thread, sleepable, no core lock held; the result is `0` or a positive host (FreeBSD-numbered) errno.  `core/host/host_fs.c`
translates errnos, enforces the confinement root (below) and keeps per-operation counters; the guest reaches it through two host ops in `struct lkl_host_operations`
(`host_fs`, `host_exec`; `kernel/arch/lkl/include/uapi/asm/host_ops.h`), like `host_socket`.  On an SMP kernel the guest releases its CPU lease around the host call
(`kernel/arch/lkl/kernel/hostfs.c`); a UP kernel keeps it.

### Control ops (`lkl_core_abi.h`)

| op | number | struct | |
|---|---|---|---|
| `LKL_CTL_HOST_FS_INFO` | `0x180` | `lkl_ctl_host_fs_info_args` | present, caps, call / error / byte counters, backend name, confinement root |
| `LKL_CTL_HOST_FS_ROOT` | `0x181` | `lkl_ctl_host_fs_root_args` | confine the guest's view to a host directory (`""` or `/` = none); a path outside it is `EACCES`.  Every path must be absolute with no `..` component |
| `LKL_CTL_HOST_EXEC_INFO` | `0x1c0` | `lkl_ctl_host_exec_info_args` | present, caps, loader family, active family, starts / refused / failed / exits |
| `LKL_CTL_HOST_EXEC_PROBE` | `0x1c1` | `lkl_ctl_host_exec_probe_args` | would `binfmt_host` take a file that starts with these bytes? |
| `LKL_CTL_HOST_EXEC_LOADER` | `0x1c2` | `lkl_ctl_host_exec_loader_args` | declare the loader family active this boot |

`lklctl host-fs {info|root [PATH]}` and `lklctl host-exec {info|probe FILE|loader FAMILY}` print one JSON row each.

## innerhostfs

Named so because User-Mode Linux already has `hostfs`.  Source: `kernel/fs/innerhostfs/innerhostfs.c`.

    mount -t innerhostfs none /mnt/host [-o write,root=/path,uid=N,gid=N]

* **Read-only unless writable**: the mount is read-only unless the option `write` is given (or the kernel is given a VFS `rw` explicitly, or `mount -o remount,rw` later) *and* the
  backend can write.  `ro` always wins.  **Caveat, measured:** `mount(8)` (util-linux 2.39, and busybox) consumes `rw` as a VFS flag and passes nothing to the kernel, so `-o rw`
  is byte-for-byte the same `mount(2)` call as no option at all (`strace`: `mount("none", "/tmp/mt", "tmpfs", 0, "size=1m")` both ways); the kernel cannot tell them apart.  The
  filesystem therefore takes `write` as its own spelling (`-o rw,write` reads naturally), and honours a real `rw` where a tool does pass it (`fsconfig`, `mount -o remount,rw`).
* `root=` is the host directory the mount shows (default `/`); the guest cannot leave it.  `uid=` / `gid=` are the owner of every file (default 0 / 0).
* **Modes are shown as the host has them; permissions are not enforced** here beyond read-only and the execute bit of a regular file (a file with no `x` bit cannot be executed).  The
  host enforces its own on the call (the call runs with the compositor's credentials and root, "The user's view" below).  `chmod` / `chown` are refused (`EPERM`, unless a no-op); time changes are accepted
  and not sent to the host; there are no hard links, device nodes (a host device node shows, opening it is `ENXIO`) or `statfs` sizes (they read 0).
* Every operation is a host call; they are **path based and stateless** (the backend opens what it needs and closes it again), so no host descriptor outlives a call.  Reads and
  writes go through the guest's page cache.  Dirty pages reach the host by normal writeback, **at the latest when the file is closed** (the last descriptor or mapping), and `fsync`
  writes them back and then has the host make the file or directory durable.  One host transfer covers consecutive pages inside one 64 KiB aligned block (the block size of the
  PS5's filesystem: a smaller write makes it read and rewrite a whole block).  A cached dentry is revalidated with one host `stat`, `open` refreshes the file (close-to-open), so
  a host change shows at the next use; the cached pages of a file whose size or mtime changed are dropped.  While a write or truncate is running, or data has not reached the host
  yet, the guest's size and mtime win over the host's.
* A host that is momentarily busy (`EAGAIN`: the PS5's process list lock, which every call try-locks) is asked again; programs never see it.
* Directory reads resume by entry number (the backend skips that many entries), so a directory that changes while it is read can repeat or skip an entry.

## binfmt_host

Source: `kernel/fs/innerhostfs/binfmt_host.c`; built in, registered ahead of `binfmt_elf` and `binfmt_misc`, so userspace registers nothing.

1. It takes a file only if the calling process has effective uid 0 in the initial user namespace (for anyone else, root in a user namespace included, it declines and Linux handles the file as if the handler were not there), the file starts with an ELF header, and the backend recognises it as one of the host's own programs (`kernel/fs/innerhostfs/hostx_elfscan.h` `hostx_decide`, shared with the host test):
   * **Header judgement** (`probe`, `core/include/lkl_hexec_probe.h`; skipped for a header a Linux toolchain emits, OSABI System V / GNU with `ET_EXEC` / `ET_DYN`, so Linux programs cost no host call):
     * **FreeBSD**: 64-bit little-endian x86-64 `ET_EXEC` / `ET_DYN` with `EI_OSABI` = `ELFOSABI_FREEBSD` (9).
     * **PS5**: the same, or any `e_type` in Sony's `ET_SCE_*` range `0xfe00-0xfeff` (`ET_SCE_EXEC` 0xfe00, `ET_SCE_EXEC_ASLR` 0xfe10, `ET_SCE_DYNAMIC` 0xfe18).
   * **Dynamic-section judgement** (`probe_dyn`; only a backend with `LKL_HEXEC_CAP_IMAGE`, i.e. the PS5).  The ps5-payload-sdk does **not** emit Sony types or the FreeBSD OSABI: the real
     `ftpsrv-ps5.elf` (a user's guest, 192728 bytes) is `EI_OSABI` 0 (System V), `ET_DYN` (PIE), x86-64, entry 0x7ea8, 4 program headers (`PT_LOAD` RWE, `PT_LOAD`, `PT_LOAD`,
     `PT_DYNAMIC`), **no `PT_INTERP`**, and `DT_NEEDED` = `libkernel_web.sprx`, `libSceLibcInternal.sprx`, `libSceNet.sprx` (`readelf` of the file; its sections are `.text .plt .eh_frame_hdr ...`).
     Nothing in the 64-byte header tells it from a Linux static-pie, so the guest reads the program headers and the `PT_DYNAMIC` string table (a few small reads) and the backend claims an
     `ET_EXEC` / `ET_DYN` x86-64 ELF **with no `PT_INTERP` and a `DT_NEEDED` name ending in `.sprx`** (a Sony module no Linux program can need).  A program that names an interpreter (every Linux
     or FreeBSD dynamic program) is never a candidate; a Linux static or static-pie program has no `.sprx` needed; a file whose tables exceed the scanner's bounds (more than 16 program
     headers, string table outside every `PT_LOAD`, truncated) is not claimed.  A FreeBSD-OSABI file with no interpreter is claimed as well.
   Anything else is `ENOEXEC` and the next handler runs: a Linux program, on the mounted tree or anywhere else, still runs as a Linux program.
   **Why `./ftpsrv-ps5.elf` crashed on pf135**: `CONFIG_INNERHOSTFS_FS=y` and `CONFIG_BINFMT_HOST=y` were in the shipped kernel (and `/proc/config.gz` of the guest confirms it), but the file lives in
   the guest's own disk, which binfmt_host skipped (it only took files on innerhostfs), and its OSABI is 0 anyway, so `binfmt_elf` mapped a PS5 PIE with Sony module imports and it died with SIGSEGV.
A start never waits inside the host: while the host's loader is not taking the program the call returns `EINPROGRESS` and the guest waits, so `kill -9` works; 30 s with no
progress fails `execve` with `ETIMEDOUT`.

2. Where the file lives decides how the host gets it.  **On innerhostfs** its host path is known: the core sends the path, argv and envp (`host_exec` START).  **Anywhere else** (the guest's own disk)
   the host cannot see it: the guest reads the whole file (at most 32 MiB; larger is `E2BIG`) and the core hands the bytes to a backend that advertises `LKL_HEXEC_CAP_IMAGE` (`START` with `path` NULL and
   `image` / `image_len`, at most 64 MiB); a backend without it leaves the file to Linux.  On the PS5 the bytes are sent to elfldr in its **raw ELF format** (elfldr reads the header, takes the size
   from the section headers, so an ELF with no section headers does not load): argv[0] becomes `payload.elf`, **no arguments and no environment** are forwarded, output is merged stdout / stderr, the end is
   EOF, the status is 0 (as for `file:` starts).  A refused start fails `execve` with that error, before the caller's image is touched.
3. It commits the exec (`begin_new_exec`) and the task becomes the **stand-in**: on its way back to user mode a task work relays the program's output to the task's own fd 1 / 2,
   waits for the program to end and calls `do_group_exit` with its status.  No instruction of the new image ever runs.  The stand-in sleeps between polls (1-20 ms, killable); `SIGKILL`
   or `SIGINT` ends it and closes the handle, which kills the host program.  Job-control stop signals do not stop the host program.  **stdin is not relayed** (the program reads nothing).
4. **One loader family per boot.**  The first start of a boot claims the backend's family (`LKL_HEXEC_FAMILY_*`); a start through another family, or after the controller declared a
   different one (`LKL_CTL_HOST_EXEC_LOADER`), fails `execve` with **`EBUSY`** and a counter (`refused`).

### FreeBSD: a plain spawn

A kernel thread cannot give a child its own stdio, so the spawn is done by a small userland helper, `tools/lklctl/hostexecd.c` (built with `make -C tools/lklctl hostexecd`; run it
as the user whose programs the guest may start: `hostexecd -s /var/run/lkl-hostexecd.sock`).  The backend connects to its UNIX socket (`core/include/lkl_hostexec_proto.h`), sends
path / argv / envp and reads frames; the helper `posix_spawn`s the program with stdin on `/dev/null` and stdout / stderr on pipes, forwards them, and ends with the exit status
(signal numbers translated to Linux's).  Closing the connection kills a running program.  Output **and** the real status are relayed (`LKL_HEXEC_CAP_OUTPUT | _STATUS`).
Without the helper `execve` fails `ENXIO`.

### PS5: elfldr

See "PS5: host programs through elfldr" below.  The loader family is `ELFLDR`; output (merged) is relayed, the exit status is not available (reported as 0), the environment is not forwarded.

## What was run, and what was not

* `tests/ihfs_uml_host.py` (kvmhost): `fs/innerhostfs` and `binfmt_host` in a User-Mode Linux kernel over a stub host: appends beside `stat`, 64 KiB write gathering, partial
  pages, shared mappings, `fsync`, a busy host, truncate / rename / unlink with data not yet written back, a program start against a stuck loader, and who may start a
  host program (root; not a normal user, not root in a user namespace).
* `tests/ps5_hostfs_host.py`: the PS5 backend over a mock of Sony's entries (`O_DIRECT` and the gate, `fsync`, abandoned listings, the non-blocking program start).
* `tests/core_host_fs_host.py` (plain, `--smp`, `--tsan`, `--asan` on kvmhost): the core layer against a real temporary directory with a libc test backend: confinement, errno
  translation, vector reads / writes, resumable directory reads, read-only backend, ctl ops, the ELF probes of **both** platforms (the functions the backends call), the program
  life cycle and the one-family rule; and the **PS5 payload recognizer** (the real `hostx_decide` / `hostx_elf_scan` of the guest kernel and the PS5 / FreeBSD judgements): the real
  `ftpsrv-ps5.elf` (its header, program headers, dynamic section and string table, `tests/hostx_real_ps5.inc`, plus the whole file with `--ps5-elf`) is claimed by the PS5 and by no Linux
  guest / FreeBSD backend; real Linux binaries built or found on the test host (dynamic PIE and non-PIE, static, static-pie, `/bin/ls`, `/bin/true`, python3, `/bin/sh`) are never claimed; synthetic
  Linux (ld-linux, static-pie with and without needed libraries, static `ET_EXEC`, `.sprx` look-alikes), FreeBSD (dynamic, static), `ET_SCE_*`, wrong class / endianness / machine,
  oversized or truncated tables, and a Linux-looking header costing no header probe call.  644 checks, all pass (plain, `--smp`, `--asan`).  `binfmt_host.c` was compiled
  standalone against the cached kernel's flags with the new `host_ops.h` (no warnings); the kernel and core were not rebuilt or booted, so the image start and elfldr raw-ELF path are untested.
* `scripts/core-hostfs.py` (FreeBSD 14.4 VM on kvmhost, real guest kernel with the Ubuntu rootfs, test blob built from this tree; run 9, exit 0, every `hf-*` gate passed):
  info (FreeBSD backend present, writable, SPAWN family, caps OUTPUT|STATUS); read-only mount (`ls -la`, `cat`, `find`, `cp` of a 200 KB file with matching sha256, `readlink`, owner 0/0,
  `touch`/`echo >`/`mkdir`/`rm`/`mv`/`ln -s`/`truncate`/`cp` all `Read-only file system`, nothing created on the host); `-o rw,write` mount (create, append, `cp` in with matching sha256,
  `mkdir`, `mv`, `ln -s`, `truncate`, `rm`, `rmdir`; the FreeBSD side sees every change and the guest sees host-side changes at once; `File exists` / `No such file or directory` /
  `Directory not empty` errnos; `mount -o remount,rw`; `root=` confinement); host programs (a FreeBSD C program from the mounted tree: stdout and stderr relayed, exit status 7 is the guest
  process's, args and a pipe work, `/bin/echo`; a Linux ELF copied onto the same mount still runs as a Linux program (`/bin/true`, `/bin/false` statuses 0 and 1); `kill -9` of the stand-in
  ends it with 137 and the helper's `posix_spawn`ed program is gone; start / exit counters); one loader family (a declaration of another family is `EBUSY`; the same family keeps running).
  Two bugs the run found and this tree fixes: the path of a mount's root dentry carried a stray `/` and no NUL (an empty listing of `root=` mounts), and the spawn helper inherited its
  launcher's descriptors.  The helper must be started by sshd (FreeBSD `timeout(1)`, which wraps every harness command, is a reaper that waits for daemonized children too).
  The VM's disk space was exhausted on kvmhost: the slot directory was moved to tmpfs (`/dev/shm`) to run it.  Tier 11.4 was not run.
* **PS5: nothing has run on the console** (PS5 builds are CI only).  What was run for it is offline only: `tools/ps5-fw-gate.py` resolves all 12 new firmware IDs on both the 10.60 and
  the 13.60 kernel images (10.60 equal to the golden record; 13.60 values below), `tests/ps5_fw_table_host.py`, `tests/ps5_fw_registry_host.py`, `tests/ps5_fw_golden_gate.py`,
  `tests/ps5_fw_discover_host.py`, `tests/ps5_fw_literal_lint.py` and `tests/ps5_shim_host.py` (655 checks, `ps5_hostfs.c` compiled and linked into the staged blob) pass.  The
  `struct stat` offsets were cross-read from `vn_stat` (0x6cb5f0) on 10.60; the 11.0 `dirent` layout, the `nameidata`/`vop_readlink_args` use and everything about elfldr are from
  disassembly and the elfldr sources, not from a run.  Likewise the FreeBSD 11.4 tier was not built or run.

## PS5: the file tree (`core/target/ps5/ps5_hostfs.c`)

Path based and stateless like the FreeBSD backend, on Sony's own kernel entries, called with kernel paths (`UIO_SYSSPACE`) from the calling thread, **in the user's view of the tree**
(next section).  Capability: `LKL_HFS_CAP_WRITE`.

### The user's view (`core/target/ps5/ps5_hostview.c`)

Bug it fixes: "the host fs mount shows the kernel view without any user, `/user` is empty".  Run as the calling `lkl` kproc / endpoint thread, a lookup resolves in the kernel's own
root with the kernel's credentials.  The console's user-facing tree is per process: `namei` starts an absolute path at the process's `filedesc.fd_rdir`, bounds `..` and symlinks by
`fd_jdir`, and the credentials (`td_ucred`, the jail in them) decide what the mounts under it show; a user process (the shell, our compositor, which is the process the core is bound
to) sees `/user` and the rest of the tree, the kernel's process does not.  (The offline filesystem dump `~/ps5_kernel/ps5-filesystem.jsonl`, taken from a payload process, lists `/user/...`;
kernel_1060 has the `nullfs` / sandbox mount machinery, strings `/user`, `/mnt/sandbox/pfsmnt/`, `is_in_sandbox`.)

Every operation of the table therefore runs between `ps5_hostview_enter` / `ps5_hostview_leave`:

* **What is borrowed**, from the bound controller (`ps5_exit_controller()`, the compositor's `struct proc`): its root and jail-root vnodes (`filedesc.fd_rdir` +0x10, `fd_jdir` +0x18 on 10.60 and
  13.60, read from `namei`) and its credentials (`proc.p_ucred`).  The calling thread's `td_ucred` carries the controller's credentials (per thread: no other thread sees it); the filedesc
  of the thread's own process gets the controller's two vnodes.  The descriptor table itself is not touched, so `kern_openat` / `kern_close` still work on the caller's own table and nothing
  is allocated in the compositor's.  The current directory is not used (every path is absolute).
* **Concurrency**: the first call in a filedesc swaps the roots in, the last one puts the originals back (a 16-entry table counts the calls in flight per filedesc), so concurrent calls
  of one process neither lose the originals nor restore them under a call still running.  A full table is `EAGAIN`.
* **Locks**, the rule of `ps5_gpuhang.c`: the controller's data are read under Sony's `allproc` lock, TRY-locked only (`allproc_try_slock`, never slept on; busy = `EAGAIN`, never a silent
  fall back to the kernel's view), the controller confirmed on the list, and the references taken inside it: Sony's `vref` on each vnode and `crhold` on the credentials.  The lock is dropped
  before anything else is called, so the process may exit or change its root meanwhile; the references pin what the call uses.  `vrele` / `crfree` after the call.  No Sony lock is held across a call.
* Not borrowed (no controller, the controller is the calling process or shares its filedesc, nothing to take): the call keeps its own view.
* New firmware IDs (recipes in `ps5/fw/recipes/layout_other.json`, `sony_misc.json`, resolved by `tools/ps5-fw-gate.py` on 10.60 and the 13.60 dump): `ps5.off.filedesc.fd_rdir` (0x10 / 0x10),
  `ps5.off.filedesc.fd_jdir` (0x18 / 0x18), `ps5.func.hostfs_vref` (0x570260 / 0x54a060), `ps5.func.hostfs_vrele` (0x570320 / 0x54a120); all four read from `namei`'s code (it copies `fd_rdir`
  into `ni_rootdir` and `vref`s it, copies `fd_jdir` into `ni_topdir`, and `vrele`s the root in its cleanup).  Reused: `ps5.off.np_proc_p_fd`, `kimports.crhold` / `crfree`, `symbol.allproc*`.
* Tested offline only (`tests/ps5_hostview_host.py`, plain / TSAN / ASAN on a mock kernel: swap, reference balance, nesting, refusals, 16-entry table, 8-thread stress).  Nothing ran on the
  console: whether the compositor's root shows `/user` there is the expectation from the facts above, not an observation.

| operation | Sony entry | 10.60 | 13.60 |
|---|---|---|---|
| stat | `kern_statat(td, AT_SYMLINK_NOFOLLOW, AT_FDCWD, path, UIO_SYSSPACE, &sb, 0)` (`ps5.func.hostfs_kern_statat`) | 0x8fe640 | 0x8f8eb0 |
| readdir | `kern_openat` + `kern_getdirentries` (`..._kern_getdirentries`), asking for **64 KiB**: Sony's BFS (the filesystem of `/user`; `sys/fs/bfs`) refuses `uio_resid < 0x10000` with EINVAL (its VOP_READDIR at 0x76def0 on 10.60), so 16 KiB and smaller failed on `/user` (pf209 log: every size refused); a filesystem that refuses 64 KiB is asked for 16384, 4096, 512 in turn; between calls only the chunk's directory offset is remembered (the next call opens again and sets `f_offset`), so an abandoned listing holds no descriptor or memory | 0x901620 | 0x8fbe70 |
| mkdir / rmdir / unlink / rename | `kern_mkdirat` / `kern_rmdirat` / `kern_unlinkat` / `kern_renameat` | 0x9010c0 / 0x8fdfe0 / 0x8fdce0 / 0x900c30 | 0x8fb900 / 0x8f8870 / 0x8f8570 / 0x8fb470 |
| open / read / write | `kern_openat` + `kern_preadv` / `kern_pwritev` + `kern_close` (imports the stage already binds); data transfers open with `O_DIRECT` and run through the disk gate (`lkl_blk_gate.h`) | | |
| fsync | open + `kern_fsync` + close | | |
| truncate | open + `kern_ftruncate` (the shmkq adapter's import) | | |
| readlink | re-done from `sys_readlink` (Sony inlined `kern_readlinkat`): `NDINIT_ALL` / `namei` (`ps5.func.hostfs_namei` 0x618140, 0x5f8c20) / `NDFREE` / `v_type == VLNK` (`ps5.const.hostfs_vlnk` = 5) / `VOP_READLINK_APV` (`ps5.func.hostfs_vop_readlink_apv` 0x5b2030, 0x58e300, with `ps5.data.hostfs_vop_readlink_desc` 0x1ab9ec8, 0x1adc7c8) / `vput` (`ps5.func.vn_vput_hostfs` 0x570640, 0x54a440); nameidata flags `ps5.const.hostfs_readlink_nd_flags` = 0x4000104 | | |
| **symlink** | **not provided**: `kern_symlinkat` takes its target with `copyinstr` (user space only; its path segment is the constant 0, disassembly of 0x8fd9a0 on 10.60), so a kernel string cannot be passed.  Creating a symlink is `EPERM` in the guest | | |

The `sys_mkdir` / `sys_unlink` / `sys_rmdir` / `sys_rename` handlers are one-instruction stubs that tail-jump into the `kern_*` entry; the recipes find them by that shape (anchors
`h.sys_mkdir` etc. in `ps5/fw/recipes/anchors.json`, recipes in `syscall_funcs.json`, `net_file.json`, `constants_ps5.json`; records in `ps5/fw/registry.d/hostfs.json`).  The
firmware facts are read at bind (`ps5_hostfs_bind`, called by `ps5_tables_build`); a backend whose entries did not bind answers `ENOSYS`.  Reused, not new: `loader.NDINIT`,
`loader.NDFREE`, `helpers.vnode.v_op`, `inline.struct.vnode.v_type`, `inline.struct.nameidata.ni_vp`.

## PS5: host programs through elfldr (what is forwarded)

The backend writes one request line to `127.0.0.1:9021` (elfldr `socksrv.c`): `file:/path?args=a%20b\%20c\n`.  elfldr reads the file itself and spawns it.

| | on the PS5 |
|---|---|
| path | yes (percent-encoded) |
| argv[1..] | **yes** (`args=`: backslash-escaped space and backslash, then percent-encoded; at most 255; empty arguments cannot be represented) |
| argv[0] | **no**: elfldr uses the file's name |
| envp | **no**: `elfldr_spawn` has no environment parameter; the guest's environment is dropped |
| stdout / stderr | **yes, merged**: elfldr (default `pipe=1`) dup2s the connection onto both, so they arrive as one stream, delivered to the guest's fd 1.  Capability `LKL_HEXEC_CAP_OUTPUT` |
| end of program | yes: EOF on the connection (elfldr closes its end, the program holds the only other one).  A program that closes its stdout early looks ended |
| **exit status** | **no, reported as 0**: elfldr sets `SIGCHLD` to ignore, so the child is not waitable by anyone; `EVFILT_PROC`/`NOTE_EXIT` would carry it only if registered before the exit (a race for a short program) and the core's kq adapter has no such filter |
| stdin | no (same as FreeBSD) |
| kill | no: closing the handle only drops our end of the socket; the program keeps running (its next write fails with EPIPE) |
| size | the request line is limited to 1023 bytes + newline (`E2BIG` beyond) |

The connection is non-blocking from the start: the request or image is handed over with `sosend` and the output read with `soreceive` on the connection's `struct file` (the descriptor is closed right after `connect`, so any thread may continue or poll).
