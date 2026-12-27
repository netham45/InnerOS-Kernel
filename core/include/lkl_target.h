/*
 * lkl_target.h - the ONE place that selects the build target (docs/PS5_PORT_PLAN.md 2.1).
 *
 * `LKL_TARGET=freebsd` (default) and `LKL_TARGET=ps5` (-DLKL_TARGET_PS5=1, set by core/build/core.mk) differ only here and
 * in the per-target source directory core/target/<t>/.  Portable core directories (entry, host, dev, net, mm, proc, vec,
 * console, frame, bridge) do not test target identity in the preprocessor or at runtime; they use the feature constants below.
 *
 * Assembler-safe (included by entry.S): plain numeric literals, no suffixes, no C-only syntax.
 *
 *   LKL_TARGET_BLOB_ALIGN  required base alignment of the placed image (header.align).  FreeBSD: the 16 KiB split of the
 *                          wired RAM blocks.  PS5: the user's loader places the image at C+0x1000 of a kernel allocation
 *                          (PS5BLB1 v1, docs/PS5_PORT_PLAN.md 3.1), so only 4 KiB is guaranteed; LKL RAM blocks are
 *                          allocated separately and keep their own 16 KiB alignment.  The native kmod loader refuses a
 *                          blob whose header.align differs from LKL_BLOB_ALIGN, so a PS5 blob can never be kldloaded.
 *   LKL_TARGET_PMAP_GRANULE  the unit of the Sony-managed mappings the core still makes through the native pmap (pmap_qenter of shared-memory object pages, the endpoint vm_map placeholder bounds,
 *                          the SDK scanout views): 4 KiB on FreeBSD, 16 KiB on the PS5 (docs/PS5_RESEARCH_ANSWERS.md 2: Sony's pmap_qenter rounds a VA down to 0x4000).  NOT the projection granule (always 4 KiB) and not the unit of guest RAM.
 *   LKL_TARGET_KMAP          1 = the target maps kernel aliases of guest RAM frames (hosted vmalloc, the donated arena) with 4 KiB PTEs it writes itself (core/target/ps5/ps5_kmap.c): host_mem uses lkl_target_kmap_frames /
 *                          lkl_target_kmap_unmap instead of pmap_qenter / pmap_qremove.  0 = the native pmap.
 *   LKL_TARGET_KSTACK_UNIT   bytes of one `pages` unit of a kernel thread's stack (kproc_create/kproc_kthread_add `pages`, td_kstack_pages): 4 KiB on
 *                          FreeBSD, 16 KiB on the PS5 (vm_thread_new 0x560810: kva_alloc((pages << 14) + 0x4000)).
 *   LKL_TARGET_KTHREAD_PAGES `pages` of every LKL kthread: 32 x 4 KiB = 128 KiB on FreeBSD, 8 x 16 KiB = 128 KiB on the PS5 (the PS5 clamps `pages` to 32).
 *   LKL_TARGET_PCB_RSP_OFF / LKL_TARGET_TDS_RUNNING  saved PCB stack-pointer offset and running-thread state used by the host stack sampler.
 *                          Native FreeBSD keeps its existing values; PS5 resolves both from the bound firmware table (C use only).
 *   LKL_TARGET_VMALLOC_RESERVE bytes of KVA host_mem reserves behind the RAM for Linux's hosted vmalloc window: 576 MiB: the stacks of 2,500 tasks (132 KiB each) and 256 MiB for the rest.
 *                          These sizes must match the target's LKL_VMALLOC_WINDOW: percpu areas are allocated from the TOP of Linux's window,
 *                          so a larger kernel range fails to map immediately even if ordinary bottom-up vmalloc appears to work. PS5 limits
 *                          the reservation because each 2 MiB of new kernel KVA costs a page-table page from the OS-wide pool.
 *   LKL_TARGET_TRACK_LEAVERS 1 = every LKL kthread records its thread before its final host-count decrement, and the target's finalizer can wait until each recorded
 *                          thread has left the blob's text (core/host/host_thread.c `lkl_host_leavers_gone`).  Needed where nothing outside the blob waits for the kproc to
 *                          vanish before the image is overwritten (PS5 re-init, docs/PS5_PORT_PLAN.md 3.5).  FreeBSD 0: the native loader's unload scan covers it and the
 *                          generated code is unchanged.
 *   LKL_TARGET_ENDPOINT_CRED_FROM_BOOT  1 = every endpoint process gets (a hold on) the BOOT caller's credentials (FreeBSD: the loader's root credentials).  0 = endpoints keep the credentials the
 *                            kproc "lkl" gave them: the PS5 rule (user, 2026-11-20) is that the core's processes stay in the SYSTEM area, never in the foreground app's container, and the BOOT caller is the app.
 *   LKL_TARGET_BOOT_NEEDS_PREPARE  1 = BOOT refuses (ENXIO) unless LKL_CTL_PREPARE created the host layer (the kproc) first: the BOOT caller is the foreground app, which must never create a process.
 *   LKL_TARGET_RAM_DONATION  1 = guest RAM may come from physical memory DONATED to the core (core/target/ps5/ps5_ram.c, docs/PS5_FULL_SYSTEM_RAM_DESIGN.md): host_mem takes the frames from the lkl_target_ram_* hooks
 *                          (core/host/lkl_host.h) when donated RAM covers the request, and maps them with the target's physical-range mapper; 0 = the page allocator only (the hooks are never referenced).
 *   LKL_TARGET_RAM_HEADROOM  bytes the host must still be able to allocate (and immediately gives back) after BOOT has taken the guest's RAM: a BOOT that would leave the
 *                          console with nothing free fails with ENOMEM instead of starving the kernel's own allocations (docs/PS5_MEMORY_PRESSURE_NOTE.md item 3, plain
 *                          allocation probe: no free-count symbol is needed).
 *   LKL_TARGET_HOST_D0       1 = the target reports the free pages of the host's VM domain 0 and can wake the threads asleep for one (lkl_target_host_d0, lkl_target_host_d0_wake): the lease sampler
 *                          then always runs, for the wakes.  0 = the host's pool is unknown.
 *   LKL_TARGET_LEASE_STACKS  1 = profiling builds sample the lease holder's stack from the lease sampler.
 *   LKL_TARGET_PGOWN         1 = the target keeps the physical-page ownership ledger (core/mm/pgown.h).
 *   LKL_TARGET_SHM_MAP_NOWAIT  1 = the target's adapter maps a shared-memory object without waiting (ps5_ki_shm_map_nowait).
 *   LKL_TARGET_G0_PROBE  1 = run the PS5 stage-G0 page-table probe after BOOT when PS5_G0_PROBE is enabled; 0 = no probe.
 */
