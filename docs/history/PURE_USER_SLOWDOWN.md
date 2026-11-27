# Pure user-mode slowdown on the PS5 (bw_mem 492-581x, matrix 122x, nop 90x)

This is a read-only analysis: nothing was built or run. The measured build was the bench ELF `build/bench-sweep/stage/lklfb-bench-busybox-init.elf`, which is 492c7aa plus the diag diff. **The flag was 1:** `runner_child_main` calls `runner_translator_install` at 0x52ba9, and that call only exists under `#if RUNNER_LOCAL_TRANSLATION` (runner.c:136-139). It is not a profile build (there are no `lkl_profile` symbols). It is not a diagnostic build either: the dispatcher at 0x842c5 contains no DISPATCH_BREADCRUMB code. Anything not read directly is marked [INFERENCE].

## The stupid thing

**Every guest instruction that touches memory makes two complete trips through the C-style dispatcher, and there is no fast path at all.**

- Every instruction with `memory_count != 0` is emitted as `emit_guarded_copy` (translation_emit.c:1779-1783). That covers plain loads, ALU ops with a memory operand, stores, PUSH and POP (x86_decoder.c:1073-1085). The guarded copy has three parts:
  - a guard stub that jumps to `freebsd_translation_dispatch_memory_enter` (translation_emit.c:815-856);
  - the original instruction;
  - a post stub that **always** jumps to `freebsd_translation_dispatch_memory_post` (translation_emit.c:858-894).
- **Each dispatcher entry does a lot of work** (translation_dispatch.S):
  - It stores all 15 GPRs (DS:114-161), switches stacks, and runs `pushfq; popq` (DS:164-166).
  - It checks the canary and zeroes 11 context fields (DS:170-187).
  - It polls pause through three dependent loads (DS:236, 1218-1232).
  - It recomputes the effective address from the record, with about 40 validation branches (DS:266-380).
  - It runs `.Lcheck_memory` (DS:621-723):
    - a linear loop over every protected range, with an `incq RANGE_ITERATIONS` memory read-modify-write on each iteration;
    - a loop over the shared ranges.
  - Under the flag the shared ranges are the **entire user domain** (`rt_shared_ranges` returns [0, 0x800000000000), runner_translator.c:1089-1099). So every access is "shared" and goes on to `.Lcheck_resident` (DS:733-888): 5 pushes, a hashed probe of the descriptor table, and 5 pops.
  - It then restores 14 GPRs plus `popfq` (DS:1286-1317) and ends in an indirect `jmp *%gs:TARGET` that is shared by every transition.
- **The post trip repeats** the save, flags, zeroing, pause poll and restore, only to jump to the next instruction (DS:565-618).
- This holds even for plain DIRECT memory with delta 0. The memory_post trip is only needed for REP, POST_NOTIFY and SHARED cases.

**Cost from the code**, for one 1-operand access with N≈5 protected ranges:
- about 490 dynamic instructions and **about 113 stores**, 2 POPFQ and 2 indirect jumps;
- Zen 2 sustains 1 store per cycle, so the floor is about 113 cycles. The estimate is **about 250 cycles** [INFERENCE: IPC ≈ 2].

**The measurements match this exactly.**
- `bw_mem rd` executes 32 guarded `add disp(%rdx),%eax` per 512 bytes. I disassembled the static binary: the 32-load `add disp(%rdx),%eax` loop is at 0x402870-0x402923, ending `add $0x200,%rdx`. That is 16 bytes per guarded instruction.
  - 223.52e6 B/s ÷ 16 = 14.0 M guarded/s, or **71.6 ns each**.
- `bw_mem cp` executes 64 guarded instructions per 512 bytes (a load and a store per element).
  - 108.48e6 ÷ 8 = 13.6 M/s, or **73.7 ns each**.
- Two different kernels give the same cost per *instruction*. The cost is per memory instruction, not per byte.
- 72 ns is about 250 cycles at 3.5 GHz. Native runs about 0.7 cycles per load.
- After the 5900X's clock advantage, that predicts the observed roughly 500x.

