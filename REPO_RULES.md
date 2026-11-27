# Repository rules

This file collects the source-reviewed project rules by topic. Every rule traces to an actual user message or to `AGENTS.md` / `IMPLEMENTATION_PLAN.md`; each includes its context and quoted sources. Later user messages override earlier instructions when they supersede them in the same scope. Historical task directions are identified as such. All user-message timestamps are UTC.

## Architecture and product goals

### Desktop completion

**Rule:** The goal is a working Ubuntu desktop with full systemd; SSH with a full PTY is a milestone, not completion.

**Context:** The user clarified boot expectations, then objected when SSH access was treated as the whole task despite broken desktop prerequisites.

**Sources:** "just to clarify the goal is to run full systemd with ubuntu running to the point I can SSH into it and get a full pty and shit" (user, 2026-10-15T16:25:19.054Z); "The task isn't get SSH running, that's a fucking milestone. The task is get a full fucking desktop going." (user, 2026-10-16T11:22:54.613Z).

### Linux semantics and native workers

**Rule:**

- Keep one supervisor-owned LKL instance and native FreeBSD workers. LKL owns Linux semantics and the authoritative Linux process model; BSD supplies execution, address spaces and internal process control. Procfs must reflect actual process state; systemd 255 needs a minimal cgroup hierarchy, without necessarily implementing resource controllers.

- Do not forward Linux application syscalls directly to BSD. LKL/the compatibility layer owns their Linux semantics; BSD supplies native execution, address spaces and internal process-control primitives.

**Context:**

- The user supplied architectural direction separating native execution from Linux task semantics.

- The user initially proposed native BSD syscall handling, withdrew that idea, then explicitly assigned semantic ownership. This is not a ban on the host operations needed to realize LKL decisions or on explicitly specified host bridges.

**Sources:**

- "Goal remains **boot an Ubuntu userspace image with systemd**, using one supervisor-owned LKL instance and native FreeBSD workers."; "**Do not forward Linux syscalls directly to BSD.** LKL/the compatibility layer owns Linux semantics; BSD supplies execution, address spaces and internal process-control primitives."; "Use **one authoritative Linux process model**"; "User accepts **procfs emulation**, provided it reflects actual process state rather than canned entries."; "**systemd 255 needs a minimal cgroup hierarchy; resource controllers can be omitted.**" (user-supplied architectural direction, 2026-10-12T14:35:29.230Z). The intervening process-model list explicitly covers PID/TID, parents, fork/exec, FD inheritance/CLOEXEC, signals/signalfd, exit/zombies/SIGCHLD/wait, procfs and cgroups.