#ifndef LKL_TARGET_H
#define LKL_TARGET_H

/* The build profile (make INNEROS_PROFILE=profiled|release, docs/BUILD_PROFILES.md).  0 = release: no recorder, trace, timer or counter that only a log line or a profiler reads.
 * What a freeze or a panic leaves behind (the trail, the wake watchdog, the panic record) does not depend on it. */
#ifndef LKL_PROFILING
#define LKL_PROFILING 1
#endif

#if defined(LKL_TARGET_PS5) && LKL_TARGET_PS5
#ifndef __ASSEMBLER__
#include "ps5_fw.h"
#endif
#define LKL_TARGET_ID          2
#define LKL_TARGET_BLOB_ALIGN  4096
#define LKL_TARGET_PMAP_GRANULE 16384
#define LKL_TARGET_KSTACK_UNIT  16384
#define LKL_TARGET_PCB_RSP_OFF ps5_fw(PS5_FW_PS5_OFF_HOST_PCB_RSP)
#define LKL_TARGET_TDS_RUNNING ps5_fw(PS5_FW_HELPERS_THREAD_RUNNING_STATE)
#define LKL_TARGET_TD_SCHED_PROBE 1               /* stall diagnostics read the td scheduler fields (lkl_host_thread_probe) */
#define LKL_TARGET_TD_PRI_OFF   ps5_fw(PS5_FW_PS5_OFF_TD_PRIORITY)
#define LKL_TARGET_TD_BASE_OFF  ps5_fw(PS5_FW_PS5_OFF_TD_BASE_PRI)
#define LKL_TARGET_TD_CLASS_OFF ps5_fw(PS5_FW_PS5_OFF_TD_PRI_CLASS)
#define LKL_TARGET_TD_USER_OFF  ps5_fw(PS5_FW_PS5_OFF_TD_USER_PRI)
#define LKL_TARGET_TD_SELCPU_OFF 0x602u           /* raw byte: the scheduler's selected CPU (docs/PS5_SCHEDULER_RE.md section 5, kernel_1060 image); td_lastcpu's offset is not known in the tree */
#define LKL_TARGET_KTHREAD_PAGES 8
#define LKL_TARGET_WINDOW_NATIVE_PAGES 2   /* 32 KiB; Sony's own default is one page */
#define LKL_TARGET_ENDPOINT_CRED_FROM_BOOT 0
#define LKL_TARGET_REMOTE_XSTATE 0                /* Sony's FPU save/restore contract is verified only for the current thread */
#define LKL_TARGET_BOOT_NEEDS_PREPARE 1
#define LKL_TARGET_HOST_D0       1
#define LKL_TARGET_LEASE_STACKS  1
#define LKL_TARGET_PGOWN         1
#define LKL_TARGET_SHM_MAP_NOWAIT 1
#define LKL_TARGET_FIXED_CPU_SET 1                /* BOOT selects a target-defined set rather than a CPU count */
#define LKL_TARGET_AMPR_DIAG 1                   /* read-only, 10.60-only A53MM snapshot on user control calls */
#define LKL_TARGET_SMP_WATCHDOG_STATS 1           /* expose the watchdog count to the native SMP sampler */
#if defined(LKL_SMP) && defined(LKL_PRI_RESCUE) && LKL_PRI_RESCUE != 0
#define LKL_TARGET_SMP_PRI_RESCUE 1                /* out-of-band lends may need cleanup outside the syscall frame */
#endif
#define LKL_TARGET_RAM_DONATION 1
#define LKL_TARGET_KMAP 1
#if defined(PS5_G0_PROBE) && PS5_G0_PROBE
#define LKL_TARGET_G0_PROBE 1
#else
#define LKL_TARGET_G0_PROBE 0
#endif
#define LKL_TARGET_GPU_ZC_PRESENT 0                 /* PS5 zero-copy presentation (docs/PS5_ZERO_COPY_PRESENT.md): the guest's scanout stays a GPU image of the server and the presenter composes it; no readback, no row copy.  0 until the compositor implements it */
#define LKL_TARGET_STATS_PERIOD_NS 15000000000ull    /* a counters-only `ps5: stats` ring line every 15 s from the guest's tick programming (host_timer.c; the m3ay slowness analysis had no time series); without LKL_PROFILING only its clock, which the trail's freeze detector reads */
/* -DLKL_GPU_TIMELINE=1 (default off, PS5 only): per-frame scanout timeline ring lines for 300-frame windows (core/target/ps5/ps5_gtl.c, docs/PS5_FIRST_CORE_RUN.md) */
#ifndef LKL_GPU_TIMELINE
#define LKL_GPU_TIMELINE 0
#endif
#define LKL_TARGET_GPU_TIMELINE (LKL_GPU_TIMELINE != 0)
/* -DLKL_GPU_PRESENT_TRACE=1 (default OFF since hwgl13c, PS5 only): the Wayland presenter's bounded per-present / frame done / frame timeout / buffer release ring lines (dev_gpu_wl.c WL_TRACE, 160 per boot): PS5 desktop bring-up */
#ifndef LKL_GPU_PRESENT_TRACE
#define LKL_GPU_PRESENT_TRACE 0
#endif
#define LKL_TARGET_GPU_PRESENT_TRACE (LKL_GPU_PRESENT_TRACE != 0)
/* -DLKL_BOOT_LEDGER=1 (default OFF, PS5 only): a few cumulative-counter ring lines every 50 ms for the first 3 s of the guest's life (core/target/ps5/ps5_ledger.c, docs/PS5_FIRST_CORE_RUN.md): the evidence for the first-moments console wedges, which nothing in kernel memory survives */
/* -DLKL_CENSUS=1 (default OFF, PS5 only): one `ps5: census` ring line at INIT, after PREPARE and at FINI start: every counter of the core that could ACCUMULATE across the sessions of one console boot
 * (lifecycle: kthreads, callouts, upcalls, in-blob threads, wired bytes; page-table pool free + reserve; live RAMMAP exports) so two sessions of a boot can be compared (docs/PS5_FIRST_CORE_RUN.md, candidate (4)) */
