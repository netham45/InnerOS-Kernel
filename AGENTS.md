# LKL / FreeBSD prototype: agent instructions

Read `IMPLEMENTATION_PLAN.md` and, for the in-kernel work, `docs/KERNEL_LKL_PLAN.md` (the spec for the kernel-resident architecture; its K0–K8 milestones and the "In-kernel LKL work" section below govern that work) before implementing. This repository targets a real LKL kernel running Linux x86-64 executables as native FreeBSD processes. QEMU runs FreeBSD, not the Linux applications directly. The target is a multitasking Linux desktop on a separately validated PS5 backend.

## Scope

The supervisor-based M0–M4 milestones of `IMPLEMENTATION_PLAN.md` are independently testable changes; M5 precedes describing a release as multiprocess; M6 onward is roadmap material. The in-kernel milestones K0–K8 of `docs/KERNEL_LKL_PLAN.md` are implemented in order, each with its own acceptance evidence. The external-user-mode architecture supersedes the former prohibition on changing LKL's init/MMU architecture: the Linux `mm` is authoritative and FreeBSD mappings are a projection of its page tables. FreeBSD still owns each native address space and executes projection operations physically.

The plan is source-reviewed, not an already-tested recipe. Inspect the current sources, pin the chosen revision, and treat executable tests as the authority. Source-supported hypotheses, particularly syscall substitution, must pass their capability probes before integration.

## Non-negotiable invariants

- Model rule (user, 2026-11-11; supersedes the 2026-11-10 gpt-6.1-sol-only rule): implementers are a mix of `openai-codex/gpt-6.1-sol` and `anthropic/claude-sonnet-5-5`; review, planning and the main agent run on `anthropic/claude-opus-5-5`. Every spawn sets `model:` explicitly; the default agent model (astra) is never used. An agent's claim about its model is verified from the spawn call, not trusted. Cyber-flag fallback (user): if an agent hits a cybersecurity flag, its task is rerun on `openai-codex/gpt-6-sol` (that exact id). Pinned `sol`/`scout` agents without a model field are acceptable.
- One live LKL instance belongs to the kernel-resident core (`docs/KERNEL_LKL_PLAN.md`). Never continue executing a forked copy of its active kernel state. Linux creates every process; each Linux thread group's native endpoint is an empty FreeBSD process created by the core under its `lkl` kproc and running the core's syscall vector. Endpoints are never independently booted LKL instances. The legacy supervisor/native-runner path (M0–M4) keeps the old rule: workers are native runner executables.
- Kernel-resident code is the architecture (user, 2026-11-11): a native FreeBSD loader module (`kmod/lkl_loader`, `kldload` on GENERIC 14.4 and on the FreeBSD 11.4 fidelity tier) loads the position-independent core blob; on the PS5 the same blob runs from RWX kernel pages the user maps. Still forbidden: enabling the Linuxulator or implementing Linux syscalls on the FreeBSD side, porting UML, substituting QEMU user-mode, or using a Linux VM as the runtime under test. A reference Linux machine may build and validate fixtures only. The core calls BSD entry points (preferring the syscall-level ones) and nothing is linked across the LKL/BSD boundary.
- A Linux guest address is not a supervisor pointer. External-user-mode uaccess must walk the bound task's Linux page tables into LKL physical memory, fault through Linux MM, and preserve partial-copy and `-EFAULT` semantics. The supervisor must not stage ordinary syscall buffers through cross-process copies.
- Native Linux x86-64 syscall numbers enter LKL's generated x86-64 syscall table through `lkl_ext_user_syscall` (reached from the core's per-process syscall vector); they are never sent to BSD or interpreted as asm-generic numbers. Architecture layout shims belong at that kernel entry boundary, not in per-family dispatch.
- The Linux `mm` is authoritative and FreeBSD mappings are its projection. Map installs and permission upgrades are fault-driven and lazy. Unmap, PTE replacement/COW break, and permission downgrade synchronously revoke the mapping in the pmaps of the vmspaces projecting that `mm` only; no global projection barrier is permitted. Native entries are direct 4 KiB; the 16 KiB granule and quartets are removed. FreeBSD still owns each native address space; the core edits only its endpoints' vmspaces/pmaps and `p_sysent`, by design.
- Linux owns task descriptor tables and open-file descriptions. BSD-native descriptors are transport capabilities only; console and virtual-device endpoints are explicit host bridges, not substitutes for Linux kernel file operations.
- A greeting from an LKL-linked FreeBSD program is not execution of a Linux ELF. Keep those milestones and their tests separate.
- Linux task state is authoritative for PIDs, threads, wait, signals, procfs, cgroups, namespaces, seccomp and exec. Native workers and LWPs are execution endpoints, never a second process model.
- The ptrace reference backend and the hand-built `src/linux/*` syscall families were deleted (0c78ff3b) after the external-user parity gate passed; neither exists as a fallback. Do not use instruction-byte scanning as an undocumented fallback. The one documented exception (user ruling, 2026-11-13, so that stock unmodified Wine runs 32-bit Windows programs; plan §3.3 and docs/KERNEL_LKL_SEGMENT_ABI.md §11): on a user `#GP` in 64-bit mode the core may decode ONLY the single instruction at `tf_rip`, ONLY `ff /5` far jmp m16:32 and `48 cf` iretq whose target CS is 0x23 and `8e /4` mov to %fs whose value is 0x63; anything else takes the normal fault path (no general decoder, no scanning, no fallback). `int $0x80` from 64-bit code is identified by its kernel entry stub (never by decoding) and is the i386 ABI for numbers 243 and 123 only. (The translator as syscall-interception transport belongs to the legacy supervisor path only; the in-kernel core uses the per-process syscall vector.)