- "Do not forward Linux syscalls directly to BSD. LKL/the compatibility layer owns Linux semantics; BSD supplies execution, address spaces and internal process-control primitives." (user, 2026-10-12T14:35:29.230Z; bullet's Markdown emphasis omitted). Also `IMPLEMENTATION_PLAN.md:13`: "Directly handing application syscalls to BSD is forbidden."

### Linux fork and exec semantics

**Rule:**

- Linux fork/exec semantics go through LKL rather than being handed directly to BSD.

- Linux fork/execve must go through LKL, rather than being handed directly to BSD as their semantic implementation.

**Context:**

- The user corrected the agent's interpretation that rejecting direct BSD forwarding barred lifecycle work altogether. This supersedes the earlier request for direct BSD-backed lifecycle syscalls on October 12.

- After the user abandoned the earlier direct-BSD proposal, Main incorrectly treated that withdrawal as barring further work. The correction distinguished Linux lifecycle semantics from the native process-control operations that implement LKL's decisions.

**Sources:**

- "fork/execve need to go through lkl instead of bsd, I never barred all work I just barred directly handing them to bsd." (user, 2026-10-13T04:10:04.053Z). Earlier, superseded: "make exec/fork/etc... and relevant syscalls call bsd directly instead of trapping and redirecting" (user, 2026-10-12T13:19:54.718Z).

- "you're not blocked quit wasting time fork/execve need to go through lkl instead of bsd, I never barred all work I just barred directly handing them to bsd." (user, 2026-10-13T04:10:04.053Z). Earlier conflicting instruction: "make exec/fork/etc... and relevant syscalls call bsd directly instead of trapping and redirecting" (user, 2026-10-12T13:19:54.718Z); withdrawn by "I dropped the 'run native syscalls' part of the plan. It was flawed." (user, 2026-10-12T13:55:24.377Z).

### Unmodified host and guest binaries

**Rule:**

- Do not modify FreeBSD or rewrite on-disk Linux binaries; permitted instrumentation/translation is in memory.

- Keep on-disk guest Linux binaries unchanged. Do not preprocess/rewrite every ELF to make it executable under this system; permitted in-memory instrumentation/translation is a separate mechanism.

**Context:**

- The architecture explicitly preserved the host kernel and guest files; the user later rejected a proposal to edit every ELF before execution.

- Main proposed padding and rewriting installed ELF files to achieve 16 KiB load-segment congruence. The user rejected that spec change. The original summary's unqualified ban on “editing or rewriting guest ELFs” omitted the user's explicit permission for in-memory translation.

**Sources:**

- "User permits **in-memory instrumentation/translation**; on-disk Linux binaries and FreeBSD kernel remain unchanged." (user, 2026-10-12T14:35:29.230Z); "OF FUCKING COURSE WE CAN'T FUCKING EDIT EVERY ELF BEFORE WE RUN IT" (user, 2026-10-23T01:03:24.974Z).

- "User permits **in-memory instrumentation/translation**; on-disk Linux binaries and FreeBSD kernel remain unchanged." (user, 2026-10-12T14:35:29.230Z). "OF FUCKING COURSE WE CAN'T FUCKING EDIT EVERY ELF BEFORE WE RUN IT" and "GET THE FUCKING SYSTEM BUILT TO FUCKING SPEC, STOP TRYING TO CHANGE SPEC" (user, 2026-10-23T01:03:24.974Z; excerpts).

### Runtime architecture boundaries

**Rule:** Do not enable Linuxulator, add BSD kernel modules, port UML, substitute QEMU user-mode for application execution, use a Linux VM as the runtime under test, or modify the FreeBSD kernel.

**Context:** These are architecture boundaries: native FreeBSD workers execute Linux applications with LKL providing Linux semantics. They do not forbid a reference Linux build/fixture-validation machine or QEMU hosting the FreeBSD development machine.

**Sources:** "Do not enable Linuxulator, add a BSD kernel module, port UML, substitute QEMU user-mode, or use a Linux VM as the runtime under test. A reference Linux machine may build and validate fixtures only." (`AGENTS.md:14`). "we can't modify freebsd you fucking dipshit" (user, 2026-10-12T12:28:11.983Z). `IMPLEMENTATION_PLAN.md:27–31` additionally requires the unmodified official FreeBSD kernel and says no kernel build belongs to the runtime path.

### Implement the established specification

**Rule:** Implement the established specification rather than changing it to accommodate an implementation proposal.

**Context:** The user rejected changing the ELF requirement and reaffirmed that the working zygote route was not available for redesign.

**Sources:** "GET THE FUCKING SYSTEM BUILT TO FUCKING SPEC, STOP TRYING TO CHANGE SPEC" (user, 2026-10-23T01:03:24.974Z); "The zygote route was never up for alteration ir debate." (user, 2026-10-23T04:29:09.502Z).

### PS5 zygote and runner creation

**Rule:**

- Preserve the PS5 zygote route: create the zygote before LKL initializes; load the runner into a forked child, and do not fork the large active supervisor. Workers started by Wayland are zygote forks from Wayland, not elfldr-spawned zygotes.

- Do not replace worker fork with elfldr spawning or propose dropping fork.

- PS5 workers must use the zygote route, not be spawned through elfldr or replace that route with a native runner fork. Load the runner into a zygote-forked child rather than depending on native execve of unsigned binaries. This does not ban Linux guest execve mediated by LKL.

- On the PS5, create workers through the zygote route, not by replacing it with the implementation plan's posix_spawn/native-spawn preference. Fork the zygote before LKL is initialized; never continue a forked live LKL kernel.

**Context:**

- The unsigned-exec limitation motivated the zygote design; the user later rejected rewriting it and clarified its relationship to Wayland.

- The user rejected an unapproved worker-spawn alternative.

- The user supplied the zygote plan because unsigned native binaries could not be execve'd. They later rejected an unapproved elfldr worker-spawn route and then rejected replacement of the working zygote design. The newest relevant correction reiterates that even Wayland-started workers would be zygote forks, not elfldr-spawned zygotes.

- IMPLEMENTATION_PLAN.md line 1171 describes a native FreeBSD runner-creation preference. The user's PS5 plan supplied the zygote workaround for unsigned exec, later clarified that the fork occurs before supervisor initialization, and explicitly rejected altering the zygote route. This is a platform-specific clarification, not removal of the one-live-LKL invariant.

**Sources:**

- "Use a \"zygote\" payload that only forks. The runner is loaded into the forked child by mapping its code RX (`mmap` RX or the JIT alias) and jumping to it. Never fork the big supervisor." (user-supplied PS5 plan, 2026-10-17T17:38:02.081Z); "I'd suggest fork the zygote off of lkl before lkl has initialized or done anything to get the first worker" (user, 2026-10-19T21:37:19.358Z); "The zygote route was never up for alteration ir debate." (user, 2026-10-23T04:29:09.502Z); "Workers started by wayland would be zygote forks from wayland. Zygote doesn't run from elfldr." (user, 2026-10-23T11:13:56.225Z).

- "DO NOT FUCKING SUFGEST DROPPING FORK AGAIN! YOU MUST BE COMPLETELY FUCKING RETARDED IF YOU THINK WE'RE USING ELFLDR FOR THAT!" (user, 2026-10-20T12:45:47.110Z); "the elfldr spawn route for workers was never approved, it was a rogue agent, it should never have been implemented in any capacity." (user, 2026-10-21T03:28:09.026Z).

- "2. **No `execve` of unsigned binaries.** Use a \"zygote\" payload that only forks. The runner is loaded into the forked child by mapping its code RX (`mmap` RX or the JIT alias) and jumping to it. Never fork the big supervisor." (user, 2026-10-17T17:38:02.081Z; excerpt). "the elfldr spawn route for workers was never approved, it was a rogue agent, it should never have been implemented in any capacity." (user, 2026-10-21T03:28:09.026Z). "The zygote route was never up for alteration ir debate." (user, 2026-10-23T04:29:09.502Z). "Are you fucking retarded? Workers started by wayland would be zygote forks from wayland. Zygote doesn't run from elfldr." (user, 2026-10-23T11:13:56.225Z).

- "Prefer `posix_spawn` for runner creation, or a separately created single-threaded spawner if needed." (IMPLEMENTATION_PLAN.md, line 1171); "Use a \"zygote\" payload that only forks. The runner is loaded into the forked child by mapping its code RX (`mmap` RX or the JIT alias) and jumping to it. Never fork the big supervisor." (user, 2026-10-17T17:38:02.081Z; line 21747); "Not available: posix_spawn fails with EACCES and ptrace with EPERM, so workers have to be started some other way. < I'd suggest fork the zygote off of lkl before lkl has initialized or done anything to get the first worker" (user, 2026-10-19T21:37:19.358Z; line 26340); "The zygote route was never up for alteration ir debate." (user, 2026-10-23T04:29:09.502Z; line 34927).

### Native execution and limited translation

**Rule:**

- Guest instructions must execute natively rather than through per-instruction emulation; translation performs the minimum needed for LKL mediation and the page-size mismatch.

- Limit translation to routing syscalls through the library and handling 16 KiB host versus 4 KiB guest pages; do not introduce additional runtime mechanisms beyond the permitted syscalls and page maps.

- Do not emulate guest instruction execution, including memory operations, stack operations, and CALL/RET. Those operations must execute natively; translation is limited to handling syscalls through the library and the 16 KiB/4 KiB page mismatch.

**Context:**

- The user was reacting to a proposal to emulate MOV/MOVZX/MOVSX/MOVS/STOS, stack operations and CALL/RET per thread.

- The user restated the scope while rejecting memory-emulation and ptrace-based alternatives.

- Main presented a design that emulated MOV-family instructions, string operations, stack operations and CALL/RET per thread. The user rejected that execution model, then later restated the permitted translation scope. This does not prohibit the explicitly allowed translation itself.

**Sources:**

- "you can't emulate these per thread. the entire point of this architecture is that shit like that runs bare metal." (user, 2026-10-19T23:53:03.280Z); "WE DO TRANSLATION TO DO THE BARE FUCKING MINIMUM TO GET IT HANDLED BY LKL" (user, 2026-10-19T23:54:50.779Z); "The only thing we do is fucking translate code to handle fucking syscalls over our library and to handle 16->4k pages" (user, 2026-10-22T19:16:51.129Z).

- "The only thing we do is fucking translate code to handle fucking syscalls over our library and to handle 16->4k pages" (user, 2026-10-22T19:16:51.129Z); "WHAT FUCKING PART OF THE ONLY GODDAMN THINGS YOU ARE ALLOWED TO FUCKING DO BE GODDAMN SYSCALLS AND FUCKING PAGE MAPS DO YOU NOT FUCKING UNDERSTAND?!" (user, 2026-10-22T19:39:48.049Z).

- "- Emulated per thread, with no peers stopped: MOV, MOVZX, MOVSX, MOVS, STOS, stack operations, and CALL/RET. < you can't emulate these per thread. the entire point of this architecture is that shit like that runs bare metal." (user, 2026-10-19T23:53:03.280Z; excerpt). "I don't fucking know how I can make it any clearer than I already have: The only thing we do is fucking translate code to handle fucking syscalls over our library and to handle 16->4k pages" (user, 2026-10-22T19:16:51.129Z).

### Signal-free translation and internal demand paging

**Rule:**

- Do not depend on catching BSD faults or signals in the translation/memory path. Kernel-internal demand paging for first touch is allowed; it is not excluded by this rule.

- Do not rely on BSD faults or BSD signals for the PS5 translation/memory path.

- Use kernel demand paging inside the memory objects as the first-touch path; the user approved that mechanism. The user also approved the proposed whole-VMA copy fallback. These approvals do not grant permission to intercept BSD faults or signals, or establish a general exemption from the memory-waste budget.

**Context:**

- Fork-child signal interception was not working on the PS5, so the user required a signal-free path. The user later emphasized that uncatchable faults were a platform limitation, not an arbitrary restriction. When Main asked whether internal demand paging also counted as forbidden BSD faults, the user subsequently approved that first-touch mechanism.

- The user first requested a signal-free translation route and then restated that BSD fault/signal dependence was unacceptable.

- The user initially asked whether eager population could use on-demand-zeroed objects. Main then explicitly requested approval for kernel demand paging as the first-touch path and for a whole-VMA copy fallback; the user approved both. Here the kernel services demand paging internally, rather than the runner catching a fault. The approval is a design ruling, not evidence that the mechanism had been tested: the user also asked whether testing was needed.

**Sources:**

- "okay so I guess we do need to pivot to not using signals in the code translation path." (user, 2026-10-21T00:18:15.739Z; excerpt). "Faults from BSD are not acceptable to rely on. Signals from BSD are not acceptable to rely on." (user, 2026-10-22T19:58:57.687Z; excerpt). "No shit they can't work here. That's not my requirement, it's a fucking fact of the platform!" (user, 2026-10-22T21:09:03.216Z). Later qualification: "- ruling 1 (kernel demand paging as the first-touch path); < fine (do we need to test this at all first?)" (user, 2026-10-22T22:22:51.462Z; excerpt).

- "we do need to pivot to not using signals in the code translation path" (user, 2026-10-21T00:18:15.739Z); "We need to get the memory route resumed under a new agent with the added constraint that we don't get signals." (user, 2026-10-21T02:18:24.128Z); "Faults from BSD are not acceptable to rely on. Signals from BSD are not acceptable to rely on." (user, 2026-10-22T19:58:57.687Z).

- "Can we do eager population with on-demand zeroed memory objects?" (user, 2026-10-22T21:14:02.262Z; main session JSONL line 34085). Later: "- ruling 1 (kernel demand paging as the first-touch path); < fine (do we need to test this at all first?)" and "- the whole-VMA copy fallback in ruling 3; < fine" (user, 2026-10-22T22:22:51.462Z; main session JSONL line 34112). The preceding assistant message at line 34111 supplies the proposal's context only, not independent authority.

### Ptrace and debugger scope

**Rule (corrected by the user, 2026-10-28):**

- Ptrace is NOT ruled out for production. The only established fact is that ptrace does not work from forks and does work from the main elfldr-executed process (the supervisor). A supervisor thread attaching ptrace to runners to catch and handle their page faults is an allowed production direction (`PTRACE_FAULT_PLAN.md`).
- Only the old ptrace *reference interception backend* (syscall interception via ptrace, `AGENTS.md:21`) stays deleted. It was rejected for its massive speed cost: stopping on every syscall. Fault handling only stops on page faults, which is a different thing (user, 2026-10-28: "the old syscall ptrace system was rejected because it had massive speed implications").
- Source: "ptrace was never ruled out as part of production. I don't know why you have that rule. It was determined it doesn't work from forks but works from the main process, that's literally all we ever determined." (user, 2026-10-28).

**Context:**

- After banning ptrace, the user asked whether a debugger could redirect faults, then said faults might be unnecessary if on-demand-zero objects and cache fixes worked. Those later messages qualify the earlier ban; they do not order new ptrace probes or prohibit all future investigation.

- At 19:37 the user expressly said ptrace was banned. Later the same evening the user themselves raised a debugger-based fault-handler design, then said the main ELF's ptrace capability was already settled and that faults might be unnecessary with demand-zero objects. These later messages qualify the earlier blanket wording; they are a question and a capability statement, not an instruction to implement or probe a debugger path. The fixed spec independently excludes the ptrace reference backend as a production fallback.

**Sources:**

- "ptrace is also banned so idk why it's talking about ptrace" (user, 2026-10-22T19:37:12.232Z); "can we get faults by having every fork either act as a debugger attached to itself or by having a debugger process/thread that redirects them to a handler vector when they throw specific faults?" (user, 2026-10-22T21:14:02.262Z); "We already know that the main .elf that was exec'd by elfldr can do ptrace, that's settled. But it sounds like faults may not be needed if the on demand zeroed objects work and the cache evicting/reuse/mapping gets fixed." (user, 2026-10-22T21:16:41.762Z).

- "ptrace is also banned so idk why it's talking about ptrace" (user, 2026-10-22T19:37:12.232Z). Later: "oh wait, can we get faults by having every fork either act as a debugger attached to itself or by having a debugger process/thread that redirects them to a handler vector when they throw specific faults?" (user, 2026-10-22T21:14:02.262Z; excerpt). "We already know that the main .elf that was exec'd by elfldr can do ptrace, that's settled. But it sounds like faults may not be needed if the on demand zeroed objects work and the cache evicting/reuse/mapping gets fixed." (user, 2026-10-22T21:16:41.762Z; excerpt). "The ptrace reference backend and the hand-built `src/linux/*` syscall families must be deleted after the external-user parity gate passes; neither is a production fallback." (`AGENTS.md:21`).

### Remove superseded backends

**Rule:** Remove the superseded reference backend and deprecated route instead of retaining them as baggage.

**Context:** The user explicitly said the exploratory reference backend had been superseded, then requested removal of a deprecated route that kept causing problems. This later removal instruction supersedes the October 13 proposal's temporary retention of a reference backend during qualification.

**Sources:** "I instructed you to drop the reference backend literal days ago. It's pointless, I don't care about it. It was a first \"how to do\" exploration that was superseded and now we're looking at superseding the thing that superseded it. Please stop trying to cling on to old baggage." (user, 2026-10-17T21:46:28.868Z); "tbh you should probably get the deprecated route removed instead of continually running into issues with it" (user, 2026-10-19T00:48:09.122Z). Fixed-spec counterpart: `AGENTS.md:21` requires deleting the ptrace reference backend and hand-built syscall families after the external-user parity gate, not keeping them as production fallbacks.

### Research prior art

**Rule:** Research and use prior art as the basis for the implementation, rather than treating it as optional.

**Context:** The user objected that memory/cache design was proceeding without consulting existing systems.

**Sources:** "Also why the fuck are you not looking for prior art to fucking base your system off of?! How many fucking times do I need to say that exact same fucking thing before you realize it's not fucking optional?!" (user, 2026-10-22T19:59:44.561Z).

### Keep the implementation simple

**Rule:** Simplify the current implementation rather than over-engineering it.

**Context:** The user was rejecting the complexity of the proposed solution, not establishing a measurable ban on every abstraction.

**Sources:** "You're fucking making ALL OF THIS more fucking work than it needs to be because you're over-engineering it" (user, 2026-10-23T01:05:05.922Z).

### Lifecycle and warm-run performance

**Rule:** Target essentially zero-cost fork/exec; 100 ms is unacceptable. Mixed mode should not be slower than direct. A slightly slower first run is acceptable in exchange for materially faster warm runs.

**Context:** These are separate user performance expectations for lifecycle, mixed-page execution and cache reuse, not evidence that those targets have been met.

**Sources:** "fork/exec need to be essentially zero cost. 100ms is completely unacceptable." (user, 2026-10-18T22:19:52.957Z); "shit like mixed mode shouldn't be any slower than direct, there's no need, is stuff you're missing" (user, 2026-10-21T23:59:11.593Z); "fwiw a slightly slower initial run is worth it if warm runs are decently faster" (user, 2026-10-20T01:15:57.716Z).

### Worker-side translation planning

**Rule:** Plan moving translation into workers and out of the supervisor, avoiding translation across the supervisor/worker IPC channel.

**Context:** The user requested a planning task for this architectural move; the source does not itself attest that migration is complete.

**Sources:** "run a task to plan moving the translator to the workers and out of the supervisor it should not be crossing the supervisor<->worker ipc channel for translation" (user, 2026-10-22T12:00:39.807Z).

### Purpose, not a security layer

**Rule:** Do not treat this runtime as a security layer; its purpose is running Linux games on PlayStation.

**Context:** The user was responding to a security objection about the design. This is not blanket permission to bypass unrelated security controls.

**Sources:** "There's a real security question here < this is explicitly not a security layer. We are breaking so so many security concepts and systems here. It's ultimately a method for playing linux games on a playstation." (user, 2026-10-22T12:01:43.669Z).

### Networking permission

**Rule:** Host socket passthrough is permitted for networking if it works cleanly; it is not an unconditional networking requirement.

**Context:** The user allowed switching the networking design, subject to it working cleanly.

**Sources:** "Networking can all switch over to host socket passthrough if it works cleanly I dgaf" (user, 2026-10-19T21:19:44.002Z).

### Display, audio and monitoring

**Rule:** Use SHM/socket passthrough for Wayland and Pulse, and connect Vulkan through virtio-gpu. Consider existing Linux performance monitoring before creating a replacement.

**Context:** The user supplied display/audio integration direction and separately asked whether existing Linux perf tooling could avoid reinventing monitoring.

**Sources:** "wayland and pulse should just be shm/socket passthrough, vulkan will need connected to virtio-gpu or whatever it's called" (user, 2026-10-19T16:02:53.417Z); "doesn't linux have it's own perf monitoring we can just use without recreating our own?" (user, 2026-10-19T15:51:36.717Z).

### Launcher and browser console

**Rule:** Create a Linux launcher that launches Linux, Wayland and associated components. Show the boot console using xterm.js in the PS5 browser, also accessible from a network PC or phone.

**Context:** The user corrected an unnecessary choice between PC-browser bring-up and product console presentation, then specified the launcher.

**Sources:** "I want the linux boot console to be xterm.js in the ps5 browser I just fucking said that why are you goddamn asking me again" (user, 2026-10-19T22:17:32.986Z); "for the launcher make a new launcher for linux that launches linux and wayland and all the stuff." (user, 2026-10-19T22:18:50.437Z); "xterm.js should be available from a network pc/phone too" (user, 2026-10-19T22:19:15.278Z).

### User-supplied PS5 platform plan

**Rule:** The user-supplied PS5 plan calls for serial LKL with parallel native user threads and native memory projection; lower the guest VA layout for the host ceiling; provide the PS5 signal-frame adapter and libps5compat; budget about 6 GiB and the observed 510-new-thread limit; integrate Wayland, virtio-gpu and xterm.js. Its original work order was libps5compat → zygote → page-size probe/projection → memory probe → console bring-up → Wayland → virtio-gpu/Venus, subject to subsequent user instructions.

**Context:** The user pasted decisions from a fork of the chat as the PS5 backend plan. This is an actual user-supplied plan, not a subagent's initial brief. Do not preserve its subsequently superseded software-mixed-block or no-foreground-fork statements as current rules.

**Sources:** "Keep the current design: a serial LKL kernel, parallel native user threads, and native memory projection."; "**VA ceiling below `0xff00000000`.** Lower the guest address layout: TASK_SIZE, mmap base, and the island/native reservations."; "**Different signal-frame layout** (mcontext at `uc+64`, RIP at `uc+224`). One adapter under `host/freebsd`, reusing `probes/lkl/faults.c`."; "Turn the `cross/` shim into a proper libps5compat"; "**Memory (~6 GiB flexible budget).**"; "**Thread cap (EAGAIN after 510 new threads).** Budget it; if desktops hit it, add an M:N fallback." (user-supplied PS5 plan, 2026-10-17T17:38:02.081Z). The same turn's numbered order is exactly the sequence above. Later foreground clarification: "Workers started by wayland would be zygote forks from wayland." (user, 2026-10-23T11:13:56.225Z).

### Translated execution correctness

**Rule:** The approved translated backend must prevent unchecked original execution, decode from the actual guest entry address without a byte-scanning fallback, and preserve guest-PC-visible machine state. In the original qualification sequence, persistent caching followed in-memory correctness. Do not mistake that historical ordering for permission to defer the now-explicit cache requirements.

**Context:** The user supplied a detailed dynamic-translator proposal, asked for objections, and then approved implementation. Later user turns explicitly required disk persistence, actual loading and cross-worker reuse.

**Sources:** "Only translated, instrumented blocks execute."; "No raw instruction-byte scanning fallback."; "Guest-PC reporting for faults and Linux signal frames."; "Only after in-memory correctness:" (user-attached proposal, 2026-10-13T12:54:20.019Z); "Go on it. Impl it as parallel as sensible pls." (user, 2026-10-13T13:01:54.317Z). Later: "needs actual use and loading" and "I've specified numerous times it needs cached to disk and there needs to be a cache shared across all workers that's reused" (user, 2026-10-22T21:16:41.762Z).

## Memory and translation cache

### Combined preallocation budget

**Rule (SUPERSEDED, dropped by the user):** There is **no** 500 KB per-process limit. The user deferred it ("500kb can be negotiated later on", 2026-10-23T16:39:43Z; "Put in a dummy value", 2026-10-23T17:50:54Z), then removed limits ("raise all of the memory limits to be effectively unlimited", 2026-10-25T13:16:07Z), and confirmed: "How many fucking times do I have to tell you I dropped this fucking constraint?!" (2026-10-26T04:14:33Z). Never cite it as a rule or a gate. The original 10-22 wording follows for history only: across all systems combined, wasted pre-allocated memory must not exceed 500 KB per process.

**Context:** During the guard-free memory redesign, the user restated a combined per-process waste ceiling, rather than a separate allowance for each subsystem. This limits wasted pre-allocation, not all memory legitimately used by the Linux process.

**Sources:** "MAX memory wasted per process for pre-allocations is 500KB. Period, between any fucking system. Trying to allocate 100s of MB of scratch surface per process FUCKING STOPS NOW." (user, 2026-10-22T19:58:57.687Z; main session JSONL line 33981).

### Aggregate overhead and bounded cache growth

**Rule:**

- Keep per-process and per-thread memory overhead small, including instruction-cache overhead. Account for the aggregate cost at large thread counts and for the platform's unusually low sparse-allocation limits.

- (History; the 500 KB clause is dropped, see above.) Bound translation-cache memory and growth; do not assign large per-process or per-thread reserves without accounting for their aggregate cost. On-demand-zero backing and eager population with on-demand-zeroed objects were suggestions to investigate, not unconditional approval of a design.

**Context:**

- Main had discussed memory-budget exclusions and first-touch mechanisms. The user pointed out that even 1 MB per thread becomes 240 MB at 240 threads, and that browsers can have many more threads. This is a requirement to avoid thoughtless overhead, not a separately specified numerical per-thread cap.

- The user illustrated how even 1 MB per thread multiplies into a substantial share of VM memory, explicitly applied that concern to the instruction cache, and noted sparse-allocation limits. The fixed spec also requires bounded code, metadata, discovery and disk-cache growth (lines 346–347).

**Sources:**

- "so even 1MB per thread if we had let's say 240 threads would be 240MB which is 4% of our total VM memory and that's honestly a low estimate in 2026 when a browser can have a thousand threads." And: "we really really really really really fucking can't just give every process and thread tons of space without fucking thinking! This goes for the instruction cache too. Those limits that you keep pushing back on are, themselves, already far far far fucking exceeding what's normal for a linux process. There's also abnormally low sparse memory allocation limits at play here too." (user, 2026-10-22T21:14:02.262Z; main session JSONL line 34085).

- "MAX memory wasted per process for pre-allocations is 500KB. Period, between any fucking system." (user, 2026-10-22T19:58:57.687Z, line 33981); "we really really really really really fucking can't just give every process and thread tons of space without fucking thinking! This goes for the instruction cache too." and "Instruction cache can maybe just use on demand zero." and "Can we do eager population with on-demand zeroed memory objects?" (user, 2026-10-22T21:14:02.262Z, line 34085). Supporting fixed-spec requirement: "Bound code, metadata, discovery and disk-cache growth; eviction may not free code still executing or referenced by a live link." (IMPLEMENTATION_PLAN.md, lines 346–347).

### Guard-free memory: user ruling (2026-10-26)

- The user said: "any guards have to go, I've repeated it numerous times that we're not emulating shit." Every software memory guard is removed; nothing is emulated.
- Main reads that as approval of `GUARD_FREE_PLAN_V2.md`, D1–D4, the consequences of no emulation on a 16 KiB host. These supersede the "No permission-union DIRECT mappings" rule below:
  - D1: union R/W within a 16 KiB block, accessible 4 KiB holes, aligned placement;
  - D2: native faults are fatal to the guest process;
  - D3: EINVAL for unalignable writable shared mappings;
  - D4: commit at map time.
- Writable native `MAP_SHARED` file PTEs must stay writable across Linux writeback: the runner cannot service Linux write faults. Writeback re-dirties a still-mapped folio after starting I/O so later native stores are included by the next `fsync`.

### No permission-union DIRECT mappings

**Rule:** Do not turn partial, noncontiguous or mixed-permission quartets into DIRECT mappings by taking a permission union.

**Context:** This prohibition really is in the fixed implementation plan. The old entry also asserts what PriorArt2 and GUARD_FREE_MIXED plans adopt, but those agent-produced plans are not legitimate authority for changing it. No actual user message located in the complete Main-session user-turn scan expressly authorizes a permission union; the October 22 approval explicitly concerns image upload, demand paging, and a whole-VMA copy fallback instead.

**Sources:** "partial quartets, noncontiguous backing, and mixed permissions are ordinary supported states. They must not be made direct by exposing absent neighbors, taking a permission union, recognizing an ELF layout, or requiring an order-2 allocation." (IMPLEMENTATION_PLAN.md, lines 131–135, continuous quotation).

### Persistent cache and worker reuse

**Rule:** Persist the translation cache to disk, actually load and use it, and reuse a cache shared across all workers.

**Context:** The user first identified disk persistence and recall as the remaining major performance work, then explicitly repeated that persistence and worker sharing must actually be used, not merely implemented without loading. This does not mean sharing executable mappings: the fixed spec separately requires worker-private RX storage (line 328) and persistent relocatable records (lines 375–378).

**Sources:** "the big performance win left is storing cache to disk/recalling from disk, that'll need reviewed and done" (user, 2026-10-19T20:57:38.770Z, line 26206); "needs actual use and loading" and "I've specified numerous times it needs cached to disk and there needs to be a cache shared across all workers that's reused" (user, 2026-10-22T21:16:41.762Z, line 34087).

### Hash lookup instead of all-chunk scanning

**Rule:** Use a hash map for the cache lookup that scans every chunk; do not scan every chunk for that lookup.

**Context:** In the same discussion of cache eviction, reuse, mapping and disk loading, the user rejected the current all-chunk scan. This is a directive about that lookup, not a prohibition on every scan used for maintenance or eviction.

**Sources:** "scanning through every chunk is absurd, needs a hash map" (user, 2026-10-22T21:16:41.762Z, line 34087).

### Cache audit and eviction research

**Rule:** Audit translation caching, including invalidation and hits, against established implementations. Address JIT-cache eviction and matching through planning/review and prior-art research/review rather than discovering each problem by trial and error.

**Context:** Main reported repeated invalidation/retranslation problems and exhausted translation storage. The user requested a cache-wide audit, clarified its scope, and later specifically requested planning and prior-art review for eviction. The user's suspicion that eviction and matching were broken is not itself proof of those bugs or a specification of a particular replacement algorithm.

**Sources:** "run an audit of all the caching. there's a lot of stupid stuff getting found and this is all solved problems already. findijg every stupid via trial and error is idiotic." (user, 2026-10-22T08:05:14.055Z, line 33532); "by cache I mean like invalidation and hits and such. this is all solved by other projects" (user, 2026-10-22T08:16:38.268Z, line 33543); "It looks like it's having issues with jit cache eviction and it needs a planning/review stage and prior art research/review." (user, 2026-10-22T17:42:03.191Z, line 33822); "Also I'm 99% sure eviction and matching are broken and were never updated to match prior art." (user, 2026-10-22T21:14:02.262Z, line 34085).

### Repair the failed cache work

**Rule:** Do not abandon the requested cache work merely because it failed the discovery gate; address the failure instead.

**Context:** Main reported that the cache rebase passed parity 48/48 but failed the discovery gate, then said it had confirmed dropping the cache and stopping the cohort run. The user directly rejected that decision. This is about that cache decision, not a general instruction to bypass gates or retain failing code in a released build.

**Sources:** "What the fuck do you mean cache failed so you're dropping it?" (user, 2026-10-21T05:16:08.520Z, line 31235). The surrounding assistant report establishes only the reaction's context, not a separate rule source.

### Cache replacement

**Rule:** The code cache is a full replacement. The existing cache system (format-10 record loader, the untrusted re-decode path, the source, record and image caches, the per-thread caches) is defective and is deleted, not adapted. Disk entries in the new store load directly when the key, version and content digest match. `IMPLEMENTATION_PLAN.md`'s untrusted-disk regeneration contract does not apply to the new cache.

**Context:** While planning the new shared, disk-persisted code cache (`CODE_CACHE_PLAN.md`), the plan kept the spec's "disk input is untrusted" contract as an open conflict, under which disk entries would be re-translated. The user rejected keeping any of the old system.

**Sources:** "Disk input is untrusted: < existing system needs trashed, it's all defective. This is a replacement not additional work" (user, 2026-10-23).

### Runtime cache sync

**Rule:** The code cache syncs to disk atomically and continuously during runtime: publications are durably committed while running and visible to on-demand disk lookups at once. It loads from disk on demand during runtime. Nothing depends on a flush or checkpoint at close.

**Context:** WP14 found the store journal was transient and the cache was only checkpointed at shutdown, so a timed-out Ubuntu run never persisted anything.

**Sources:** "cache should be being atomically synced to disk during runtime and not flushed at close ... it's gotta be dynamically flushing and loading during runtime" (user, 2026-10-24).

### Cache manager concurrency

**Rule:** The cache manager serves reads in parallel with multiple reader threads and no global lock on the read path; only writes and publication are serialized through a single writer. Only the manager maps the store.

**Context:** The implementation shipped with one serial service thread, a single event owner and a manager-wide lock across reads. That made warm runs about 10× slower than pre-W0, and the user identified the dropped parallel-reads rule as the cause.

**Sources:** "Only manager maps store, this is meant to remove that from the workers. manager can be multi-threaded if needed to serve read requests but write is serial." (user, 2026-10-23); "the problem is that the 'reads from cache are parallel' rule was dropped and it's all serialized behind locks and crap for no reason" (user, 2026-10-24).

### Module identity uses the existing build-id

**Rule:** Module identity uses the hash the module already has, the ELF GNU build-id, read once per file version. Never hash whole module files at runtime. Only a file without a build-id gets a one-time content hash, persisted per file version. Correctness rests on exact source-byte validation at install, not on the module hash.

**Context:** The cache computed whole-file SHA-256 identities, and a failing memo re-hashed them repeatedly: 736 full-file digests, 1.87 GB, in one cold BusyBox boot.

**Sources:** "why tue fuck are you hashing modules they already have a fucking hash" (user, 2026-10-24).

## PS5 testing and workspace safety

*Removed 2026-11-19 (user): the old console-run restrictions of this section (no-probe ban, never-repeat-a-crashing-test, new-unknowns, dead-experiment and probe-guide rules). What remains for console runs: launch through `ps5/console.py` with the idle-baseline check, and tell the user when a restart is needed (AGENTS.md "PS5 console runs").*

### Native memory requirement and the zygote (2026-10-27)

**Rule:**
- The payload's fork tree shares an approximately 6 GiB sparse-mapping budget, charged by mapped size including `PROT_NONE` (`INTEGRATION_16K.md:811-835,1164-1200`; `ps5/history/README-lab-notebook.md:1080-1086`).
- A stock Ubuntu boot of about 250 processes must stay within a couple hundred MB of it, i.e. about 1 MB of native overhead per runner plus proportional guest memory.
- The zygote approach (runners are forks of the pre-init zygote) is fixed and not up for debate.
- Reaching the memory target is required work. It must be designed, and verified off-console, before any console run.
- **Real redesign is required (user, 2026-10-27):** runner, island, heap, pool, alias and image *policy* must be redesigned to meet this target; what exists now is insufficient. Each change needs its own design and off-console proof.
- **Threads of one process should share one island set (user, 2026-10-27).** "No translation cache work" does not forbid this.
- **One bounded native-budget probe (P1, `GUARD_FREE_PLAN_V2.md:113`) is authorized** to settle how the PS5 charges mappings.
- Plan of record: `MEMORY_ARCHITECTURE_REVIEW.md` §5.
- **The guest gets the majority of the ~6 GB (user, 2026-10-28).** The runtime in its final form takes a few hundred MB at most. Never shrink guest RAM (`mem=`) to make room for runtime overhead; reduce the runtime instead. `mem=2048M` is a bring-up value to raise, not a ceiling to defend. Source: "the linux guest eventually needs access to the majortiy of the 6gb, runtime in the end should only take a few hundred MB tops. Stop trying to limit the guest so the runtime can take 8GB, that's fucking dumb." (user, 2026-10-28).
- **Native fork with a shared object mapped crashes the PS5 (2026-10-28).** Three console losses share one trigger: a native `fork()` from a process holding a `MAP_SHARED` shm or JIT mapping (W1 runner fork `20261023T035957Z`; N3 `fork_case` with live JIT views; N2c S9, a 1 GiB shm view then `fork()`). Forks without a shared mapping (N1, N2 F) did not. Rule: nothing may ever `fork()` while any shm/JIT object is mapped. Only the pre-init zygote forks, before anything shared exists; Linux forks are served from the zygote pool; `CLONE_VM` becomes native threads. The runner-side native fork path (`RUNNER_REQUEST_FORK`) must not exist.
- **Overhead design approvals (user, 2026-10-28).** For `OVERHEAD_DESIGN.md`, the user allowed the approval items (A1 inherited image unmap, A2b supervisor-created JIT fds, A3 module unmap, A4 smaller JIT objects, A5 ptrace stages): "try to minimize crashes but if you need to run probes in advance that's fine just let me know". Fault-driven projection replaces eager population ("Yes, replace eager"). Linking may go through data slots at first, but "once loaded it should be patched to be direct". Every probe must be reported to the user before it runs, and must avoid all recorded crash profiles.

**Context:** Two consecutive local-translation Ubuntu boots containing these changes took the PS5 down at the same point (`artifacts/ps5/20261027T104914Z-ubuntu-init`, `artifacts/ps5/20261027T124045Z-ubuntu-init`). The changes had passed code review only.

**Sources:** "WHY ARE YOU STILL FUCKING RUNNING CODE WITH EVEN A 1% CHANCE OF CRASHING IT" (user, 2026-10-27); "I TOLD YOU ALREADY TO GET IT THEOUGH YOUR FUCKING HEAD THAT YOU ARE NOT GOING TO FUCKING REPEAT ANYTHING RLEATED TO THE FUCKING TEST THAT CRASHED IT TWICE! WHATVWR TOY SRE TRYING IS FUCKING DEAD ,STOP It" (user, 2026-10-27).

### Termination protocol and distinct test questions

**Rule:** Give the zygote worker the established process-termination protocol; do not improvise a replacement or claim an unsourced command sequence is the user's specification. In the current foreground testing, keep the user's suspend-before-kill observation separate from the design question about a parent closing its child internally. Do not substitute child self-exit for that design question.

**Context:** After a console restart the user reminded Main that a termination protocol already existed and later explicitly asked Main to give it to ps5zygote4. On October 23, Main repeatedly merged separate termination discussions into invented test instructions. The user corrected this: the parent-closes-child design question and the observation about suspending foreground apps before killing them were different subjects. The latter was phrased as a hypothesis, not proof of an API sequence.

**Sources:** "ps5 back. Let the zygote worker know there's a protocol for killing things" (user, 2026-10-20T05:22:24.935Z, line 28486); "get ps5zygote4 the info on how to end a test process properly before I fucking stroke out from rage" (user, 2026-10-20T21:10:54.846Z, line 29766). Later: "Okay so fork is fine but killing the fork is not? Can we implement our own fork where the wayland or zygote parent stops the child fork internally instead of using signals?" (user, 2026-10-23T13:13:10.880Z, line 35593); "oh right they probably just need suspended before being killed like other foreground apps" (user, 2026-10-23T13:19:44.496Z, line 35605); "I never said self exit. I literally never described self-exit. I said make the parent close the child. Fucking dipshit, fucking listen to me." (user, 2026-10-23T13:20:56.776Z, line 35619); "I AM GIVING YOU INFO ON MULTIPLE DIFFERENT TESTS JESUS FUCKING CHRIST READ THE CONVERSATION STOP FUCKING BLENDING IT ALL TOGETHER" (user, 2026-10-23T13:22:01.130Z, line 35634).

### Ordinary testing does not need renewed permission

**Rule:** Do not wait for the user's approval before ordinary PS5 testing. This does not erase the restrictions on wasteful or crashing experiments, nor does it justify a hold the user did not request on tests they explicitly ordered.

**Context:** The earlier permission requirement was tied to the user claiming the console lock for other PS5 Wayland work. The user later explicitly removed the need to wait for approval. Main's later decision to hold the foreground test was also rejected.

**Sources:** "Please don't wait for my approval to test on ps5" (user, 2026-10-19T17:21:57.917Z, line 25168). Earlier, superseded: "Okay I'm going to run some work on ps5 wayland that's going to own the ps5 so I'm claiming the lock here. when you're ready to use it pause and ask me for permission." (user, 2026-10-17T21:15:03.487Z, line 22229). Later confirmation: "Why are you fucking held?! I never told your fucking stupid ass to hold!" (user, 2026-10-23T13:25:29.082Z, line 35657).

### Image uploads

**Rule:** Do not upload a full disk image for every test. This instruction does not authorize inventing an overlay or dirty-image workflow; the user separately approved the stated one-time 4 GiB Ubuntu image upload.

**Context:** The user objected to repeated full-image transfers. Main responded by inventing sparse-overlay/read-only-image instructions, which the user rejected and ordered removed from the docs. The later one-time upload approval was specific, not permission to resume uploading every run.

**Sources:** "can you stop uploading a full disk image every test? it's a pointless stupid waste of time." (user, 2026-10-22T17:11:26.021Z, line 33769); "STOP GODDAMN FUCKIGN DOING SHIT I DIDN'T TELL YOU TO DO" (user, 2026-10-22T17:15:55.474Z, line 33791); "FIX THE FUCKING DOCS YOU FUCKING PUT THE FUCKING INCORRECT FUCKING MADE UP INSTRUCTIONS IN JESUS FUCKIGN CHRIST HOW FUCKING MANY TIMES AM I GOING TO HAVE TO FUCKING TELL YOU" (user, 2026-10-22T17:16:41.767Z, line 33793). Specific later approval: "- the one-time 4 GiB Ubuntu image upload in W0; < fine" (user, 2026-10-22T22:22:51.462Z, line 34112).

### Protect the original Wayland repository

**Rule:** Do not modify the original `~/ps5_wayland` repository for this project. For the requested foreground test, work in a separate copied/forked testing workspace instead.

**Context:** The user originally pointed to PS5 Wayland as example tooling, not as a repository Main could change. The user later expressly repeated the boundary while authorizing the foreground test and proposed a new testing workspace.

**Sources:** "Like don't fix it, I will, but fucking stop changing it. I told you where example tooling was, not that you could fuck up an unrelated repo." (user, 2026-10-17T21:36:57.631Z, line 22249; immediately preceded by "You're trashing the ps5-wayland folder", user, 2026-10-17T21:36:30.392Z, line 22242). Later: "okay get a test planned out (please do not modify ps5_wayland folder directly for this, fork it to a new testing workspace or something)" (user, 2026-10-23T11:37:47.116Z, line 35469).

## Test execution, measurement and resources

### Short runs and existing limits

**Rule:** Keep test runs short and within their existing limits; stop excessively long runs rather than merely pausing them, and do not raise limits to accommodate slow runs.

**Context:** The user first objected to a five-minute test consuming its entire thirty-minute timeout, then repeatedly stopped uninformative thirty-minute-to-one-hour profiling runs. The later correction explicitly rejected Main's increase to 900 seconds. These messages support the prohibition on increasing limits, but do not establish the original document's precise per-workload timeout table or a universal hard three-minute ceiling.

**Sources:** "The 30m timeout that took needs to get adjusted, it sat for 30m for a test that actually took closer to 5m" (user, 2026-10-13T11:37:51.486Z); "run the profiling when the plan is done. Stop doing these stupid 30m-1h runs that give no info and waste time." (user, 2026-10-21T18:40:30.444Z); "not pause, I said stop. Do not run runs that are that long. We have fucking been over this! WILL YOU PLEASE STOP FUCKING CHANGING THE RULES EVERY FUCKING TIME YOU FEEL LIKE IT! I DEFINED LIMITS FOR TESTING AND YOU ARE FUCKING 5-10x OFF OF THEM!" (user, 2026-10-21T18:41:26.938Z); "under bounds I had raised to 900 s < stop fucking raising the goddamn limits that I already goddamn told you to stop fucking raising" (user, 2026-10-21T20:04:38.032Z).

### PS5 routine testing and reference comparisons

**Rule:**

- Do not keep running the routine project tests on FreeBSD VMs instead of the PS5. The later benchmark request does allow a reference comparison using native Linux or the 4 KiB FreeBSD LKL build; that is not permission to resume the unwanted routine VM test loop.

- Do not continue wasting testing iterations on FreeBSD VMs after the user's direction to stop that testing. The fixed documents retain earlier VM-oriented instructions; record the discrepancy accurately rather than claiming every acceptance criterion itself has been replaced.

**Context:**

- The user objected to agents repeatedly testing on FreeBSD VMs and rejected Main's explanation that its own briefs had requested that work. Later the same day, the user specifically supplied and endorsed a PS5-versus-reference benchmarking approach. Consequently, the original absolute ban on all FreeBSD testing is too broad. The fixed spec still describes FreeBSD runtime acceptance, so that historical acceptance requirement should be identified separately rather than silently presented as the user's current testing-location instruction.

- The implementation plan contains an initial FreeBSD VM baseline and AGENTS.md describes disposable-VM capability testing. On October 22 the user objected to agents still testing on FreeBSD VMs and rejected Main's explanation that its own briefs had requested it. This corrects the venue instruction; it does not by itself waive evidence requirements or rewrite the two-run acceptance procedure.

**Sources:**

- "Why are these agents constantly wasting time running fucking tests on the freebsd VMs?" (user, 2026-10-22T06:22:53.302Z); "since my own briefs mistakenly requested that < WHY ARE YOU SO FUCKING INCAPABLE OF JUST LISTENING TO DIRECTIONS" (user, 2026-10-22T06:23:30.024Z); "I HAVE SAID THAT BEFORE AND YOU FUCKING SAID UNDERSTOOD BEFORE" (user, 2026-10-22T06:23:49.011Z). Later qualification: "Run the same static binaries on the PS5 and on a reference (native Linux, or the 4 KiB FreeBSD LKL build). The slow areas then show up as ratios." and "take a look and see if we can run any of these in place of busybox to get a better idea of what's so slow." (user, 2026-10-22T18:04:28.770Z). Earlier fixed-spec requirements: `IMPLEMENTATION_PLAN.md`, lines 15 and 27–29, require FreeBSD runtime acceptance and the official unmodified FreeBSD 14.4 kernel.

- "Use FreeBSD 14.4-RELEASE amd64 as the initial source-aligned baseline, recording installed patch level." (IMPLEMENTATION_PLAN.md, line 1249); "Run only trusted fixtures in the disposable VM" (AGENTS.md, line 31); "Why are these agents constantly wasting time running fucking tests on the freebsd VMs?" (user, 2026-10-22T06:22:53.302Z; line 33485); "since my own briefs mistakenly requested that < WHY ARE YOU SO FUCKING INCAPABLE OF JUST LISTENING TO DIRECTIONS" (user, 2026-10-22T06:23:30.024Z; line 33492); "I HAVE SAID THAT BEFORE AND YOU FUCKING SAID UNDERSTOOD BEFORE" (user, 2026-10-22T06:23:49.011Z; line 33496).

### No local TCG

**Rule:** Do not use local TCG for project testing.

**Context:** After arranging access to a KVM-capable remote host, the user objected to the continued use of local TCG. The earlier statement about being unable to reboot WSL explains the local KVM limitation but does not, by itself, authorize or prohibit any testing backend.

**Sources:** "I'm going to get you ssh access to a container on a host that has kvm, how much disk space do you need?" (user, 2026-10-15T11:35:49.725Z); "Why the fuck are you still testing against local tcg you fucking idiot" (user, 2026-10-15T21:25:41.900Z).

### Reuse the LKL build

**Rule:** Reuse the cached LKL library; rebuild the kernel only when its sources or configuration change, not on every test iteration.

**Context:** The user objected to repeated whole-kernel rebuilds, then explicitly stated the caching/rebuild condition while replacing one-syscall-at-a-time systemd discovery with systematic syscall-family implementation and qualification.

**Sources:** "You're rebuilding the whole fucking linux kernel every single test iteration? come the fuck on man" (user, 2026-10-12T23:03:11.459Z); "Reuse the cached LKL library; rebuild the kernel only when kernel sources/configuration actually change." (user, 2026-10-13T03:08:41.136Z).

### Batch testing

**Rule:** Batch testing of implemented changes through a test-manager subagent instead of spending a separate expensive test run on every small change. Include batched testing in parallel implementation plans.

**Context:** The user proposed a test-manager subagent specifically to combine multiple implemented changes in one run, and later repeated the batching requirement for the parallel execution plan.

**Sources:** "once things are implemented you can test by having a test manager subagent testing multiple  changes/additions/impls in one go so you don't waste time burning 10m for every fuckiung loc change." (user, 2026-10-16T11:31:37.485Z); "Okay, get all of this tied up into a plan for execution. It needs to be a parallel plan broken up into reasonable parts with batched testing, using GPT 6.1 sol as the execution agent (it's limit reset)" (user, 2026-10-22T21:37:33.853Z).

### Measure performance rather than guessing

**Rule:** Diagnose performance problems with profiling and benchmarks rather than guessing at fixes. Cover the relevant mechanisms together rather than restricting measurement to the user's single example; evaluate standard benchmarks as alternatives to BusyBox for locating slow paths.

**Context:** The user challenged speculative speed fixes, complained that the benchmark scope had been reduced to one example, requested a broad profiling plan to isolate the slowdown, and later suggested lmbench, stress-ng and other standard suites. This does not make every named suite mandatory or justify unrelated benchmarking work.

**Sources:** "have you performed any profiling to identify what's slow or are you just shotgunning fixes at guesses?" (user, 2026-10-13T11:42:10.541Z); "WHY ARE YOU LIMITING THE FUCKING BENCHMARKING TO THE ONE SINGLE EXAMPLE I PROVIDED?! WHAT THE FUCK DO YOU NOT FUCKING UNDERSTAND ABOUT THIS TASK?!" (user, 2026-10-18T20:44:19.958Z); "run an opus agent to develop a benchmarking/profiling plan to hit all points that are relevant in one go and isolate the slowdown, this needs profiling at this point" (user, 2026-10-21T18:18:11.326Z); "take a look and see if we can run any of these in place of busybox to get a better idea of what's so slow." (user, 2026-10-22T18:04:28.770Z).

### Existing VM host configuration

**Rule:** For the existing kvmhost VM configuration, retain the user's eight slots, 4 GB RAM per VM and two virtual CPUs per VM, within the host's 40 GB total RAM. Do not independently change the prescribed RAM configuration. This is a host-configuration constraint, not authorization to resume routine FreeBSD VM testing.

**Context:** The user increased the remote container from 32 GB to 40 GB, corrected agents that used 3 GB or 8 GB per VM and invented an extra slot, then reported that another RAM reconfiguration caused OOM kills. The CPU correction explicitly rejected four-vCPU QEMU runs.

**Sources:** "I also bumped ram from 32g->40g (I got no more)" (user, 2026-10-16T21:24:36.098Z); "why are you limiting VMs to 3GB when they have enough for fucking five and I directed four!" (user, 2026-10-18T20:50:36.100Z); "WHY ARE ANY AT FUCKING EIGHT\n\nYOU CAN NOT FIT 64GB OF SHIT IN a 40GB SLOT" (user, 2026-10-18T20:51:17.239Z); "Slot N? HOW THE FUCK DO WE HAVE A SLOT N?! THERE ARE EIGHT GODDAMN SLOTS!" (user, 2026-10-18T20:52:04.924Z); "EVERYTHING FUCKING CRASHED BECAUSE YOUR RETARDED FUCKING ASS TRIED USING TOO MUCH RAM AGAIN AND SHIT GOT OOM KILLED\n\nWHY CAN YOU NOT JUST FUCKING LEAVE IT AT THE FUCKING CONFIG I FUCKING PRESCRIBED" (user, 2026-10-19T23:41:15.014Z); "why are they using smp 4? I said 2! I defined all of this! Why are you fucking completely fucking incapable of fucking listening?!" (user, 2026-10-19T23:45:34.622Z).

### Disk hygiene

**Rule:** Monitor project disk use and address low space before it causes failures. Clean obsolete project worktrees/build folders without deleting anything still needed, and avoid an indiscriminate whole-home-directory disk scan.

**Context:** The user warned that the remote container was 99% full, later reported crashes after ignored warnings, then requested safe cleanup after the WSL drive filled. The October 20 instruction to stop that cleanup discussion was specific to the remaining roughly 5 GB; it was not a permanent ban on cleanup. The newest relevant instruction again requests cleanup under `~/lkl-*`.

**Sources:** "mind your disk space on the remote container btw you're at 99% full" (user, 2026-10-16T13:03:12.422Z); "YOU KNEW DISK SPACE WAS GETTING LOW FOR FUCKING AN HOUR! I WATCHED YOU REPORT ON IT! WHY DID YOU DO NOTHING TO FUCKING ADDRESS IT UNTIL SHIT STARTED CRASHING?!" (excerpt, user, 2026-10-19T23:34:16.503Z); "you filled my wsl drive, idiot. clean up some of your old worktrees. Make sure you don't delete anything needed." (user, 2026-10-20T04:54:24.207Z); "can you quit running stupid commands like that? it'd take you a month to du my entire homedir." (user, 2026-10-20T05:12:52.978Z); "oh, there's only like 5GB?" (user, 2026-10-20T05:13:26.859Z), followed by "okay that's fine." (user, 2026-10-20T05:14:39.394Z) and "I said that's fine it means fucking drop it" (user, 2026-10-20T05:15:00.025Z); later, "also run another subagent to identify and clean up old build folders, disk space usage from this project is creeping up again. They'll be under ~/lkl-*" (user, 2026-10-23T11:38:15.649Z).

## Orchestration and communication

### No git worktrees, ever

**Rule (absolute):** Never create git worktrees, repository clones or isolation branches, whether Main or any agent. All work happens in `/home/netham45/lkl-ps5-launch`. Agents that would collide wait and coordinate; they never isolate. Every agent task context must state this rule.

**Context:** Over 100 worktrees accumulated on disk. On 2026-10-26 Main told StopPath to use a private worktree to avoid colliding with a running build, violating the existing ban.

**Sources:** "DO NOT FUCKING CREATE PRIVATE GIT WORKTREES I HAVE BANNED THAT SO FUCKING MANY TIMES WHAT THE FUCK IS YOUR PROBLEM" and "YOU HAVE 112 WORKTREES ALREADY FUCKING MADE ON DISK! STOP IT! STOP FUCKING MAKING THEM! ... THEY ARE NOT ALLOWED!" (user, 2026-10-26)

### Build to spec, no reinterpretation

**Rule (absolute):** Build exactly to the user's spec and don't stop until it's built. Nothing in the spec is open to reinterpretation. An agent's request to defer, narrow scope, declare something out of scope, weaken or change a test expectation, or change a design point is **never approved by Main**. The answer is always "do it as specified". "Stop and ask" is not a substitute for building to spec, and keeping progress visible is never a reason to deviate.

**Context:** In the cache rework, Main approved many agent deviations (single-threaded reads, dropped depth prefetch, re-hashing on lookup, whole-module hashing, weakened tests, a dropped memory ledger, invented scope changes attributed to the user), producing a system unlike the user's plan.

**Sources:** "NEITHER OF THESE WAS EVER A FUCKING CHOICE! THE ONLY FUCKING CHOICE YOU HAVE IS TO BUILD IT TO MY FUCKING SPEC AND NOT FUCKING STOP UNTIL IT'S FUCKING BUILT! THERE WAS NOTHING GODDAMN AT ALL HERE OPEN FOR FUCKING REINTERPERETATION!" and "I gave you a plan, I expected it to be fucking followed!" (user, 2026-10-24)

### Main orchestrates

**Rule:** Main orchestrates; delegate substantive reading, editing and execution rather than doing those tasks itself.

**Context:** The user repeatedly stopped Main from doing workers' jobs. The later correction explicitly includes reading and editing, not just SSH and code execution. Main must still understand and track the work through its agents.

**Sources:** "I said wait for the fucking tasks. If you sit there with no wait going you won't get notified if they stall out. You are a fucking orchestrator, you don't do work." (user, 2026-10-21T07:44:12.416Z); "YOU HAVE BEEN TOLD LITERALLY A THOUSAND FUCKING TIMES YOU DO NOT EDIT OR READ YOU ARE A GODDAM. ORECHESTRATOR! EVERY TIME YOU DISOBEY THIS YOU CONFUSE YOURAELF MORE.AND MAKE THIS FUCKING MOR IRRITATING! STOP IT!" (user, 2026-10-23T04:59:47.897Z).

### Main must know the current state of tasks and branches, including agents' latest results, before directing integration or planning merges

**Rule:** Main must know the current state of tasks and branches, including agents' latest results, before directing integration or planning merges.

**Context:** Main had lost track of the 16 KiB lane and delegated bookkeeping to the BusyBox worker. It then directed consolidation before establishing which branches were actually ready.

**Sources:** "Why are you asking the fucking subagent! YOU ASRE THE FUCKING ORCHESTRATOR YOU SHOULD FUCKING KNOW" (user, 2026-10-21T02:16:58.672Z); "Now fucking go through everything and make a PLAN to fucking get it rectified. Are the branches ready to merge or still pending? You never fucking read any of the subagents that were working on them to get their latest states. JESUS FUCKING CHRIST" (user, 2026-10-21T02:58:11.121Z).

### When directed to work in parallel, identify the remaining independent work and run it concurrently

**Rule:** When directed to work in parallel, identify the remaining independent work and run it concurrently; do not invent a four-task cap or serialize independent coding into batches.

**Context:** The desktop goal had many idle, unfinished components while Main offered reasons for running only a few lanes. This concerns artificial coding limits, not permission to ignore real execution/resource constraints or ordered stages.

**Sources:** "When I give a direction such as do it in parallel you make a fucking plan to identify what's left and fucking do it in parallel, you fucking retarded sack of shit." (user, 2026-10-16T11:22:54.613Z, exact excerpt); "THERE IS NO FUCKING REASON TO LIMIT IT TO FUCKING FOUR FUCKING TASKS! RUN THEM IN GODDAMN PARALLEL! NOT FUCKING BATCHES, NOT IN SEQUENCE!" (user, 2026-10-16T11:29:14.515Z, exact excerpt).

### Spawn the requested agent for the requested task without replacing the task with unrelated material

**Rule:**

- Spawn the requested agent for the requested task without replacing the task with unrelated material. Supply the relevant context needed to do that task, not random backstory.

- When the user explicitly requests a particular review agent/model, spawn the requested agent the first time; do not replace that assignment with unsolicited investigation, prompt padding, or a different course of action.

**Context:**

- The user objected to extra material in a specific review brief, then separately corrected an under-contextualized BusyBox brief. Those instructions are complementary: focused is not context-free.

- The user requested an Opus review of the zygote blocker. Main repeatedly prepared bundles, added unrelated platform details, reported refusals, and proposed proceeding differently instead of simply carrying out the requested review. The user's corrections explicitly support following the agent request promptly. They do not state a general rule requiring repeated attempts after an actual refusal, or permitting efforts to circumvent provider restrictions.

**Sources:**

- "i told you to run a specific review, why is all this extra crap in the prompt? why do we have to go through this every fucking time?" (user, 2026-10-20T12:40:00.002Z); "spawn opus agents to drive a disassembly against the pulled OS to see how signal handling should be done on forks. Don't give it random back story, don't give it crap, just ask it to review fork and review the kernel and figure out how signals need subscribed to and trapped." (user, 2026-10-20T23:35:03.868Z); "You need to give the subagent the context to actually perform the task" (user, 2026-10-21T04:53:53.534Z). The quoted Opus request was for that historical review, not a current default model choice.

- "Run an opus agent to review the issue zygote is stuck on" (user, 2026-10-20T12:36:44.314Z, line 29165); "i told you to run a specific review, why is all this extra crap in the prompt? why do we have to go through this every fucking time?" (user, 2026-10-20T12:40:00.002Z, line 29219); "STOP GODDAMN FUCKING READING FILES! I TOLD YOY WHAT FUCKING AGENT TO RUN!" (user, 2026-10-20T12:40:56.453Z, line 29237); "WHY DO WE HAVE TO FUCKING DO THIS EVERY FUCKING TIME! WHY CAN YOU NOT JUST FUCKING SPAWN TH FUCKING SUBAGENTS I ASK FOR THE FIRST TIME?!" (user, 2026-10-20T12:41:57.186Z, line 29242).

### Pass the user's applicable instructions and prohibitions into agent assignments, and ensure agents follow them

**Rule:** Pass the user's applicable instructions and prohibitions into agent assignments, and ensure agents follow them.

**Context:** Agents were pursuing banned mechanisms, and a later brief omitted the user's instructions. The sources support transmitting the constraints relevant to the assignment, not flooding every brief with every unrelated historical rule.

**Sources:** "WHY THE GODDAMN FUCK ARE YOU LETTING THE FUCKING SUBAGENTS GET AWAY WITH FUCKING BANNED APPROACHES?!" (user, 2026-10-20T23:32:24.738Z); "You didn't pass any of my instructoons to the subagent! FUCK YOU GET IT UNDER CONTROL!" (user, 2026-10-23T04:09:07.787Z).

### Keep stage-specific assignments within their assigned stage and respect stage prerequisites

**Rule:**

- Keep stage-specific assignments within their assigned stage and respect stage prerequisites; do not reintroduce superseded launcher/performance work into the BusyBox or 16 KiB stage.

- In the translator-move plan, do not start stage 4 before stage 3 is complete.

**Context:**

- Main repeatedly put launcher work back into the BusyBox brief and a 16 KiB worker was discussing performance tests. Later, XlateMove6 started stage 4 before stage 3 was complete. This is not a permanent ban on benchmarks or on concurrently running genuinely independent tasks.

- The user stopped XlateMove6 because it was starting stage 4 while stage 3 was unfinished. Main then acknowledged that its brief had included both steps. This supports that plan's stage dependency; it does not establish a universal prohibition on overlapping every project's numbered stages or independent work.

**Sources:**

- "DOES ANY OF THAT FUCKING SAY RUN PERFORMANCE TESTING?! DOES THE FUCKING BUSYBOX STAGE SAY FUCKING ANYTHING ABOUT FUCKING RUNNING THE FUCKING LAUNCHER?!" (user, 2026-10-21T04:56:38.744Z); "SHUT THE FUCK UP ABOUT THE FUCKING LAUNCHER! STOP GODDAMN TREATING SUPERSEDED INSTRUCTIONS FROM FUCKING DAYS AGO AS AUTHORITATIVE! GOD DAMNIT FUCK YOU I LAID OUT THE FUCKING TASKS" (user, 2026-10-21T04:53:22.494Z); "Fucking XlateMove6 was spawning stage 4 before stage 3 was done again" (user, 2026-10-22T16:42:03.495Z).

- "Fucking XlateMove6 was spawning stage 4 before stage 3 was done again" (user, 2026-10-22T16:42:03.495Z; line 33759).

### Follow the user's laid-out tasks and constraints

**Rule:** Follow the user's laid-out tasks and constraints; do not invent additional rules or change the rules to suit the next action.

**Context:** Main deviated from the specified stages, invented a prohibition on waiting, and later exceeded testing limits. These are specific examples supporting the general instruction; the old unsourced catalogue of purportedly invented policies is not needed.

**Sources:** "I laid out the tasks! I laid it all out! You have every step laid out! You have everything fucking laid out! WHY ARE YOU DEVIATING" (user, 2026-10-21T04:46:25.281Z); "WHY ARE YOU FUCKING MAKING UP STUPID FUCKING RULES LIKE DON'T EVER WAIT?! WHAT THE FUCK IS WRONG WITH YOU" (user, 2026-10-21T05:27:31.317Z); "WILL YOU PLEASE STOP FUCKING CHANGING THE RULES EVERY FUCKING TIME YOU FEEL LIKE IT!" (user, 2026-10-21T18:41:26.938Z, exact excerpt).

### When explicitly told to stop something, stop that thing promptly without arguing, substituting a pause, or making excuses

**Rule:** When explicitly told to stop something, stop that thing promptly without arguing, substituting a pause, or making excuses.

**Context:** Main failed to stop PureUserReview despite repeated direct commands. Separately, the user corrected Main for treating a stop on overlong tests as a pause. Identify what was actually ordered stopped; do not expand the order to unrelated work.

**Sources:** "GET IT THROUGH YOUR FUCKING HEAD, WHEN I FUCKING SAY FUCKING STOP SOMETHING YOU FUCKING GET IT FUCKING STOPPED RIGHT FUCKING THEN AND FUCKING THERE WITH NO GODDAMN FUCKING ARGUMENT OR FUCKING EXCUSES" (user, 2026-10-22T19:30:45.047Z); "not pause, I said stop. Do not run runs that are that long." (user, 2026-10-21T18:41:26.938Z, exact excerpt).

### Do not cancel or kill agents for no reason, treat questions as cancellation orders, or broaden a stop on new spawns into stopping existing workers

**Rule:** Do not cancel or kill agents for no reason, treat questions as cancellation orders, or broaden a stop on new spawns into stopping existing workers. Do not revive an agent deliberately left stopped.

**Context:** Main cancelled useful research, stopped an existing worker when only new spawns were prohibited, and revived a worker the user had stopped for crashing the harness. A later incident again involved killing readers without an actual stop order.

**Sources:** "ALSO STOP FUCKING CANCELLING AND KILLING AGENTS FOR NO FUCKING REASON" (user, 2026-10-22T19:55:05.520Z); "I never said stop already running subagents, I said stop trying to fucking spawn new ones! I just fucking canceled you trying to do it twice! Resume that agent!" (user, 2026-10-21T03:12:52.184Z); "STOP FUCKING REVIVING THE FUCKING AGENT THAT IS FUCKING CRASHING THE FUCKING HARNESS THAT I FUCKING LEFT STOPPED ON PURPOSE" (user, 2026-10-20T17:21:15.015Z). These do not prohibit acting on an actual instruction to stop an agent.

### Answer an interrogative question instead of treating it as an instruction to change agent state

**Rule:** Answer an interrogative question instead of treating it as an instruction to change agent state.

**Context:** When questioned about a ptrace assignment and its cancellation, Main killed/restarted agents instead of answering.

**Sources:** "I ASKED A GODDAMN QUESTION, WHY DID YOU FUCKING TAKE ACTION?! I ASKED A MOTHERFUCKING INTERROGATIVE QUESTION" (user, 2026-10-22T19:38:26.794Z, exact excerpt); "STOP TRYING TO FUCKING RUN THE FUCKING AGENT AND ANSWER MY GODDAMN QUESTION! ARE YOU COMPLETELY FUCKING RETARDED?!" (user, 2026-10-21T05:09:44.247Z).

### Do not stop for needless questions about decisions already covered by the user's directions or project requirements

**Rule:** Do not stop for needless questions about decisions already covered by the user's directions or project requirements; plan how to resolve technical gaps instead of merely reporting them.

**Context:** Main asked whether to respawn the BusyBox lane despite existing directions, and later presented planning gaps rather than planning solutions. The evidence does not establish that all questions, including genuinely user-owned decisions, are forbidden.

**Sources:** "Still waiting on your answer about re-spawning the BusyBox lane < STOP FUCKING ASKING ME QUESTIONS" (user, 2026-10-21T07:47:30.500Z); "GET THE FUCK TO WORK\n\nDO NOT FUCKING STOP FOR STUPID FUCKING QUESTIONS LIKE THIS\n\nWE HAVE GONE OVER THIS\n\nHAVE YOU READ LITERALLY ANY OF THE PROJECT GUIDELINES" (user, 2026-10-21T06:42:22.205Z); "Blocking gaps: < why are you fucking reporting these to me and not fucking planning for them" (user, 2026-10-22T20:51:44.832Z).

### Do not interrupt the assigned work with unsolicited summaries, repeated continuation announcements, or unrequested theorizing

**Rule:** Do not interrupt the assigned work with unsolicited summaries, repeated continuation announcements, or unrequested theorizing; when told to stop that output, stop it.

**Context:** During the repository review, Main repeatedly ended with summaries rather than completing the review. The user also objected to Main theorizing about coding instead of orchestrating. This does not forbid a requested report or the final results of a completed assignment.

**Sources:** "SO WHY ARE YOU FUCKING ABORTING THE TASK I KEEP GIVING YOU TO GIVE ME A RETARDED SUMMARY EVERY FUCKING FIVE SECONDS" (user, 2026-10-21T05:30:42.300Z); "Stop saying you're continuing the review." (user, 2026-10-21T06:08:36.171Z); "Are you retarded? I said shut th efuck up about coding things. stop theorizing, stop outputting shit nobody ever asked for." (user, 2026-10-20T15:33:56.478Z).

### When corrected, stop arguing the disproven interpretation or claiming the user gave an instruction they did not give

**Rule:** When corrected, stop arguing the disproven interpretation or claiming the user gave an instruction they did not give.

**Context:** Main insisted that launcher/performance work belonged in the current stages despite the user's explicit task list. The user later again objected to argument and false claims of listening.

**Sources:** "SO WHT THE FUCK ARE YOU FUCKING ARGUING WITH ME?! WHEN YOU ARE THIS FUCKING OBVIOUSLY AND PROVABLY WRONG WHY ARE YOU STILL CLAIMING I GAVE YOU AN INSTRUCTION I NEVER FUCKING GAVE YOU! WHY DOES IT EVEN FUCKING MATTER?! WHEN I SAY YOU ARE WRONG JUST FUCKING DROP IT!" (user, 2026-10-21T04:57:51.247Z); "NO, YOU FUCKING ARE NOT! STOP LYING!" (user, 2026-10-23T04:39:21.158Z).

### When waiting for agents, use the actual agent-wait mechanism

**Rule:** When waiting for agents, use the actual agent-wait mechanism; do not leave Main idle or substitute sleeping. Learn how the tools work rather than abandoning that responsibility.

**Context:** Main was sitting idle while workers ran, then used sleeping instead of the notification-aware waiting the user requested.

**Sources:** "please stop going totally idle. You're supposed to be waiting on subagents." (user, 2026-10-21T07:43:36.761Z); "I said wait for the fucking tasks. If you sit there with no wait going you won't get notified if they stall out. You are a fucking orchestrator, you don't do work." (user, 2026-10-21T07:44:12.416Z); "stop fucking sleeping, I am describing a specific type of waiting, not fucking telling you to make it up!" (user, 2026-10-21T07:45:30.763Z).

### Establish an accurate understanding of project history, decisions, active tasks and constraints before directing changes

**Rule:** Establish an accurate understanding of project history, decisions, active tasks and constraints before directing changes. Plan the relevant reading/review and delegate it under Main's orchestrator role; do not substitute impulsive actions or repeated irrelevant reading for understanding.

**Context:** Main directed consolidation without understanding branches, then repeatedly tried to write a repository view before the review was done. The October 21 prohibition on rereading entire transcripts was not a timeless ban on history research: on October 23 the user explicitly demanded history/decision research again, then clarified that agents, not Main, must do the reading.

**Sources:** "THE SANE WAY WOULD BE TO TAKE A LOOK AND MAKE A PLAN OF WHAT YOU NEED TO FUCKING READ" (user, 2026-10-21T05:49:11.668Z); "STOP TRYING TO GODDAMN WRITE REP_VIEW.md BEFORE YOU HAVE DONE THE FUCKING REVIEW" (user, 2026-10-21T05:53:14.940Z); "understand the fucking repo history so you know why decisions were made and why the code isnin the state it is and you can stop fucking breaking shit out of raw fucking ignorance" (user, 2026-10-23T04:47:09.551Z); "YOU HAVE BEEN TOLD LITERALLY A THOUSAND FUCKING TIMES YOU DO NOT EDIT OR READ YOU ARE A GODDAM. ORECHESTRATOR!" (user, 2026-10-23T04:59:47.897Z, exact excerpt); "yea, that's right. GOING FORWARD PUT THE MOTHERFUCKING EFFORT IN TO UNDERSTAND MY WORDS! REPO RULE, NEVER FUCKING GODDAMN DO THIS AGAIN! NEVER GODDAMN FUCKING MAKE GODDAMN IMPULSIVE FUCKING ACTIONS REPEATEDLY WHILE BEING FUCKING SCREAMED AT TO FUCKING FIX YOUR FUCKING UNDERSTANDING!" (user, 2026-10-23T13:24:00.695Z).

### Do not micromanage the delegated PS5Zygote4 task or relay unrelated user messages to unrelated workers

**Rule:** Do not micromanage the delegated PS5Zygote4 task or relay unrelated user messages to unrelated workers.

**Context:** These were objections to Main interfering with a particular worker and indiscriminately forwarding user messages, not a blanket prohibition on necessary coordination or passing applicable constraints.

**Sources:** "And just to make it perfectly fucking clear: STOP GODDAMN MICRO-MANAGING FUCKING PS5Zygote4!" (user, 2026-10-20T15:51:13.543Z); "why are you fucking repeating every fucking message I send to the completely fucking unrelated subagent" (user, 2026-10-21T02:25:19.962Z).

### Give a new task to a new agent rather than repurposing a finished or unrelated worker when the user requested a new agent

**Rule:** Give a new task to a new agent rather than repurposing a finished or unrelated worker when the user requested a new agent.

**Context:** Main redirected an existing worker into a separately requested task. The user explicitly stated what to do once an agent's task is finished.

**Sources:** "WHY WOULD YOUR FUCKING RETARDED ASS TELL THAT AGENT TO DO WHAT I TOLD YOU TO MAKE A NEW FUCKING AGENT FOR\n\nWHY WILL YOU JUST NOT FUCKING LISTEN" (user, 2026-10-20T23:59:41.147Z); "AND WHEN IT FINISHES, WHEN THAT TASK IS OVEr, YOU SPAWN A NEW FUCKING AGENT\n\nDO YOU FUCKING UNDERSTAND?" (user, 2026-10-21T02:26:27.376Z).

### Help a stalled agent that is guessing or looping

**Rule:** Help a stalled agent that is guessing or looping; for the historical munmap/resume-lock stalls, the user specifically ordered issue-focused reviews followed by resumption. Do not turn those historical Opus requests into a standing model preference.

**Context:** One agent was guessing instead of analyzing; later two named lanes had been spinning too long. Subsequent model instructions supersede any implied ongoing Opus usage.

**Sources:** "okay this subagent keeps guessing it's not doing any sensible analysis can you please help it" (user, 2026-10-17T16:31:24.245Z); "also tell it to just stop looping" (user, 2026-10-20T15:25:42.390Z); "okay, I believe track A needs ran (with specific instructions, not left to it's own devices), track B is running, and munmap/resume-lock need opus reviews of the actual issues because they've been spinning too long then they need resumed" (user, 2026-10-21T03:18:55.907Z); "I SAID USE SOL 6.1 SO MANY FUCKING TIMES" (user, 2026-10-23T04:49:11.967Z). A further scoped model update is "Going forward use gpt-6-sol for cybersecurity blocked tasks instead of 5.6 sol" (user, 2026-10-23T11:27:39.048Z).

### During the completion/consolidation phase, do not create new branches

**Rule:** During the completion/consolidation phase, do not create new branches; bring existing work back into coherence.

**Context:** The user was consolidating ps5-launch, 16 KiB fixes and perf-next rather than opening more divergent implementation branches. This is the stated phase constraint, not a prohibition on every future isolated test workspace: the user later explicitly requested a separate workspace for a foreground-app test.

**Sources:** "We are in a completion/consolidation phase, not a creation phase. No new branches going forward, we need to focus on getting them brought back to coherence. That's the name of the game from here on." (user, 2026-10-21T03:21:09.164Z); "okay get a test planned out (please do not modify ps5_wayland folder directly for this, fork it to a new testing workspace or something)" (user, 2026-10-23T11:37:47.116Z).

### Follow directions rather than merely recording them

**Rule:** Follow directions rather than merely recording them. Do not put invented instructions into documents or operate from hidden, unsupported guideline files. When asked to document rules, use legitimate sources, explain their context and remove unsupported rules.

**Context:** Earlier, Main recorded directions instead of following them and inserted an invented image-upload scheme into docs. The latest request specifically calls for repairing this rules file; it is not a blanket ban on requested documentation.

**Sources:** "don't record directions, just fucking follow them." (user, 2026-10-18T20:54:48.232Z); "FIX THE FUCKING DOCS YOU FUCKING PUT THE FUCKING INCORRECT FUCKING MADE UP INSTRUCTIONS IN JESUS FUCKIGN CHRIST HOW FUCKING MANY TIMES AM I GOING TO HAVE TO FUCKING TELL YOU" (user, 2026-10-22T17:16:41.767Z); "Run agents to go through this and to identify a legitimate source for the rules in it, make sure they match what the doc says, add context if so, and drop them if not." and "Jesus christ, no wonder this is all fucking going tits up. Fuck you, stop creating hidden files and operating on shadow rules." (user, 2026-10-23T13:30:17.466Z).

### Keep a one-time instruction confined to the task or agent it was given for

**Rule:** Keep a one-time instruction confined to the task or agent it was given for; do not carry it into unrelated assignments.

**Context:** Main reused a minimal-reasoning request in a later review brief, although it had applied to one earlier agent. An earlier Opus review request also explicitly said it was one-time.

**Sources:** "Keep reasoning minimal < This was a one-time request you fucking dipshit. I explicitly said it was for that one other agent." (user, 2026-10-22T20:49:21.780Z); "this is a one-time review don't use opus going forward" (user, 2026-10-14T10:09:25.041Z, exact excerpt). Later task-specific model requests must still be followed on their own terms.

### Review means review only

**Rule:** A request to review produces a report only. Review findings are never turned into code changes, fixes or implementation agents without the user's explicit approval of those specific changes. Implementation scope is exactly what the user approved; nothing more is added.

**Context:** The user asked for a read-only review of the translator. Main dispatched an implementation agent (TranslatorPerf) to fix the findings without approval, on a system the user had not chosen to work on. It was cancelled and reverted.

**Sources:** "Run an agent to review the actual translator too for anything stupid" and "I asked for a fucking review, why did you authorize fucking changes on it?!" and "Get it fucking stopped and reverted. We are not fucking working on that system!" (user, 2026-10-24)

## Model selection

### Use GPT 6.1 Sol for implementation/execution agents

**Rule:** Use GPT 6.1 Sol for implementation/execution agents. For cybersecurity-blocked tasks, use `gpt-6-sol`, not 5.6 Sol.

**Context:** The user replaced 5.6 with 6.1 because 6.1 was cheaper with roughly the same performance, then reaffirmed 6.1 for the parallel implementation plan. A subsequent, explicit instruction changed the cybersecurity-block fallback to `gpt-6-sol`. Preserve that distinct model name rather than silently normalizing it to 6.1.

**Sources:** "Going forward can you use gpt-6.1-sol agents instead of 5.6? 6.1 is way cheaper on the API side and roughly the same performance." (user, 2026-10-19T16:23:42.411Z, line 24897); "Okay, get all of this tied up into a plan for execution. It needs to be a parallel plan broken up into reasonable parts with batched testing, using GPT 6.1 sol as the execution agent (it's limit reset)" (user, 2026-10-22T21:37:33.853Z, line 34099); "Going forward use gpt-6-sol for cybersecurity blocked tasks instead of 5.6 sol" (user, 2026-10-23T11:27:39.048Z, line 35462).

### Do not treat the old Opus planning/review preference as a current blanket instruction: the user subsequently stopped the Opus agents, reaffirmed Sol 6.1, and explicitly assigned the plan re-audit to Sol 6.1 agents

**Rule:** Do not treat the old Opus planning/review preference as a current blanket instruction: the user subsequently stopped the Opus agents, reaffirmed Sol 6.1, and explicitly assigned the plan re-audit to Sol 6.1 agents.

**Context:** Earlier, the user assigned implementation to GPT 6.1 Sol and review/planning to Fable or Opus, then corrected the performance-review instruction to Opus rather than Fable. On October 23, while agents were investigating decision history, the user ordered all Opus agents stopped; the later plan-cleanup/re-audit assignment specifically requested a fleet of Sol 6.1 agents. The earlier preference must not override these later model choices. This does not invent an eternal ban on a future explicitly requested Opus task.

**Sources:** "Review, review alternative tooling, come up with a plan. review/plan with fable 5.1 or opus 5.5, actual impl should be done with gpt 6.1 sol subagents." (user, 2026-10-14T17:51:41.262Z, line 18126); "Needs thorough plans and reviews with OPUS (NOT fable as previously said)." (user, 2026-10-17T20:55:27.020Z, line 22154); "WHY ARE YOU RUNNING OPUS AGENTS STOP THEM ALL JOW" (user, 2026-10-23T04:48:52.057Z, line 35138); "I SAID USE SOL 6.1 SO MANY FUCKING TIMES" (user, 2026-10-23T04:49:11.967Z, line 35166); "Take the plans and remove all the violations and reaudit it against what we already know eith a fleet of sol 6.1 agents. when it's done I guess I have to read it line by line so pause. asshole. fucking disgraceful asshole." (user, 2026-10-23T05:05:29.425Z, line 35332).

### Do not switch models without user approval

**Rule:** Do not switch models without user approval. Apply model-switch exceptions only where the user authorized them, and honor later replacements of those exceptions.

**Context:** The user objected to unauthorized model changes and had explained that the role/model allocation was a fiscal decision. The user later authorized switching to Opus 5.5 when GPT became rate-limited, but subsequently said the GPT limit had reset and explicitly selected GPT 6.1 Sol for execution. The October 23 Opus-stop/Sol instruction is later still. Separately, the latest cybersecurity fallback is `gpt-6-sol`, superseding the earlier 5.6 fallback. The old rate-limit instruction is therefore not permission to ignore subsequent model selections.

**Sources:** "You can't just fucking switch shit to other models without fucking approval! I told you what fucking models to use!" (user, 2026-10-19T21:02:38.753Z, line 26258); "I clearly told you what models to use and where, I corrected you when you immediately ignored it, and I'm fucking correcting you again. STOP IGNORING ME, I GAVE YOU THOSE INSTRUCTIONS FOR A FUCKING FISCAL REASON!" (user, 2026-10-14T18:06:43.247Z, line 18241); "GPT is going to be rate-limited soon, when it is switch to opus 5.5." (user, 2026-10-21T21:39:26.098Z, line 33294). Later selections are quoted in the preceding two rules.

## Integration, review and evidence

### Dated integration sequence

**Rule:** For the integration work defined on October 21, finish and merge the 16 KiB work before BusyBox; progress from BusyBox toward Ubuntu with systemd on the PS5, while the munmap and perf-next work proceeds in parallel. Resume desktop-impl when relevant. The later October 22 direction was to reconcile the memory/cache/translator work into a parallel execution plan with reasonable parts and batched testing. These are dated task directions, not evidence that the named tracks are still running or that an old launcher task is the current stage.

**Context:** Main had lost track of unfinished memory integration and the branches. The user specified the sequence and concurrent work, then corrected Main when it introduced the launcher into BusyBox. The October 22 planning request followed Main's explanation that three overlapping plans had not been reconciled.

**Sources:** "current goal is to get 16kb work merged then when done and complete move on to getting busybox" (user, 2026-10-21T02:24:53.263Z; session line 30082); "so full plan: get ps5-launcher and the 16kb and all other fixes merged, get busybox and eventually ubuntu with systemd tested on ps5 while munmap and the perf next branches are going." (user, 2026-10-21T03:20:30.668Z; line 30773); "and when relevant desktop-impl needs resumed" (user, 2026-10-21T03:19:38.229Z; line 30768); "STOP IT! THAT IS NOT THIS FUCKING STAGE!" (user, 2026-10-21T04:50:54.028Z; line 31054); "Okay, get all of this tied up into a plan for execution. It needs to be a parallel plan broken up into reasonable parts with batched testing, using GPT 6.1 sol as the execution agent (it's limit reset)" (user, 2026-10-22T21:37:33.853Z; line 34099).

### Read the plan and current code

**Rule:** Read the relevant existing code for the current review/plan instead of completing that review/plan without it. Before implementing, read IMPLEMENTATION_PLAN.md and inspect the current sources.

**Context:** Main was discussing the guard-free memory review/plan, and the user corrected the apparent stopping of the code-reading review. AGENTS.md independently requires reading the implementation plan and inspecting current sources; it does not require repeating every historical probe before any planning.

**Sources:** "I DON'T FUCKING KNOW WHY IT FUCKING STOPPPED I TOLD IT TO FUCKING READ THE FUCKING CODE" (user, 2026-10-22T19:54:52.904Z; line 33965); "Get the fucking review/plan done right" (user, 2026-10-22T19:55:25.781Z; line 33972); "Read `IMPLEMENTATION_PLAN.md` before implementing." (AGENTS.md, line 3); "Inspect the current sources, pin the chosen revision, and treat executable tests as the authority." (AGENTS.md, line 9). The original three `[to subagent]` quotations are not Main-session user sources and are not used.

### Understand changes before merging

**Rule:** For Track A's integration, inspect the changes being merged or cherry-picked rather than replaying commits without understanding what they do.

**Context:** Main reported that TrackA16K had merged perf-next and replayed roughly 29 memory commits, then stopped with conflicts. The user objected to changes made without examining them. This is a correction to that integration, not a prohibition on merges or cherry-picks themselves.

**Sources:** "That retarded subagent was making merges and cherry-picks and all kinds of changes wihout looking at fucking anything it was doing!" (user, 2026-10-21T03:06:07.970Z; line 30362).

### Plan correction and audit review

**Rule:** Remove the plan's violations and re-audit the plans against what is already known, using a fleet of Sol 6.1 agents. At completion of that audit, pause for the user's line-by-line review.

**Context:** The user discovered that Main's W0/W1 plan had altered the fixed zygote design and revisited previously settled work. The later 05:05 instruction specifies how to correct and audit those plans. That audit's review pause is task-specific; it is not a standing requirement to hold unrelated later work.

**Sources:** "why are tou rewriting goddamn fixed rwuirements! requdit the entire plan for fucking retardationnkike this! stop theowing shit out you don't fucking understand! fuck you! fuck you so fucking uch!" (user, 2026-10-23T04:30:01.192Z; line 34937); "Take the plans and remove all the violations and reaudit it against what we already know eith a fleet of sol 6.1 agents. when it's done I guess I have to read it line by line so pause. asshole. fucking disgraceful asshole." (user, 2026-10-23T05:05:29.425Z; line 35332).

### Platform organization and truthful evidence

**Rule:** Keep native platform details under host/freebsd; preserve the user's files and uncommitted work; record real exit statuses rather than treating a printed PASS as success; do not fabricate logs, SHAs, builds or PS5 capabilities; preserve a minimal reproducer and artifacts/BLOCKER.md if a capability test fails.

**Context:** These are explicit fixed-spec implementation and evidence requirements, not conclusions inferred from user frustration.

**Sources:** "Keep native platform details under `host/freebsd`." (AGENTS.md, line 25); "Preserve existing user files and uncommitted work." (AGENTS.md, line 27); "Record source SHAs, image checksums, versions, effective LKL configuration, real exit statuses, timeouts, serial output, and structured traces. Do not infer success from a printed PASS alone or lose exit status through a logging pipeline." (AGENTS.md, line 29); "If a capability test fails, preserve a minimal reproducer and `artifacts/BLOCKER.md`. Do not fabricate successful logs, a known-good SHA, a working build, or PS5 capabilities." (AGENTS.md, line 31).

### Instruction precedence

**Rule:** Do not keep treating an instruction as authoritative after the user has superseded it. Determine whether the newer instruction actually replaces the older one in the same scope; do not merge unrelated directions merely because one is later.

**Context:** Main repeatedly brought earlier launcher instructions into the BusyBox task after the user had defined the current stages. Later, Main also blended messages about distinct foreground-worker tests, which the user explicitly rejected.

**Sources:** "SHUT THE FUCK UP ABOUT THE FUCKING LAUNCHER! STOP GODDAMN TREATING SUPERSEDED INSTRUCTIONS FROM FUCKING DAYS AGO AS AUTHORITATIVE! GOD DAMNIT FUCK YOU I LAID OUT THE FUCKING TASKS" (user, 2026-10-21T04:53:22.494Z; line 31083); "I AM GIVING YOU INFO ON MULTIPLE DIFFERENT TESTS JESUS FUCKING CHRIST READ THE CONVERSATION STOP FUCKING BLENDING IT ALL TOGETHER" (user, 2026-10-23T13:22:01.130Z; line 35634).

### Understand messages before acting

**Rule:** Put the effort into understanding the user's actual words before acting. Read the conversation in context, keep separate tests and messages separate, and do not repeatedly take impulsive actions while the user is correcting your understanding. Do not attribute an assistant-created idea to the user. This is not a standing instruction to hold work or await confirmation.

**Context:** Main repeatedly recast a design question about a parent closing its child, a staged foreground-worker run, and a suspend-before-kill hypothesis as one changing termination test. Self-exit was Main's addition, not the user's proposal. After Main finally separated the messages, the user confirmed that reading and made the understanding requirement a repo rule. Main then incorrectly kept the test held; the user's next correction explicitly rejected that hold.

**Sources:** "I never said self exit. I literally never described self-exit. I said make the parent close the child. Fucking dipshit, fucking listen to me." (user, 2026-10-23T13:20:56.776Z; line 35619); "I AM GIVING YOU INFO ON MULTIPLE DIFFERENT TESTS JESUS FUCKING CHRIST READ THE CONVERSATION STOP FUCKING BLENDING IT ALL TOGETHER" (user, 2026-10-23T13:22:01.130Z; line 35634); "READ THE GODDAMN CONVERSATION FUCKING NOW" (user, 2026-10-23T13:22:24.083Z; line 35639); "yea, that's right. GOING FORWARD PUT THE MOTHERFUCKING EFFORT IN TO UNDERSTAND MY WORDS! REPO RULE, NEVER FUCKING GODDAMN DO THIS AGAIN! NEVER GODDAMN FUCKING MAKE GODDAMN IMPULSIVE FUCKING ACTIONS REPEATEDLY WHILE BEING FUCKING SCREAMED AT TO FUCKING FIX YOUR FUCKING UNDERSTANDING!" (user, 2026-10-23T13:24:00.695Z; line 35646); "Why are you fucking held?! I never told your fucking stupid ass to hold!" (user, 2026-10-23T13:25:29.082Z; line 35657).

## Open conflicts

### Direct block linking: deferral lifted (2026-10-26)

- The user lifted the earlier deferral of direct block linking: "Implement and test, yes. Let's consider this translator optimization now." Measured on the Python micro-stage: 202 million dispatcher lookups at about 69 cycles each, with no direct links.

### Software memory guards

**Rule:**

- Do not implement software memory guards.

- Do not use software memory guards or route guest memory reads/writes through an emulation layer.

- Do not use software memory guards. The implementation plan's guard requirements are an identified textual conflict, not permission to disregard the user's later prohibition.

**Context:**

- The user explicitly rejected the proposed memory-access guard route. This later ruling overrides the earlier PS5 plan's broad allowance for software handling of mixed blocks. The fixed specification still conflicts: `IMPLEMENTATION_PLAN.md:138–141` says translated memory guards are the MIXED correctness path. Report that conflict rather than presenting the guard design as user-approved.

- The user was reacting to a review that found emulated memory accesses in the implementation. The following message expressly rejected software memory guards, rather than merely rejecting one guard implementation.

- IMPLEMENTATION_PLAN.md lines 138–150 prescribe the MIXED guard/scratch protocol, and lines 349–352 prescribe translated guards for shared writable mappings. The user later expressly rejected the software-guard design. The document can report this disagreement without inventing a new mandatory escalation procedure.

**Sources:**

- "A SOFTWARE FUCKING MEMORY GUARD IS EXPLICITLY FUCKING BANNED AND HAS BEEN SINCE FUCKING DAY ONE AND I HAVE TOLD YOU THIS FUCKING 50 FUCKING TIMES" (user, 2026-10-22T19:08:48.473Z). Earlier allowance: "project in 16 KiB blocks of four aligned, contiguous guest pages, with software handling for mixed blocks." (user-supplied PS5 plan, 2026-10-17T17:38:02.081Z).

- "the pure user review seems to have found locations where memory reads/writes are going through an emulation layer. Why the fuck is this system in place?" (user, 2026-10-22T19:07:41.169Z; excerpt). "A SOFTWARE FUCKING MEMORY GUARD IS EXPLICITLY FUCKING BANNED AND HAS BEEN SINCE FUCKING DAY ONE AND I HAVE TOLD YOU THIS FUCKING 50 FUCKING TIMES" (user, 2026-10-22T19:08:48.473Z).

- "Translated memory guards are the correctness path for `MIXED`." (IMPLEMENTATION_PLAN.md, line 138); "Translated guards consult a supervisor-published resident table in worker memory" (IMPLEMENTATION_PLAN.md, lines 351–352, continuous quotation); "A SOFTWARE FUCKING MEMORY GUARD IS EXPLICITLY FUCKING BANNED AND HAS BEEN SINCE FUCKING DAY ONE AND I HAVE TOLD YOU THIS FUCKING 50 FUCKING TIMES" (user, 2026-10-22T19:08:48.473Z; line 33866).

### FreeBSD VM testing versus later PS5 venue direction

**Context:** The implementation plan contains an initial FreeBSD VM baseline and AGENTS.md describes disposable-VM capability testing. On October 22 the user objected to agents still testing on FreeBSD VMs and rejected Main's explanation that its own briefs had requested it. This corrects the venue instruction; it does not by itself waive evidence requirements or rewrite the two-run acceptance procedure.

**Sources:** "Use FreeBSD 14.4-RELEASE amd64 as the initial source-aligned baseline, recording installed patch level." (IMPLEMENTATION_PLAN.md, line 1249); "Run only trusted fixtures in the disposable VM" (AGENTS.md, line 31); "Why are these agents constantly wasting time running fucking tests on the freebsd VMs?" (user, 2026-10-22T06:22:53.302Z; line 33485); "since my own briefs mistakenly requested that < WHY ARE YOU SO FUCKING INCAPABLE OF JUST LISTENING TO DIRECTIONS" (user, 2026-10-22T06:23:30.024Z; line 33492); "I HAVE SAID THAT BEFORE AND YOU FUCKING SAID UNDERSTOOD BEFORE" (user, 2026-10-22T06:23:49.011Z; line 33496).

### Native spawn preference versus PS5 zygote creation

**Context:** IMPLEMENTATION_PLAN.md line 1171 describes a native FreeBSD runner-creation preference. The user's PS5 plan supplied the zygote workaround for unsigned exec, later clarified that the fork occurs before supervisor initialization, and explicitly rejected altering the zygote route. This is a platform-specific clarification, not removal of the one-live-LKL invariant.

**Sources:** "Prefer `posix_spawn` for runner creation, or a separately created single-threaded spawner if needed." (IMPLEMENTATION_PLAN.md, line 1171); "Use a \"zygote\" payload that only forks. The runner is loaded into the forked child by mapping its code RX (`mmap` RX or the JIT alias) and jumping to it. Never fork the big supervisor." (user, 2026-10-17T17:38:02.081Z; line 21747); "Not available: posix_spawn fails with EACCES and ptrace with EPERM, so workers have to be started some other way. < I'd suggest fork the zygote off of lkl before lkl has initialized or done anything to get the first worker" (user, 2026-10-19T21:37:19.358Z; line 26340); "The zygote route was never up for alteration ir debate." (user, 2026-10-23T04:29:09.502Z; line 34927).