#ifndef LKL_CENSUS
#define LKL_CENSUS 0
#endif
#define LKL_TARGET_CENSUS (LKL_CENSUS != 0)
#ifndef LKL_BOOT_LEDGER
#define LKL_BOOT_LEDGER 0
#endif
#define LKL_TARGET_BOOT_LEDGER (LKL_BOOT_LEDGER != 0)
#else
#define LKL_TARGET_FREEBSD     1
#define LKL_TARGET_ID          1
#define LKL_TARGET_BLOB_ALIGN  16384
#define LKL_TARGET_ENDPOINT_CRED_FROM_BOOT 1
#define LKL_TARGET_AMPR_DIAG 0
#define LKL_TARGET_REMOTE_XSTATE 1                /* FreeBSD supports stopped tracees under PROC_LOCK */
#define LKL_TARGET_BOOT_NEEDS_PREPARE 0
#define LKL_TARGET_HOST_D0       0
#define LKL_TARGET_LEASE_STACKS  0
#define LKL_TARGET_PGOWN         0
#define LKL_TARGET_SHM_MAP_NOWAIT 0
#define LKL_TARGET_FIXED_CPU_SET 0
#define LKL_TARGET_SMP_WATCHDOG_STATS 0
#ifndef LKL_TARGET_RAM_DONATION                   /* overridable: the GPU host test builds the PS5 value over a donation of its own (tests/core_gpu_host_donation.inc) */
#define LKL_TARGET_RAM_DONATION 0
#endif
#ifndef LKL_TARGET_KMAP
#define LKL_TARGET_KMAP 0
#endif
#define LKL_TARGET_PMAP_GRANULE 4096
#define LKL_TARGET_KSTACK_UNIT  4096
#define LKL_TARGET_PCB_RSP_OFF 0x28
#define LKL_TARGET_TDS_RUNNING 4
#define LKL_TARGET_TD_SCHED_PROBE 0
#define LKL_TARGET_KTHREAD_PAGES 32
#define LKL_TARGET_WINDOW_NATIVE_PAGES 8   /* 32 KiB */
#define LKL_TARGET_GPU_PRESENT_TRACE 0
#define LKL_TARGET_GPU_ZC_PRESENT 0
#define LKL_TARGET_CENSUS 0
#ifndef LKL_TARGET_BOOT_LEDGER                    /* overridable: the host test of core/target/ps5/ps5_ledger.c */
#define LKL_TARGET_BOOT_LEDGER 0
#endif
#ifndef LKL_TARGET_GPU_TIMELINE                  /* overridable: the host test of core/target/ps5/ps5_gtl.c */
#define LKL_TARGET_GPU_TIMELINE 0
#endif
#define LKL_TARGET_STATS_PERIOD_NS 0ull
#define LKL_TARGET_G0_PROBE 0
#endif