**Ruled out for bw_mem**, from `artifacts/ps5/20261022T183331Z-bench3/04-payload-log.stdout` (bw_mem rd is pid 85, worker 6873):
- Supervisor work: the whole 3 s run made `control_requests` 130 (127 RESUME), with `pin_stops` 0 and `revocations` 0. There is no SHARED_PRE, MIXED scratch or pin traffic in the loop.
- Retranslation: there are only 8 `translation_fetch_fault_classification` events. Seven fall at 36596202-36596216 ms (startup) and one at 36599209 ms (the end). The loop itself has none.

## Ranked causes

| # | Cause | Evidence | Cycles per event | Expected speedup if fixed |
|---|---|---|---|---|
| 1 | Two full dispatcher round trips per memory instruction; the user domain is all "shared", so there is no inline path | TE:1779-1783, 815-894; DS:114-187, 225-618, 1286-1317; RTR:1089-1099 | about 250 per memory instruction (store floor about 113) | **1a.** Drop the post trip for the plain case (the guard sets a `%gs` post target that jumps straight to the continuation; flag-free): about 1.8x. **1b.** A lean guard entry (spill 2-3 registers + flags, no 11-field zeroing, no pause poll in the guard, O(1) range check): about 4-5x. **1c.** An inline guard in the emitted block (BMI2 flag-free address math, flag liveness, one coalesced check per base register per block, e.g. bw_mem's 32 loads off `%rdx` become one check): ~100-400x on bw_mem, to within a small factor of native |
| 2 | No block chaining: every exit, Jcc and JMP included, is a full save, pause poll, hash lookup and restore | `exit_direct_link_safe=false` at TE:335, 1533-1534, 1601-1602; lookup DS:1146-1199; CACHE_AUDIT D11 | about 150 instructions, ~45 stores: **~100-130 cycles per block exit** | Chain direct edges and poll pause at the head of linked blocks (or unlink on pause): ~1-5 cycles. Matters once #1 is fixed. On short loop blocks like the nop loop (64 nops), about 5-8x |
| 3 | CALL/RET/indirect go through the dispatcher with `check_memory` + `check_resident` on [rsp] | DS:902-931, 1033-1060, 1085-1110 | about 200-250 per call or return | Return cache plus an inline indirect-branch lookup. Big for qsort (the comparator is an indirect call) and for call-heavy code |
| 4 | Linear protected-range scan with a memory-counter increment on each iteration, inside every guard | DS:659-694; N = 2 + `rt_ranges` (RTR:1062-1086); bench `private_ranges` 2-3, so N≈4-5 | ~6-8 per range, about 30-40 per guard | Part of 1b/1c (sorted ranges or one bound compare; drop the counter) |
| 5 | Pause poll at every entry: three dependent loads into the control page | DS:1218-1232 | ~5-15 (more if the line is shared with supervisor writes) [INFERENCE] | Part of 1b/2 |
| 6 | REP chunking at 4 KiB edges | DS:445-476, 565-591 | ~500 cycles per 4 KiB chunk, about 0.1 cycles/byte | Negligible, low priority. memcpy's 288x is lower than cp's 581x because glibc uses REP/vector forms with fewer instructions per byte [INFERENCE] |
| 7 | MIXED / native-MIXED / SHARED_PRE | bench3 worker 6873: `pin_stops` 0, `control_requests` 130 | 0 in the loop | Not a cause for these benchmarks |
| 8 | Instrumentation or profile build | no `lkl_profile` symbols; no breadcrumb in the dispatcher disassembly. Only the always-on `incq` counters remain (GUARDED_INSTRUCTIONS DS:226, RANGE_ITERATIONS, HITS) | a few cycles | Negligible |
| 9 | Translations invalidated or redone in the loop | no fetch faults in the timed window | 0 | Not a cause |
| 10 | Low clock or descheduling | Pending: the CPU/scheduling scout's results were not in when this was written. Indirect argument: 72 ns per guarded instruction against an architectural floor of about 113 stores (≈113 cycles) requires a sustained clock of at least ~1.6 GHz with no stalls. The ~490-instruction model fits only at about 3.5 GHz and IPC ≈ 2, so throttling or a half-core share is unlikely to be the main factor [INFERENCE] | — | Unknown; probably at most 1.5x |

Notes on the other user-CPU rows:
- **stress-ng nop is mostly not user CPU.** One bogo op is 1024 iterations of a 64-nop loop, plus two `stress_time_now()` calls, which call `clock_gettime`.
  - The bench log shows `vdso=0` on every PS5 cmdline (runtime_stage.c:726; INTEGRATION_16K.md:459-462). The translator's time fastcall is also off: RTR:1247 sets `time_fastcall_pc = 0`.
  - So both clock reads are full Linux calls. 202 µs per op ≈ 2 × ~80 µs of clock calls + 1024 exits × ~40 ns (cause #2).
  - Re-enabling vvar time (CACHE_AUDIT D10) is the fix for that part.
- **matrix (122x)** is FP operations with memory operands, so it pays the same cost as cause #1 [INFERENCE].
- **qsort's "0 ops in 5 s"** is consistent with causes #1 and #3 at a few hundred times slower: native takes 33 ms per op, so one op would need more than 5 s. It is not a separate bug [INFERENCE].

## Cheapest decisive PS5 checks (each one boot, at most 180 s, existing binaries in the bench image)

1. **Cause #1: per-instruction versus per-byte.** In one boot, run `bw_mem 1m rd`, `bw_mem 4k rd`, `bw_mem 1m bzero` and `bw_mem 1m bcopy` (about 4 s each).
   - Prediction: `rd` at 1m and 4k gives the same MB/s, about 72 ns per 16 bytes, because cache size doesn't matter.
   - `bzero`/`bcopy` go through glibc REP/vector paths with far fewer instructions per byte, so they should be 10-100x faster than `rd`/`cp`.
   - If they are also stuck around 100-200 MB/s, cause #1 is wrong.
2. **Cause #1, direct.** This needs one supervisor-side trace line, which the agent that owns builds would add.
   - At runner exit, print the context counters TRANSLATION_CONTEXT_GUARDED_INSTRUCTIONS, HITS and RANGE_ITERATIONS. They are already counted in the dispatcher but are not printed under the flag.
   - Prediction for bw_mem rd: guarded instructions ≈ bytes ÷ 16, and HITS ≈ bytes ÷ 512.
   - Divide wall time by `guarded + hits`. That gives the per-trip cost and settles #1 against #2.
3. **Cause #2: exit cost.** Same run with the same counter: `stress-ng --nop 1 --timeout 5`.
   - Prediction: HITS ≈ 1024 × ops, with (5 s − 2·ops·80 µs) ÷ HITS ≈ 35-45 ns.
4. **Cause #10: clock.** With the counter from check 2: cycles per guarded instruction = 72 ns × f.
   - The dispatcher has about 490 instructions per guarded access. An implied IPC above about 3 means the clock is not throttled. As a cheaper alternative, run `stress-ng --nop` alone versus with a second idle runner.
5. **Ruled-out causes #7 and #9** are already settled from bench3: 130 requests and 0 pins for a 3 s bw_mem, and no fetch faults in the loop.

## Recommended order

1. **1a**, then **1b**: dispatcher-only changes, no emitter ABI change, about 4-9x combined.
2. **1c**, an inline flag-free guard with per-block coalescing. This is the real fix and reaches roughly native speed on loads and stores.
3. **#2**, chaining, and **#3**, the return cache, together with the JIT_CACHE_PLAN quiesce, because linking makes invalidation more expensive.

The absence of native signals in PS5 fork children (XlateMove9) rules out relying on hardware faults instead of software guards. That makes **1c**, not guard removal, the endpoint.
