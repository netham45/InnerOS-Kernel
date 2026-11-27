# Review of the guard-free runtime for the 60 s (now 30 s) boot target

These findings are verified in the code at HEAD `e8ddc3f`; anything not measured is marked `[INFERENCE]`.

## Translator (largest share of guest and process time)

| # | Finding | Evidence | Change |
|---|---|---|---|
| T1 | Direct `call` exits are never linked: only `TRANSLATION_EXIT_JUMP` is | `translation_worker.c:3310-3311`; call path `translation_dispatch.S:176-179, 321-330` | Link calls: flags-free push of the guest return address (`lea rsp,[rsp-8]` plus two `mov dword`), then `jmp` to the linked target |
| T2 | Every `ret` and indirect `jmp`/`call` takes the full dispatcher: 15 GPR stores, stack switch, `pushfq`/`popfq`, ~8 phase/canary/trap stores, pause check through two pointer loads, kind compare chain, hash probe with 45 % collisions, full restore | `translation_dispatch.S:70-452`; 46.2 M per Python import | Shadow return stack (a linked call records the guest and translated return pair; `ret` checks it with `jrcxz`) plus per-site inline jump cache for indirect `jmp`/`call`; dispatcher only on a miss. Pauses are cooperative only (no signals), so inline sequences need no mid-sequence recovery |
| T3 | Linked transitions pay a 3-load pointer-chase pause poll (context → runtime → control → pending) | `translation_emit.c:30-93` | Keep `pause_pending` directly in the GS context: one load plus `jrcxz` |
| T4 | Every data `munmap`/`mprotect` sends a translation invalidation whether or not the range holds code; the runner keeps 32 pending ranges, then falls back to `pending_all`, which invalidates the whole user range | `worker.c:10089-10144`; `runner_translator.c:38, 1283-1285, 1301-1334`; Python: 178 calls, 73,834 of 153,719 blocks invalidated | Filter by a bitmap of translated source pages; never fall back to "all" (apply eagerly when full); kernel side emits only for `VM_EXEC` or translated ranges |
| T5 | Each resolve fetches 8 KiB, fingerprints it, `memcmp`s 8 KiB, runs software SHA-256 on a miss, and copies 8 KiB; runners have no provenance callback, so the key-hit path never fires | `translation_worker.c:4176-4336`; 22,537 resolves at ~220 µs (decode is only 1.58 s of 4.92 s) | Per-page "authenticated and unchanged" fast path tied to the T4 bitmap; SHA-NI or a cheaper digest; measure the split first (R1) |
| T6 | Translations aren't shared across processes; `da715df` keeps them only within one runner | `da715df` | Zygote-created shared, digest-keyed record and page-image region; lock-free reads |
| T7 | Runner config and streams are stubbed, so the publication profile, exec attribution and persistent record cache are dead | `runner_translator.c:780-783, 851-854` | Compile-time enables under `--hotpath`; pass keys via the control page |

## Supervisor event path (serialization)

| # | Finding | Evidence | Change |
|---|---|---|---|
| S1 | Direct per-process dispatch is **always off** for external-user: every syscall goes runner → driver doorbell → **single serial event owner** → job back to the driver → LKL → resume. It's been disabled since the ext-user path replaced the old backend | `worker_process.c:3891-3893`; history `0c78ff3` | Enable driver-owned direct dispatch for syscall events; keep the owner only for lifecycle events |
| S2 | Fork and exec finishing (`ext_finish_child`, `ext_finish_exec`: pool claim, bind, attach, whole-mm populate) run on the serial owner, so every other process stalls behind them | `worker_process.c:4558-4752, 4998-5012`; HP_FORK on the owner lane | Run lifecycle finishing on the process's own driver |
| S3 | LKL is a uniprocessor; every kernel entry serializes on one CPU lease with semaphore handoffs | `vendor/lkl/arch/lkl/kernel/cpu.c:90-116` | Shrink the time held per syscall and per fork (M1, M2, S2); measure lease waits (R1) |
| S4 | Exec only reuses the runner when `LKL_EXT_USER_EXEC_INPLACE` holds: the mm has `mm_users == 2` (sole user plus pin) and identical credentials, caps and LSM label (`vendor/lkl/arch/lkl/kernel/ext_user/mm.c:334-370`). Otherwise it claims a **fresh pool runner** with a cold translator. Execs from `CLONE_VM`/vfork children (every systemd unit spawn) share the parent's mm, so they always take the fresh-runner path, as do service execs that change uid or caps; `da715df` rarely applies | `worker_process.c:4410-4449` | Makes T6 (the cross-process cache) the fix for spawn cost |

## Memory model (no-fault)

| # | Finding | Evidence | Change |
|---|---|---|---|
| M1 | Population runs per 16 KiB block: rehome, GUP of 4 pages, rehome again | `ext_user/mm.c:1586-1610`; 1.84 ms per `mmap`; ~100 mmaps per dynamic exec | One `populate_vma_page_range` per range, then one rehome scan skipping congruent blocks, then one batched projection |
| M2 | Non-shared fork skips VMAs without an `anon_vma` (read-only file text) in `copy_page_range`, so child attach re-populates the whole mm | `memory.c:1133`; `vma_needs_copy`; `mm.c:1516-1543` | For managed mms, copy file PTEs at fork; attach only projects |
| M3 | ~4,500 lines of mm patches (`0187`–`0216`) exist only because nothing faults; most of today's bugs came from them | patch list | Evidence-based decision against `PTRACE_FAULT_PLAN.md` once R1 has measured them |

## Correctness
- C1: poll `-EIO` at about 180 s. The diagnostics from `4dfcbab` haven't run yet.
- Diagnostic scaffolding (operand and register rings, PTE/VMA audits, lease snapshots and traces `0210`/`0211`/`0213`, lock rings, passive frames, stall snapshots) is still compiled into production paths. Gate it all behind the diagnostic and profile flags.

## Required measurement (one run)
- R1: commit `patches/lkl/0217-lkl-kernel-cycle-profile.patch` (written, untested); build HEAD with `--hotpath-ubuntu` and `PS5_LKL_PROFILE=1` plus T7; then **one Python run and one Ubuntu run**.
- Outputs:
  - kernel hotspots and CPU-lease waits;
  - per-process translation, guest and resolve split;
  - exit-kind mix (calls, returns, indirect), which sizes T1/T2;
  - the C1 site;
  - `basic` → `multi-user` time.