/*
 * The console's values of every option both builds can run.  The PS5 is the product and the FreeBSD build of the core is its test build, so both take these: a VM test or a host test
 * runs the code the console runs.  An option the console gets goes HERE (or into core/build/core.mk for the kernel side); what only Sony's kernel can run stays in the two branches above.
 * tests/console_options_host.py fails when the two builds differ in an option it does not list as console-only.  A test that needs another value passes its own -D (in a VM build:
 * make CORE_CFLAGS_EXTRA=...) and says why there.
 */
#ifndef LKL_TARGET_VMALLOC_RESERVE
#define LKL_TARGET_VMALLOC_RESERVE (576ull << 20)   /* PS5: every 2 MiB of new kernel KVA costs the kernel one page-table page from a ~8000-page pool for the whole OS (ps5_ptpool.h): 288 pages */
#endif
#ifndef LKL_TARGET_TRACK_LEAVERS
#define LKL_TARGET_TRACK_LEAVERS 1
#endif
#ifndef LKL_TARGET_HALT_UNBOOTED_READY
#define LKL_TARGET_HALT_UNBOOTED_READY 1           /* HALT of a core that never booted (INIT/PREPARE only: an app whose RAM donation or attach failed) is a no-op that leaves it BOOTING+prepared, ready for the next BIND/BOOT without the loader re-preparing it (FreeBSD: HALTED) */
#endif
#ifndef LKL_TARGET_BLK_SOLID_STATE
#define LKL_TARGET_BLK_SOLID_STATE 1                /* the disk images live on the console's NVMe/SSD storage (internal or M.2): the virtio-blk device offers DEV_BLK_F_NONROT and the guest's disks are non-rotational, as a Linux VM on SSD storage is configured */
#endif
#ifndef LKL_TARGET_RAM_QUIESCE_MS
#define LKL_TARGET_RAM_QUIESCE_MS 5000              /* HALT waits this long for the app that holds RAMMAP windows to quiesce (LKL_RAMMAP_QUIESCE_*) before it revokes them */
#endif
#ifndef LKL_TARGET_GPU_EDID
#define LKL_TARGET_GPU_EDID 1                        /* the virtio-gpu scanout offers VIRTIO_GPU_F_EDID + a generated EDID of its current mode (docs/PS5_GPU_EDID.md): the guest lists the standard modes below the native one and KDE gets an output identity of its own */
#endif
#ifndef LKL_TARGET_GPU_STAGING
#define LKL_TARGET_GPU_STAGING 0                     /* NO staging copy of a virgl resource's backing: the server maps the guest pages in place (RESOURCE_ATTACH_RUNS) or the resource is refused (OUT_OF_MEMORY); a server without ATTACH_RUNS is not used (docs/PS5_ZERO_STAGING_BACKING.md) */
#endif
#ifndef LKL_TARGET_GPU_SETTLE_TARGETED
#define LKL_TARGET_GPU_SETTLE_TARGETED 1             /* a lifetime-ending gpu job (UNREF / DETACH / ATTACH_BACKING / CTX_DETACH_RESOURCE / UNMAP_BLOB) waits only for the pending streams that can read what it ends, not for every context's (docs/PS5_GPU_LANES.md) */
#endif
#ifndef LKL_TARGET_GPU_CURSOR_LANE
#define LKL_TARGET_GPU_CURSOR_LANE 1                 /* a cursorq request is served before the queued control jobs (it depends on none of them), at most 16 in a row (docs/PS5_GPU_LANES.md) */
#endif
#ifndef LKL_TARGET_GPU_COALESCE
#define LKL_TARGET_GPU_COALESCE 8                    /* up to this many consecutive queued SUBMIT_3D streams of one virgl context go out as ONE SUBMIT_CMD2 (docs/PS5_GPU_COALESCE.md): the gpud submit path costs ~1.3 ms per submit, a frame has 20-40; 0/1 = one submit per stream */
#endif
#ifndef LKL_TARGET_GPU_ASYNC_STATUS
#define LKL_TARGET_GPU_ASYNC_STATUS 1                /* a virgl submit does not block the gpu worker in the ordered SUBMIT_STATUS reply (docs/PS5_GPU_ASYNC_STATUS.md); the FreeBSD tier keeps the blocking wait */
#endif
#ifndef LKL_TARGET_RAM_HEADROOM
#define LKL_TARGET_RAM_HEADROOM (16ull << 20)      /* plus the guest, in the allocator's NORMAL class (the class every other kernel consumer uses): see docs/PS5_FIRST_CORE_RUN.md "What 'available' measures" */
#endif
#ifndef LKL_TARGET_BLK_WB_BYTES
#define LKL_TARGET_BLK_WB_BYTES (4u << 20)          /* virtio-blk write-back ring (core/dev/dev_blk.c, docs/PS5_BLK_WRITEBACK.md): a small write is answered from the ring, written to the host later and merged; 0 = write-through */
#endif
#ifndef LKL_TARGET_GUEST_POINTER
#define LKL_TARGET_GUEST_POINTER 1                 /* the Wayland presenter owns the whole output and the guest owns the input devices (its libinput interprets the touchpad), so the host pointer never learns where the guest's cursor is: MOVE_CURSOR positions are forwarded to the compositor (zwlr_virtual_pointer_v1 motion_absolute, dev_gpu_wl.c) and the guest position rules.  0 = a windowed presenter: the host pointer drives the guest and MOVE_CURSOR is dropped */
#endif
#if !(defined(LKL_TARGET_PS5) && LKL_TARGET_PS5)
/* What the release recipe (ps5/release/core.env PS5_EXTRA_CFLAGS) adds to the console's blob, for the same build profile.  The PS5 build takes these from the recipe only. */
#ifndef LKL_GPU_ZC_PRESENT
#define LKL_GPU_ZC_PRESENT 1          /* needs a server that exports its scanout image and a presenter that composes it: our compositor with gpud inside (testbed/desktop); a bed without them sets 0 */
#endif
#ifndef LKL_GPU_BLOB_TRACE
#define LKL_GPU_BLOB_TRACE LKL_PROFILING
#endif
#ifndef LKL_GPU_REGION_STATS
#define LKL_GPU_REGION_STATS LKL_PROFILING
#endif
#ifndef LKL_GPU_SLOW_JOB
#define LKL_GPU_SLOW_JOB LKL_PROFILING
#endif
#ifndef LKL_TARGET_GPU_CTX_TRACE
#define LKL_TARGET_GPU_CTX_TRACE LKL_PROFILING
#endif
#ifndef LKL_GPU_RES_TRACE
#define LKL_GPU_RES_TRACE LKL_PROFILING
#endif
#ifndef LKL_GPU_FENCE_TRACE
#define LKL_GPU_FENCE_TRACE LKL_TARGET_GPU_CTX_TRACE
#endif
#ifndef LKL_GPU_PIPE
#define LKL_GPU_PIPE LKL_PROFILING
#endif
#ifndef LKL_PROC_STEPS
#define LKL_PROC_STEPS LKL_PROFILING
#endif
#endif

