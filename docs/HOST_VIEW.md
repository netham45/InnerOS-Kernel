# Host view: /proc/host and the host backend interface

The guest sees its host: the host's processes, memory, raw physical memory and (HostFs, `docs/HOST_FS.md`) its file tree and programs.  Nothing in the guest's disk image or distro changes;
nothing is PS5 specific: each platform supplies a **backend** to the core.

```
guest kernel                       core                                   platform
/proc/host/* (host_view.c)  --host_ctl host op-->  host_ctl.c  -->  struct lkl_host_backend  -->  PS5: core/target/ps5/ps5_hostbe.c
controller (lklctl host ...) --LKL_CTL_HOST_* ----^                                          \->  FreeBSD: kmod/lkl_loader/lkl_hostbe.c
```

## The host backend interface

`core/include/lkl_host_backend.h`: one `struct lkl_host_backend` (size, version, name, members, plus the HostFs members `fs` / `exec`).  A NULL member is **ENOSYS** to the guest, so a
backend may omit switching the active app (`active_set`), physical memory (`phys_*`) or running programs.  Members return 0 or a positive `LKL_E*` (FreeBSD errno values).

| member | purpose |
|---|---|
| `mem_info` | counters: page size, total/free/wired pages (each with a valid bit) and up to 4 named platform pools (total/free/largest bytes) |
| `proc_list(skip, pids, max, *total)` | the host's pids, a fresh snapshot per call |
| `proc_info(pid, out)` | name, state (new/normal/zombie), thread count, memory by type (up to 8 named rows), backend extras (up to 4 named strings, e.g. `titleid`) |
| `proc_maps(pid, skip, ents, max, *n, *total, *gen)` | the address space: one walk under that process's map lock into the caller's snapshot buffer; `gen` is a change stamp |
| `active_get` / `active_set` | the foreground process; `active_set` optional |
| `phys_info`, `phys_read`, `phys_write` | raw physical memory through the host kernel's direct map, no range check, buffers are kernel buffers of at most one page |

Contract for every backend: a member never blocks while holding a lock of the host it reads; it snapshots under the lock, releases it, then the core copies to the caller (`host_ctl.c` calls the
copy functions after the member returned).  Where Sony's state is touched the PS5 backend takes Sony's locks the way `ps5_gpuhang.c` does (allproc is **try**-locked, never slept on).

How the core finds the backend: `kimports->host_backend` (kimports v7; `lkl_host_backend()` in `core/entry/host_ctl.c`, which also rejects a table of another `version`/`size`).  The FreeBSD loader
points it at `lkl_native_host_backend` (`kmod/lkl_loader/lkl_hostbe.c`: native kernel code, because it needs the real `<sys/proc.h>`/`<vm/vm_map.h>`); the PS5 stage points it at
`lkl_ps5_host_backend` in `ps5_tables_build`.

## Ops (`core/include/lkl_core_abi.h`, `kernel/arch/lkl/include/asm/host_view.h`)

Op numbers 0x100-0x17f (HostProc) and 0x180-0x1ff (HostFs).  Every argument struct begins `size`, `flags` (must be 0).  Two doors with the same bodies: the control syscall (user or kernel pointers) and the guest's
host op `host_ctl` (kernel pointers, results as negative errno).  They need INIT only.

| op | struct | |
|---|---|---|
| `LKL_CTL_HOST_MEM` 0x100 | `lkl_ctl_host_mem_args` | counters |
| `LKL_CTL_HOST_PHYS_INFO` 0x101 | `..._phys_info_args` | `phys_max` (2^48), `dmap_base`, the mmap alias, caps (read, write) |
| `LKL_CTL_HOST_PHYS_READ/WRITE` 0x102/3 | `..._phys_args` | `pa`, `buf`, `len` 1..4096; no range check |
| `LKL_CTL_HOST_PROC_LIST` 0x110 | `..._proc_list_args` | pids window (`skip`, `max`), `count`, `total` |
| `LKL_CTL_HOST_PROC_INFO` 0x111 | `..._proc_info_args` | one process |
| `LKL_CTL_HOST_PROC_MAPS` 0x112 | `..._proc_maps_args` | map window (`skip`, `max`), `count`, `total`, `gen`; EAGAIN when the map changed between the chunks of one user-flavour call |
| `LKL_CTL_HOST_ACTIVE_GET/SET` 0x120/1 | `..._active_args` | foreground pid + name |

`tests/core_host_ctl_host.py` checks the guest's mirror of these structures against the core's (sizes and offsets).

## /proc/host (guest, `kernel/arch/lkl/kernel/host_view.c`)

Created at `late_initcall` when the host op exists; a file is created only if its op is not ENOSYS at probe time.

* `mem`: `PageSize`, `PagesTotal/Free/Wired` (when valid) and `<pool>Total/Free/Largest` lines.
* `phys`: size = `phys_max`.  `pread`/`pwrite` copy in chunks of at most one page through the host direct map.  `pwrite` and writable `mmap` need the boot option **`host.phys_rw=1`** (and a backend with
  `phys_write`); otherwise EPERM.  `mmap` maps the host pages straight in: the guest address `alias_base + pa` (`LKL_HOST_PHYS_ALIAS_BASE`, 0xffff400000000000, length 2^46, above Linux RAM and below every host
  kernel address) is resolved by the projection (`lkl_win_page`/`lkl_win_pa` ask `lkl_win_phys_hook`) to host physical `pa`: execute is refused, private-writable is refused, and on FreeBSD host memory with no
  `vm_page` cannot be entered (SIGBUS).  No range checks anywhere: reading a hole faults the host.
