# InnerOS documentation

InnerOS is the project that runs an unmodified Linux userspace (stock Kubuntu 24.04 in the reference setup) inside the PS5's GameOS. Several existing names in the code stay as they are and are components of InnerOS:

| Code / repo name | InnerOS component |
|---|---|
| `~/lkl-kernel` (`core/`, `kernel/`), LKL | The InnerOS kernel subsystem: the Linux Kernel Library as a kernel-resident blob (the "core" runtime plus the modified Linux kernel) |
| `~/ps5_module_loader` + `~/lkl-kernel/ps5/loader-patches` | The loader that installs and starts the blob |
| `~/ps5_wayland` (`ps5wl`, `ps5wl-gpud`, launcher, PulseAudio) | The GameOS frontend (foreground app) |

Everything here is derived from the source and the existing design docs under `~/lkl-kernel/docs`. Where the source could not confirm a statement it is marked `[INFERENCE]`. Where docs and source differ, the source wins and the difference is stated. Citations are `path:line` relative to `~/lkl-kernel` unless a repository is named.

## Reading order

| Doc | Question it answers |
|---|---|
| [00-overview.md](00-overview.md) | How can Linux run inside GameOS? Boundaries, components, corrections to the first draft |
| [01-process-loading.md](01-process-loading.md) | How does an unmodified Linux ELF start executing? |
| [02-syscall-dispatch.md](02-syscall-dispatch.md) | How does a syscall from a GameOS-scheduled thread enter and leave Linux? |
| [03-scheduling.md](03-scheduling.md) | How do Linux tasks map onto GameOS scheduling entities? |
| [04-memory.md](04-memory.md) | Who owns which memory and how is it mapped? |
| [05-display.md](05-display.md) | How do pixels get from a Linux app to the screen? |
| [06-vulkan.md](06-vulkan.md) | How do Vulkan and GL commands reach the PS5 GPU? |
| [07-lifecycle.md](07-lifecycle.md) | How are processes and the whole session created, tracked and destroyed? |

## Diagram conventions

Every diagram teaches one mechanism; prose carries what the diagram cannot. Nothing is duplicated between documents: link instead.

| Boundary | Meaning |
|---|---|
| GameOS kernel | Native processes, scheduler, host APIs, hardware |
| InnerOS kernel subsystem | Modified LKL, Linux semantics, syscall handling |
| Linux userspace | Unmodified distributions and applications |
| GameOS frontend | Graphics, audio, shared-memory services |

- Solid arrows are control flow; dashed arrows are data transfer.
- Architecture diagrams show ownership and boundaries; sequence diagrams show dispatch, creation, submission and presentation; a state diagram shows lifecycle; memory maps show address spaces.
- In flowcharts the four boundaries are subgraphs with the names above.
- Diagrams are Mermaid and render on GitHub. Where Mermaid cannot draw a memory map, a table is used instead.
- Terms: **GameOS** is the PS5's stock FreeBSD-derived kernel and system. **Endpoint** is a native GameOS thread that executes a Linux task's user code. **Lease** is the single CPU lease that serialises all Linux kernel execution. **Quartet** is four 4 KiB Linux pages forming one 16 KiB GameOS page.