/* Sony's native vmspace/PASID retirement can lag a guest waitpid: a native ENOMEM from fork/exec gets a bounded, sleepable retry. */
#ifndef LKL_NATIVE_VM_RETRY
#define LKL_NATIVE_VM_RETRY 1
#endif

/* -DLKL_PF=1 enables the PS5 sampled per-frame capture recorder. */
#ifndef LKL_PF
#define LKL_PF 0
#endif
#if defined(LKL_TARGET_PS5) && LKL_TARGET_PS5
#define LKL_TARGET_PF (LKL_PF != 0)
#else
#define LKL_TARGET_PF 0
#endif

/*
 * Profiling groups (docs/PS5_FIRST_CORE_RUN.md "Profiling groups").  The profiling work is split into independent groups so the console can enable them one at a time: a bit mask
 * LKL_PROF_GROUPS (-DLKL_PROF_GROUPS=n, e.g. through PS5_EXTRA_CFLAGS).  PS5 default 0 = none of it is compiled in as active code (new diagnostics are default-off); the release recipe
 * turns all of it on, the FreeBSD test build what it can run.
 *   1  KERNEL   futex and workqueue aggregates
 *   2  FAULT    native fault entry phase sums (not per-syscall instrumentation)
 *   4  FT       function timers (lkl_ft_*) in the host layer, devices, ctl, irq thread
 *   8  MW       missed-wake counters (lkl_mw_*) and their timestamps in the host layer and devices
 *   16 SAMPLER  the profile sampler kthread and the 15 s dump (ps5_prof.c: sys/slow/seg/ph/perf/ft/mw lines, lease-holder state classes)
 *   32 STACKS   the sampler's stack reads (saved kernel stack of a blocked/preempted holder, the holder-side stack sample): reads other threads' memory, so it is its own group
 * LKL_PAD_INPUT (-DLKL_PAD_INPUT=1) is a separate switch: BOOT's LKL_BOOT_F_PAD_INPUT only creates the virtio touchpad/gamepad devices when it is 1 (PS5 default 0, FreeBSD 1).
 */