* `proc/`: a directory listed fresh on every readdir and lookup (a custom directory over the proc entry: `iterate_shared`/`lookup` call `PROC_LIST`/`PROC_INFO`; entries are not cached).  `proc/<pid>/` has
  `name`, `state`, `nthreads`, `mem` (`<type>: <bytes>`), `maps` (Linux `/proc/<pid>/maps` layout: `start-end rwxp offset 00:00 inode name`; `s` for shared) and one file per backend extra field.
* `active`: `<pid> <name>`; writing a pid switches the foreground process (ENOSYS when the backend cannot).

The calls run with the CPU lease released (`lkl_cpu_hostop_release`), like the host socket ops.

## Backends

### FreeBSD (`lkl_hostbe.c`)
allproc under `sx_slock`, the vmspace referenced (`vmspace_acquire_ref`) before the list lock is dropped (the `kern_proc_vmmap_out` pattern), `vm_map_lock_read` around the entry walk into the snapshot, `map->timestamp`
as `gen`.  Memory: `vm_cnt` page counts, no pools.  Process memory rows: `anonymous`, `file`, `device`, `mapped`.  Physical memory: `PHYS_TO_DMAP`.  Foreground: FreeBSD has no foreground-app concept, so `active` is
the pid last set through `active_set`/`/proc/host/active` (validated to exist; ENOENT until set).

### PS5 (`core/target/ps5/ps5_hostbe.c`, 10.60)
* Process list/info: Sony's allproc through its own `allproc_try_slock` (`helpers.allproc_try_slock`, `symbol.allproc[_lock]`, `inline.struct.proc.p_list`), unlocked with the imported `sx_sunlock_`.  pid, `p_comm`,
  `p_numthreads` are copied inside the lock.  State: a process with no threads is reported zombie (the `p_state` offset is not in the firmware table).
* Maps and memory by type: the vmspace is referenced inside the allproc lock (`vmspace_acquire_ref`), then the map is walked under the imported `vm_map_lock_`; entries are copied to the snapshot, unlocked, and
  `vmspace_free` drops the reference.  Layout (recipe IDs, not literals: `ps5.off.vm_map_entry.{start,end,object,offset,eflags,prot}` found by the field stores that initialise a new entry in the vm_map_insert helper, resolved and equal on 10.60 and 13.60; `next` is +0, the layout of the header and the entry share it) (`docs/PS5_RESEARCH_ANSWERS.md` section 2).  The eflags bits `ps5.const.map_entry_submap` (1) and `map_entry_cow` (2) are **UNPROVEN** (research-note values, no instruction matched).  The backing object's
  type (`ps5.off.vm_object.type`) classifies an entry: swap/default = `flexible`, vnode = `file`, device/phys/sg/mgt-device = `direct`.  **The mapping from Sony's direct-memory objects to the device-like types is an inference, not
  verified on a console.**  The `gen` stamp is a hash of the entries (the vm_map timestamp offset is not in the table).
* Memory counters: the stage's per-domain free page counters (`ps5.data.vm_counters`, 16 KiB pages) and `dmem_available` (the stage's `run_dmem_available`) per direct-memory unit: pool `direct` free total and
  largest free run; pool `flexible` free = the free pages (the flexible budget is drawn from the same page allocator: inference).  Total and wired are not reported.
* Physical memory: `ps5_mm_raw_get()->dmap(pa)`, the mapping the core already uses for guest RAM (uncached for direct memory).
* Active: the foreground app is the controller the core is bound to (`ps5_exit_controller()`), confirmed to be on allproc.

**Not provided on the PS5 (stated, not faked):**
* *GPU-mapped bytes* per process and `titleid` (the app-info table behind the kernel's `appid=... titleid=%10s` print is not located), so `mem` has `flexible`, `direct`, `file`, `mapped` only and no extra files.
* *Switching the active app (`active_set` is NULL, ENOSYS).*  Reverse engineering of `kernel_1060.bin` found that the kernel's own app machinery is the memory side of suspend/resume: the function at 0x701bb0 (`[APPSWAP] Request:
  in_appid=%x out_appid=%x`, global state at 0x379f390..0x379f3a8 under a spin lock) saves and restores an app's physical memory, and `launch bigapp` / `deleting bigapp` (0x9fb5c4, 0x9fd15d) manage a container for the budget;
  the foreground switch itself (`sceSystemServiceGetAppIdOfRunningBigApp`, the launch service, `sceLncUtil*`) is shellcore IPC in userland.  Calling the kernel pieces alone would swap an app's memory out
  from under a running app, so no safe call exists.  The launcher also refuses to replace a foreground BigApp (`docs/PS5_WAYLAND_VENUS_PULSE_PLAN.md` F-i).

## Tests

* `tests/core_host_ctl_host.py` (plain, `--smp`, `--tsan`): every op against a mocked process table, memory and physical memory, both call flavours, error paths, the guest door and the projection hook, and the
  ABI mirror.  `tests/core_window_host.c` checks the alias resolution in `lkl_win_page`/`lkl_win_pa`.  `tests/core_entry_host.py`, `tests/ps5_shim_host.py` build the new code into the entry/PS5 staged builds.
* `scripts/core-hostview.py` (FreeBSD VM on kvmhost, stage `hostview`, fixture `fixtures/host_view_probe.c`, controller `lklctl host ...`): the guest reads every file and its process list is compared with FreeBSD's `ps`;
  a guest page with a known pattern is found at its host physical address (test-blob op `LKL_CTL_TEST_RAM_PA`) and read back through `/proc/host/phys` (pread and mmap), writes refused by default.
