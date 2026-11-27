# Session 1 (2026-11-19): case 129 `inline.struct.nameidata.ni_vp` wedged the console

Run: RUNS.tsv row `20261119T144123561423Z` (label `session1-iface`), ELF `5f93c2ec22f965c6…` (session loader, knobs ACK+SEGPERM+CORE+REINIT+SESSION),
blob `6d48f8d9290a0a33…` (reduced catalog, 262 executing). Evidence: `artifacts/ps5/20261119T144123561423Z-loader-session1-iface/`,
`artifacts/ps5-loader-review/session-run1-iface/` (markers, steps, 129 BEGIN/RESULT pairs, `session1/abnormal-end.json`).
There is no ELF/blob ban or allowlist; any build may be launched again.

## What is established (observed)
1. FTP was closed on this boot; the user's own `ftpsrv-ps5.elf` (Payload Manager) was launched by `console.py ensure_ftp()`; blob, `session.cfg`, ELF uploaded and verified.
2. The loader reached ACTIVE: ack channel, router install, attach, init call, `ACTIVE-commit`, `post-one-shot-init` (`phase3-markers.log`). The loader is not implicated.
3. The gateway ran catalog cases 0..128 (129 BEGIN/RESULT pairs, ~45 ms each): 64 `NOT_IMPLEMENTED` (no fixture), 53 `STATIC_ONLY`, 8 host-side `FORBIDDEN`, 4 `pass`
   (three `inline.core.*.assembly` compile-local checks and `inline.sizeof.cap_rights`, whose fixture calls the kernel's `cap_rights_init_` and passed). Only one kernel function had been called
   before case 129.
4. Case 129 is the first case that runs a real kernel fixture of any size. Its BEGIN was acknowledged and the case printed `begin-acknowledged`, `case-setup`, `dispatch-setup`, `syscall504-bases`,
   `syscall504-args a=0000006000000081` (index 0x81 = 129); no RESULT ever arrived. After ~30 s the gateway timed out; afterwards the console did not answer ping or `ps`
   (`No route to host`). Ledger: `10.60|inline.struct.nameidata.ni_vp` = `crash`.
5. kernel log capture and crash dumps were not armed (klog is not part of the plan), so there is no kernel-side evidence: a hard hang, a panic and a reboot cannot be told apart.

## What case 129 actually does (source: `ps5/iface/families/inline_semantics.h:311` -> `ps5_io_nameidata`, `function_file_vfs.h:116`)
It is NOT a process-chain walk. The `supporting_bindings` of its catalog record (`allproc_try_slock`, `symbol.allproc`, `proctree_lock`, `vm_page_*`, `kva_alloc` ...) are the union bundle of the whole
`inline_semantics` family; the case body is a kernel VFS exercise, in this order, all through raw 10.60 text/data offsets:
1. `malloc(4128, M_SONAME, M_WAITOK|M_ZERO)` (malloc type address = DATA base + `PS5_IO_SONAME`);
2. `cap_rights_init_`; two passes of `NDINIT(nd, 0, 0x40, UIO_SYSSPACE, path, AT_FDCWD, NULL, NULL, td)` over a hand-sized (0xe8 bytes cleared) `struct nameidata`;
3. `vn_open(nd, &flags, 0, NULL)` of `/dev/null`, then of `/dev/null/lkl-ifacetest-child` (expects ENOTDIR);
4. `NDFREE`, `vn_rdwr` (11 arguments, `IO_NODELOCKED`), `VOP_UNLOCK` by calling the vop vector's function with a descriptor taken from DATA base + `vop_unlock_desc`, `vn_close`, `free`.
A fault, a wrong lock state or a wrong prototype anywhere in that chain leaves a vnode/devfs/namecache lock held or panics.

## Hypotheses (none is confirmed; no evidence discriminates them)
- H1: a 10.60 `struct nameidata` is larger/different than the 0xe8-byte clear and the `NDINIT` shape assumed (the typed offsets cover only `ni_vp`, `rights`, `path`, `segment`, `dirfd`, `thread`).
- H2: `vn_open` with `fp == NULL` and a hand-built nameidata on the Sony kernel (devfs open path) blocks or faults; the second pass (child of a character device) takes a different error path.
- H3: the `VOP_UNLOCK` dispatch by descriptor is wrong on 10.60 (descriptor offset or call shape), which jumps through a bad function pointer.
- H4: the `malloc` type pointer (data-base offset) or flags are wrong for 10.60, panicking in `malloc`.
- Common cause for all four: this fixture was only ever executed natively on stock FreeBSD 11.4/14.4 (`artifacts/loader8-v163-iface-697-slot3-20261115-1`: tier "FreeBSD 11.4-RELEASE"); the
  11.0 tier (S2) never ran the PS5-shaped adapters for it, and nothing had exercised any of these functions on 10.60.

## Why it ran: audit gap (mine)
`ps5_run1_catalog.py` excluded by the case's OWN binding family/phase/ID, not by everything a case can reach. Among the 242 executing family cases 135 reached memory-mapping bindings, 45 fd/net, 32 the process chain
and 9 `copyin`; I reported 262 executing cases as safe. That was wrong. Fixed offline: `ps5/iface/run1-exclusions.json` now carries `binding_classes` (memory mapping, process chain, user copy, VFS/fd, network, locking/sleep,
fork/exec/signal, shm/JIT/mmap) and the reduction AND the independent audit judge every binding reachable from a case: its typed binding, ALL `supporting_bindings` and every interface in its call plan.
Result: 57 executing cases (37 family: `layout_entry` 14, `layout_trapframe` 14, `function_mem` 5, `layout_constants_sizes` 4; plus 20 live layout / time / random reads), 307 excluded (`artifacts/ps5-loader-review/catalog2/`, module blob `e191bc72…`, catalog sha `376e28e1…`).
Case 129 and `vnode.v_type` are excluded as `bindings_vfs_fd`. The 57 are the "clean" set; the earlier figure of 67 used a narrower name heuristic.

## Rules this implies
- A crash is information to analyse, not a ban: nothing is blocked from being run again.
- Every class runs in small risk-ordered batches through one session loop (tools/lkl-ifacetest/ps5_run1_catalog.py --allow ...); nothing needs an approval or a prior VM tier.
- If a run wedges, bisect by halving the set.

## Gate status (PS5_PORT_PLAN §1)
- S1 (host tier green for both targets, results record target/firmware/commit/blob sha): PS5-target host tests green (`tests/ps5_iface_*_host.py` 114 tests, only the unrelated gateway startup-checkpoint test errors);
  BEGIN/RESULT records carry target `ps5`, firmware `10.60`, run id; the ledger records loader sha, module (blob) sha and harness sha. GAP: no git commit field is recorded in results. Not passed in full.
- S2 (stock 11.0 VM tier runs the 11.0-shaped PS5 adapters for exactly this set): NOT done. The repo has `--tier 11.0` in `scripts/kvm-kmod.py` and an 11.0 provision/build artifact, but the only ifacetest VM
  evidence is the native BSD set on 11.4 and 14.4. For the 57 cases this is a bounded job (layout offsets, trapframe/entry layouts, `bcopy`-class functions, time/random reads), but it has not been run.