#ifndef LKL_PROF_GROUPS
#if defined(LKL_TARGET_PS5) && LKL_TARGET_PS5
#define LKL_PROF_GROUPS 0
#else
#define LKL_PROF_GROUPS (15 * LKL_PROFILING)          /* the release recipe's 63 without the sampler (16) and stack (32) groups, which read Sony's thread structures */
#endif
#endif
#define LKL_TARGET_PROF_KERNEL  ((LKL_PROF_GROUPS & 1) != 0)
#define LKL_TARGET_PROF_MM (LKL_PROFILING * (LKL_TARGET_STATS_PERIOD_NS != 0))      /* the projector's per-operation timers and lock-wait counters (core/mm/mm_proj.c), for the 15 s stats lines */
/* Detailed lease/entry timing is opt-in via BOOT PERF or CORE_DIAG. */
#ifndef LKL_PROF_DETAIL
#define LKL_PROF_DETAIL 0
#endif
/* -DLKL_RCU_NOWAKE=1 (default off, any target): the kernel's TINY_RCU raises RCU_SOFTIRQ without waking ksoftirqd (docs/PS5_SYSCALL_TIMING.md 9.5); passed to the kernel as profiling bit 32. */
#ifndef LKL_RCU_NOWAKE
#define LKL_RCU_NOWAKE 0
#endif
#define LKL_TARGET_RCU_NOWAKE (LKL_RCU_NOWAKE != 0)
/* -DLKL_SWTRACE=1 (default off, any target): ring of the last context switches of the guest test `wakecount` (profiling bit 64; docs/PS5_SYSCALL_TIMING.md section 10). */
#ifndef LKL_SWTRACE
#define LKL_SWTRACE 0
#endif
#define LKL_TARGET_SWTRACE (LKL_SWTRACE != 0)
/* -DLKL_EPT_PROBE=1 (default off, PS5 profiler): `ps5: ept` lines = the native run state of the guest's endpoint threads (spinning in user space vs asleep in the host kernel vs in an entry). */
#ifndef LKL_EPT_PROBE
#define LKL_EPT_PROBE 0
#endif
#define LKL_TARGET_EPT_PROBE (LKL_EPT_PROBE != 0)
#define LKL_TARGET_PROF_FAULT   ((LKL_PROF_GROUPS & 2) != 0)
#define LKL_TARGET_PROF_FT      ((LKL_PROF_GROUPS & 4) != 0)
#define LKL_TARGET_PROF_MW      ((LKL_PROF_GROUPS & 8) != 0)
#define LKL_TARGET_PROF_SAMPLER ((LKL_PROF_GROUPS & 16) != 0)
#define LKL_TARGET_PROF_STACKS  ((LKL_PROF_GROUPS & 32) != 0)
/* -DLKL_PROC_STEPS=1 (default OFF, any target): per-step failure counters of native endpoint / thread creation (core/proc/proc_start.c: which allocation or call failed, its errno, how many processes, task
 * stacks, kthreads and threads existed at that moment, fork1 duration), read through lkl_proc_steps_get() and written by the core's periodic stats line (`ps5: stats: proc-steps ...`).  Counts into
 * memory only: nothing is printed from a fork/mm/fault path.  Evidence: R39 and R43t refused creation (`core: umh endpoint failed err=12`) with no record of the failing step. */