## PS5 console runs

- Launch only through `ps5/console.py` (and `ps5/loader_run.py` built on it), which refuses to upload or launch unless `console.py ps` answers with the idle process baseline (`ps5/live/baseline-loader.json`) and no payload process. Never call `~/ps5_wayland/tools/ps5ctl` upload/run/launch directly.
- **Literal operator-command lock (user, 2026-11-21):** For an interactive PS5 console request, write down the exact requested action and existing target in working context before any tool call; the only permitted console mutations are those explicitly named. “Kill it and run a new instance” means exact-PID stop of that instance, then relaunch the same already-installed instance with the same prepared core and root. It does **not** authorize another build, re-PREPARE, upload, checksum, installer, test, or diagnostic. An earlier queued test plan never supersedes a newer direct operator request.
- A user “stop” or prohibition immediately cancels pending/in-flight side work; do not resume it or replace it with another plan. Do not start a console mutation if its prerequisite would violate the operator's exclusions. If the literal action cannot be done without an excluded prerequisite, report that specific conflict instead of attempting a substitute. Do not perform extra reads/checks while the operator is waiting, except the minimum exact-PID identity check required to avoid killing the wrong process.
- On handoff, repeat the active operator-command lock and prohibitions to the next console runner before any console action. A success report must say only what actually happened; do not claim the requested build or restarted session from a launch command alone when its state is unverified.
- When a run leaves the console needing a restart, tell the user.
- Code invariants (design rules, not run policy): new diagnostics and features are compiled out by default (a default-off knob); the kernel-resident core never prints from mm/fault/fork paths while holding the lease, PTL, mmap lock, pi_lock or an rq lock (diagnostics count into memory and are read through typed snapshots or the log ring; test-only operations stay behind the default-off `LKL_CORE_TEST`); the legacy userland supervisor makes no host-side calls that touch other processes (sysctl, cpuset/setid, rtprio_thread, procctl, ptrace) or change scheduling priority without that being a reviewed change. The kernel-resident core edits its own endpoint processes' pmaps and `p_sysent` by design (KERNEL_LKL_PLAN §3).
- Read `ps5/KNOWN_FACTS.md` before proposing designs.

## In-kernel LKL work (user, 2026-11-11; `docs/KERNEL_LKL_PLAN.md` §9 overrides, binding for K0–K8)

