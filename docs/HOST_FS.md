# The host's file tree and programs: innerhostfs and binfmt_host

The guest sees its host's files as a filesystem and can run the host's own programs.  Nothing in the guest's disk image or distro changes: both are built into the guest kernel
(`CONFIG_INNERHOSTFS_FS`, `CONFIG_BINFMT_HOST`, `config/lkl-systemd.config`).  The platform is hidden behind the one **host backend interface**
(`core/include/lkl_host_backend.h`, below).  Status of what was actually run is at the end.

## The host backend interface (short)

`struct lkl_host_backend` is one table of function pointers per platform.  The guest's host-view ops (HostProc: `/proc/host`, ops `0x100-0x17f`; see `docs/HOST_VIEW.md`)
and the ones here (HostFs: `0x180-0x1ff`) all go through it; a platform omits what it cannot do by leaving the member `NULL`, and the guest then gets `ENOSYS`.

| member | header | what |
|---|---|---|
| `fs` | `lkl_host_fs.h` (`struct lkl_host_fs_ops`) | the file tree: `stat readdir open read write truncate mkdir rmdir unlink rename symlink readlink` |
| `exec` | `lkl_host_exec.h` (`struct lkl_host_exec_ops`) | host programs: `probe start poll close` |

* FreeBSD backend: `kmod/lkl_loader/lkl_hostfs.c`, native kernel code compiled against the running release's headers (11.4 and 14.x), reached through
  `lkl_native_host_backend` (`lkl_hostbe.c`) and `kimports->host_backend`.
* PS5 backend: `core/target/ps5/ps5_hostfs.c` (host programs), reached through `lkl_ps5_host_backend` (`ps5_hostbe.c`).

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
  host enforces its own on the call (the call runs as the calling process of the backend).  `chmod` / `chown` are refused (`EPERM`, unless a no-op); time changes are accepted
  and not sent to the host; there are no hard links, device nodes (a host device node shows, opening it is `ENXIO`) or `statfs` sizes (they read 0).
* Every operation is a host call; they are **path based and stateless** (the backend opens what it needs and closes it again), so no host descriptor outlives a call.  Reads use
  the guest's page cache (`read_folio`, and `readahead` batches up to 32 pages into one host call); writes go through the page cache and are written to the host at once
  (`write_end`; a shared mmap writes back through `writepage`).  A cached dentry is revalidated with one host `stat`, `open` refreshes the file (close-to-open), so a host change
  shows at the next use; the cached pages of a file whose size or mtime changed are dropped.
* Directory reads resume by entry number (the backend skips that many entries), so a directory that changes while it is read can repeat or skip an entry.

## binfmt_host

Source: `kernel/fs/innerhostfs/binfmt_host.c`; built in, registered ahead of `binfmt_elf` and `binfmt_misc`, so userspace registers nothing.

1. It takes a file only if it is on innerhostfs, starts with an ELF header and the backend's `probe` accepts the header (`core/include/lkl_hexec_probe.h`):
   * **FreeBSD**: 64-bit little-endian x86-64 `ET_EXEC` / `ET_DYN` with `EI_OSABI` = `ELFOSABI_FREEBSD` (9).
   * **PS5**: the same, or any `e_type` in Sony's `ET_SCE_*` range `0xfe00-0xfeff` (`ET_SCE_EXEC` 0xfe00, `ET_SCE_EXEC_ASLR` 0xfe10, `ET_SCE_DYNAMIC` 0xfe18).
   Anything else is `ENOEXEC` and the next handler runs: a Linux program that lives on the mounted tree still runs as a Linux program.
2. It sends the host path, argv and envp to the core (`host_exec` START).  A refused start fails `execve` with that error, before the caller's image is touched.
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

The backend hands the file to elfldr (connect to `127.0.0.1:9021`, send the image, close) using only imports the stage already binds (`kern_openat`, `kern_preadv`, `kern_socket`,
`kern_connectat`, `kern_sendit`, `kern_close`), so it needs no firmware fact of its own.  elfldr starts the program and tells nothing back, so **only the end is relayed, never
output**: the program is found as the process that appeared after the hand-over (the host backend's process list before and after), its end is that process leaving the list,
and the **status is reported as 0**.  argv / envp are not forwarded (elfldr's protocol carries only the image).  A program that never shows up within 3 s is reported as ended.
The loader family is `ELFLDR`.

## What was run, and what was not

* `tests/core_host_fs_host.py` (plain, `--smp`, `--tsan`, `--asan` on kvmhost): the core layer against a real temporary directory with a libc test backend: confinement, errno
  translation, vector reads / writes, resumable directory reads, read-only backend, ctl ops, the ELF probes of **both** platforms (the functions the backends call), the program
  life cycle and the one-family rule.  552 checks, all pass.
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
* **PS5: nothing has run on the console** (PS5 builds are CI only).  The PS5 **file tree is not provided**: stat, directory reads and the namespace calls need Sony kernel entries
  (`kern_statat`, `kern_getdirentries`, `kern_mkdirat`, `kern_unlinkat`, `kern_renameat`, `kern_symlinkat`, `kern_readlinkat`) that the firmware table does not bind, and adding
  them means new discovery recipes for 10.60 and 13.60 (an ID that fails to resolve disables the whole table), so `ps5_hostbe.c` leaves `.fs` NULL and `mount -t innerhostfs`
  fails `ENOSYS` there.  Binding those entries is the open item.  Likewise the FreeBSD 11.4 tier was not built or run.