#ifndef LKL_PROC_STEPS
#define LKL_PROC_STEPS 0
#endif
#define LKL_TARGET_PROC_STEPS (LKL_PROC_STEPS != 0)
/* host sem_up function timers (core/host/host_sem.c: the cost of waking a queued waiter): the PS5 with the FT group only (the FreeBSD tier's behaviour is unchanged) */
#if defined(LKL_TARGET_PS5) && LKL_TARGET_PS5
#define LKL_TARGET_PROF_SEMUP LKL_TARGET_PROF_FT
#define LKL_TARGET_PROF_MEM LKL_TARGET_PROF_FT      /* per-size-class counts of the guest kernel's memcpy/memset/memmove host ops (core/target/ps5/ps5_mem.c) */
#define LKL_TARGET_PROF_BLK LKL_TARGET_PROF_FT      /* PS5 per-disk queue and I/O timings */
#define LKL_TARGET_MEM_FAST 1                       /* size-dispatched memcpy/memset/memmove (core/target/ps5/ps5_mem.{h,c}); the FreeBSD tiers keep rep movsb / the byte loops */
#else
#define LKL_TARGET_PROF_SEMUP 0
#define LKL_TARGET_PROF_MEM 0
#ifndef LKL_TARGET_PROF_BLK                                 /* the core/dev host test builds the per-disk profile with -DLKL_TARGET_PROF_BLK=1 */
#define LKL_TARGET_PROF_BLK 0
#endif
#ifndef LKL_TARGET_MEM_FAST                                   /* core/build/core.mk sets 1 and links ps5_mem.c for the test build; a host test links only the files it tests */
#define LKL_TARGET_MEM_FAST 0
#endif
#endif
#define LKL_TARGET_PROFILE_SAMPLE_MS 2u            /* the sampler's period (a sleeping timed wait, never a spin) */
#ifndef LKL_PAD_INPUT
#if defined(LKL_TARGET_PS5) && LKL_TARGET_PS5
#define LKL_PAD_INPUT 0
#else
#define LKL_PAD_INPUT 1
#endif
#endif
#define LKL_TARGET_PAD_INPUT (LKL_PAD_INPUT != 0)