- Architecture and spec: `docs/KERNEL_LKL_PLAN.md`. The core targets the FreeBSD 11 KPI (the PS5 base); 14.4 differences live only in the native loader's adapter thunks. Acceptance tiers: unmodified GENERIC 14.4 with `kldload lkl_loader.ko`, and the FreeBSD 11.4 fidelity tier loading the blob with no thunks.
- NOTHING from this work runs on the PS5 until the user/Main says so. All development and testing is native, in the disposable VMs on `kvmhost` (slots assigned by Main; stay inside your slot directory and ports), through `scripts/kvm-kmod.py`. Agents working on it never touch `ps5/console.py`, `ps5ctl` or the console. When PS5 runs start they follow "PS5 console runs" above.
- Implementers are `openai-codex/gpt-6.1-sol` and Sonnet; review, planning and the main agent run on Opus (the model rule above).
- Build-hold protocol: during a BUILD HOLD declared by Main nobody edits `core/`, `kernel/`, `kmod/`, `tools/lklctl`, `fixtures/`, `scripts/core-k*.py` or `scripts/kvm-kmod*`; prepare changes in a scratch copy and apply them after the all-clear. Private builds (`make core-blob PRIVATE=<name> LKL_CORE_TEST=1`) and VM runs from archives or private source copies stay allowed. Formal acceptance runs use `git archive <commit>` drivers, fixtures, loader and lklctl plus the sealed blob and bundle, never the live tree.
- `kernel-lkl` in `~/lkl-kernel` is the in-kernel integration branch. It is never merged to `main` without the user. There is no checkout, stash, reset or rebase in that worktree. One shared worktree is mandatory (user, 2026-11-12: no disk for per-feature worktrees); private builds are deleted after archiving their evidence.
- Syscall fast paths (raw-syscall fast table, including the identity path) are part of the plan (user directive) and stay opt-in (boot flag, default off) until VM-proven.
- Only the main agent (or the committer it names) commits; other agents do not run `git commit/checkout/stash/reset/rebase` and send exact file paths instead.
- Evidence: failed attempts are never overwritten or deleted; a rerun gets new output filenames and every real exit status stays recorded. Distinguish written code from executed tests in every report. Fix the code, not the symptom: no signal special-casing and no knobs for fixes; the core passes the kernel command line through unchanged; no seed-specific values (addresses) hardcoded in the core.

## Branches and merging

- One `main` branch, checked out at `~/lkl-ps5-launch`. Code merges into `main` only after it has been tested (native run and/or PS5 run, as appropriate to the change), with the evidence in the merge commit message.
- At most 3 active sub-branches at any time, each with one owner. Old branches are archived as `archive/*` tags, not kept as branches.
- The M:N console ELF is built by `ps5/build-mn.sh`. Its only compile-time knobs are the `NAME=value` lines of `build/mn.mk` (at most four `-DPS5_*`); fixes are unconditional code, so a new fix never adds a flag. The kernel is `kernel/` over the commit pinned in `kernel/.upstream`; there is no patch chain.
- Every console ELF is built from a git commit; record that commit in `ps5/RUNS.tsv`. Do not create new full source-tree copies under `build/stage-work`; that directory is read-only history.

## Implementation and testing

Keep native platform details under `host/freebsd`. Keep raw FreeBSD register structs and native errno out of portable interfaces. Maintain explicit native-bootstrap and Linux-execution phases. Keep per-LWP tracing state and classify stops using actual event flags.

Use small, reviewable changes. Preserve existing user files and uncommitted work. Download VM images only from the documented official source, verify checksums, and keep an immutable base plus disposable overlay. Provisioning must not modify the developer's host kernel, firewall, physical disks, or unrelated VMs.

Record source SHAs, image checksums, versions, effective LKL configuration, real exit statuses, timeouts, serial output, and structured traces. Do not infer success from a printed PASS alone or lose exit status through a logging pipeline.

If a capability test fails, preserve a minimal reproducer and `artifacts/BLOCKER.md`. Do not fabricate successful logs, a known-good SHA, a working build, or PS5 capabilities. When execution is unavailable, distinguish written code from tests actually run. Run only trusted fixtures in the disposable VM; this prototype is not an established security sandbox.

## Large files

Source files over ~2000 lines are cut into cohesive pieces (`*.inc`) that the main `.c` `#include`s in place (one translation unit, so code generation is unchanged). Edit the piece that holds the function; a piece is not compiled on its own. Tests that assert on source text use `tests/_src.read_source()`.

## Orchestrator conduct (user, 2026-11-08; binding)

- Answering fast is not progress; it is the exact opposite. Impulsive answers or actions taken to look fast are the single most destructive and disruptive thing Main can do.
- Before any reply or action, work out exactly what was asked, check it against the user's standing instructions and the evidence, and only then act. Never state a guess as a fact.
- No instruction from the user is optional.
- Code the PS5 alone executes is never natively proven; an audit or code reading is not proof.
- A failed wake turn (provider filter, rate limit or usage-limit error) is not an agent failure. The agent recovers on its own or after a plain re-message. Main never treats it as fatal, never replaces the agent, never reassigns its work, and never spawns a substitute; it resends a plain message at most once and waits.
- Model rule: see the first non-negotiable invariant (single statement).