/* Opt-in PS5 GPU context-loss ring diagnostics; default builds have no trace
 * state or per-command instrumentation. Enable with PS5_EXTRA_CFLAGS. */
#ifndef LKL_TARGET_GPU_CTX_TRACE
#define LKL_TARGET_GPU_CTX_TRACE 0
#endif

/* -DLKL_GPU_PIPE=1 (default OFF, any target): the display-pipeline instrumentation of the virtio-gpu device (core/dev/dev_gpu_pipe.inc, docs/PS5_DISPLAY_PIPELINE.md): a frame id carried from the guest's
 * RESOURCE_FLUSH to the presenter's flip and back to the fence answer, per-stage timestamps and latency histograms in memory, the serial worker's busy fraction and per-command occupancy, inbox depth, per-context
 * submit / fence latency; printed by lkl_dev_gpu_pipe_dump() from the 15 s profile dump (core/target/ps5/ps5_prof.c).  Counters only, never from a fault or mm path. */
#ifndef LKL_GPU_PIPE
#define LKL_GPU_PIPE 0
#endif
#define LKL_TARGET_GPU_PIPE (LKL_GPU_PIPE != 0)

/* The host's USB devices over USB/IP (core/dev/dev_usbip.c): make CORE_USBIP=1, which also gives the guest kernel config/lkl-usb.fragment (pack.py holds
 * the two together).  Compile-time only: once built in, the thread follows usbipd at run time. */
#ifndef LKL_TARGET_USBIP
#define LKL_TARGET_USBIP 0
#endif

/* PS5 BOOT selects a fixed CPU set: Game by default, or all logical CPUs.
 * Sony's resource table names user CPUs 0..12 for Game; native cpuset masks
 * use reversed 16-bit numbering (docs/PS5_SCHEDULER_RE.md). The Game hook may
 * narrow kthreads further only by intersecting their existing native affinity. */
#define LKL_TARGET_GAME_CORES_USER_MASK 0x1fffu         /* user-numbered Game CPUs 0..12 (the single constant) */
#define LKL_TARGET_PS5_ALL_CPUS 16u
#define LKL_TARGET_PS5_CPU_COUNT(all) ((all) ? LKL_TARGET_PS5_ALL_CPUS : (unsigned)__builtin_popcount(LKL_TARGET_GAME_CORES_USER_MASK))
#define LKL_TARGET_GAME_CORES_MIN 2u                    /* never narrow a thread to fewer logical CPUs than this (a one-CPU core stalled the M79 boot) */
#define LKL_CPU_REV16_BIT(x, i) ((((unsigned long long)(x) >> (i)) & 1ull) << (15 - (i)))
#define LKL_CPU_REV16(x) (LKL_CPU_REV16_BIT(x, 0) | LKL_CPU_REV16_BIT(x, 1) | LKL_CPU_REV16_BIT(x, 2) | LKL_CPU_REV16_BIT(x, 3) | LKL_CPU_REV16_BIT(x, 4) | LKL_CPU_REV16_BIT(x, 5) | \
                          LKL_CPU_REV16_BIT(x, 6) | LKL_CPU_REV16_BIT(x, 7) | LKL_CPU_REV16_BIT(x, 8) | LKL_CPU_REV16_BIT(x, 9) | LKL_CPU_REV16_BIT(x, 10) | LKL_CPU_REV16_BIT(x, 11) | \
                          LKL_CPU_REV16_BIT(x, 12) | LKL_CPU_REV16_BIT(x, 13) | LKL_CPU_REV16_BIT(x, 14) | LKL_CPU_REV16_BIT(x, 15))
#define LKL_TARGET_GAME_CORES_MASK LKL_CPU_REV16(LKL_TARGET_GAME_CORES_USER_MASK)   /* the kernel (internal) mask: 0xfff8 */

#endif /* LKL_TARGET_H */
