# Linux i386 processes in the kernel-resident LKL

Design and implementation notes, 2026-11-15. Private16 passed its initial
14.4/11.4 TEST/production gates; Steam then exposed the statfs64 packing gap
described below. Native reference: `artifacts/ia32/native-reference.txt`.

## Baseline failure

Contract's `artifacts/steam/ia32-repro/lkl14-hello32.txt` records `execve`
returning `EINVAL` for a static i386 ELF; Ubuntu's stock Wine 9 i386 loader
fails likewise. Before this change, LKL excluded CONFIG_COMPAT, accepted only
EM_X86_64 ELF, and rejected compat-mode syscalls before entering Linux.
Existing Wine WoW64 segment support is not Linux i386 process support.

## Linux-owned compatibility machinery

* CONFIG_COMPAT/COMPAT_BINFMT_ELF are enabled for the 64-bit kernel-resident
  MMU host. Linux's `fs/compat_binfmt_elf.c` loads ELF32 executables and their
  ordinary i386 interpreters. LKL supplies ELF personality/start-thread hooks.
* `thread.ia32_process` selects address width; `thread.ia32_syscall` selects
  the current syscall ABI. They are independent: ELF64 can issue int80, and
  WoW64's 32-bit code is still part of an ELF64 process. Linux sets address
  width before laying out an exec image, inherits it on clone and replaces
  it on exec. Compat TASK_SIZE is 0xffffe000 (the Linux x86 4-GiB ceiling
  with its top guard); stack/mmap randomization and uaccess honor that limit.
  Native 64-bit CS/SS come from the registered host descriptor metadata even
  before the first user entry, so an ELF32-first task can later exec ELF64.
  Argument staging always uses the 64-bit STACK_TOP_MAX; only final STACK_TOP
  narrows for ELF32. Linux's argument-VMA relocation only moves downward,
  including when an i386 process execs an ELF64 interpreter/program.
* The second syscall table is generated from Linux's
  `arch/x86/entry/syscalls/syscall_32.tbl`, choosing its compat column.
  Linux `compat_sys_*` implements syscall families; Linux's `sys_ia32.c`
  supplies architecture argument packing. The core transports int80's
  ebx/ecx/edx/esi/edi/ebp image; LKL removes the transport tag before
  seccomp/audit/ptrace, which see i386 numbers and AUDIT_ARCH_I386.
* `ia32_signal.c` adapts Linux `arch/x86/kernel/signal_32.c`, with Linux's
  sigframe/ucontext types and x87 conversion from `fpu/regset.c`.
  Only register/segment access and the native lazy-xstate boundary change.
  Legacy sigreturn, rt_sigreturn, alternate stacks and signal restarts use
  the i386 ABI. ELF64/WoW64 retains the existing x86-64 signal path.
* A separate ELF32 vDSO provides AT_SYSINFO and AT_SYSINFO_EHDR,
  `__kernel_vsyscall` and both signal restorers use int80. Its `LINUX_2.6`
  clock symbols read the same sequenced vvar data as x86-64, including
  time namespaces. Unsupported clocks or clock modes take the int80
  fallback; the time32 and time64 clock entry points retain their i386
  output layouts.
* Linux remains authoritative for fork/clone/exec and ptrace. Core endpoints
  remain empty 64-bit FreeBSD processes running 32-bit user code through the
  existing LDT code alias; no FreeBSD ELF activator or Linuxulator is used.
  Compat CLONE_SETTLS takes a user_desc pointer, not an x86-64 FS-base value.
  Both tracer ABIs can read/write the compat TLS descriptor through
  PTRACE_GET_THREAD_AREA/PTRACE_SET_THREAD_AREA. The compat register view
  preserves Linux's 17-word layout and i386 syscall numbers.
* The ethtool compat-layout guard uses CONFIG_COMPAT_FOR_U64_ALIGNMENT
  rather than assuming CONFIG_X86_64 is the only architecture with that ABI.

## Explicit-target ABI audit

The CPU lease does not itself select Linux `current`. Publication and debugger
operations can name a different task; inferring its ABI from `current` is wrong.
The audit covers TASK_SIZE/uaccess, syscall ABI tests, mm/xstate/LDT accessors,
signal-frame setup and ptrace views:

* Ordinary access_ok, string copies, syscall dispatch, ELF layout and signal
  setup operate on the selected current task. Signal entry checks the bound
  task identity; ptrace register views and FPU/TLS accessors use the tracee.
  Copying a ptrace result to userspace still uses the tracer's current mm.
* MM-directed page walks, cached chunks, copies, clears and futex words use
  Linux's existing `mm->task_size`, not the caller's task flag. Linux records
  that limit in setup_new_exec and fork copies it. Before exec establishes it,
  the temporary argument window retains the architecture-wide ceiling.
  No second mm ABI flag or duplicate limit is introduced.
* A handle-directed read selects its task before checking the range. A full
  foreign-mm TLB flush covers the architecture-wide projection, including
  exec's temporary high argument VMA, regardless of the caller's ABI.
* First-publication LDT synchronization takes the explicit task for both its
  mm and native xstate cookie. Already-applied serials do not allocate or
  rewrite the table. Ordinary LDT writes still run in the syscall's current
  task; foreign CS validation inspects the tracee without installing an alias
  into the tracer.

The pre-fix TEST image reproduces the mixed-width failure: 24 i386 GS/LDT
workers cause 32/32 concurrent SSH connections to fail; the cold snapshot
records lifecycle-commit stage 9, EFAULT 14, and 33 failed endpoints.
The same x64 fork/SSH load with 24 x64 workers passes on the unmodified
bb7ad13a production blob. Evidence:
`artifacts/ia32/lkl14-twelfth-pressure.json` and
`artifacts/ia32/lkl14-bb7ad13a-x64-pressure.json`.

## Entry mechanism decision

Main explicitly excluded literal sysenter and compat-mode syscall from
acceptance. The supported ia32 entry is int80, including the vDSO's
__kernel_vsyscall selected by unmodified glibc/Wine through AT_SYSINFO.
Linux also uses this ABI when hardware fast entry is unavailable.

The stock-host limitation is not concealed: vendored FreeBSD 14.4
`sys/amd64/amd64/exception.S:612-617` implements MSR_CSTAR's fast_syscall32
as only `sysret`, without dispatch. Existing native 14.4/11.4 proofs in
`docs/KERNEL_LKL_SEGMENT_ABI.md:145,185-193` record compat syscall returning
without dispatch, and sysenter raising SIGILL. No host MSRs/stubs are
patched, no new instruction-emulation exception is introduced, and no
literal-instruction support is claimed.

The core int80 entry offers the same optional raw-clock fast table as the
x86-64 syscall entry: i386 clock_gettime/getres (time32 and time64),
gettimeofday, time and getcpu use i386 argument registers and output layouts.
Time32 overflow declines to Linux's ordinary handler. Identity queries and
private futex wake use the existing table/policy and fall through unchanged
when refused. With CONFIG_LKL_SMP, identity and futex fast admission are
currently disabled for *both* ABIs, not just i386. In the PS5 #GP int80
emulation, the two-byte trap decode still precedes this shared entry.
The core snapshot reports accepted far-jump/iretq Wine redirects and TSC
cycles spent servicing them after decoding; it excludes the native #GP entry
and rejected redirects.

## TLS: Linux's three GDT entries (12..14) for ELF32 tasks

An ELF32 task gets exactly what an i386 program gets on x86-64 Linux (`arch/x86/kernel/tls.c`): a per-thread array of THREE TLS descriptors, GDT entries 12..14 (selectors 0x63,
0x6b, 0x73).  `set_thread_area(entry_number = -1)` takes the lowest free entry and returns its number (ESRCH when all three are in use; glibc owns one of them, so a glibc program
can allocate two more), an explicit entry 12..14 sets or replaces it, anything else is EINVAL; `get_thread_area`, `PTRACE_GET/SET_THREAD_AREA`, fork and clone copy the array, clone
with `CLONE_SETTLS` installs the user_desc it names, exec clears it.  Validation is `tls_desc_okay`: a present 32-bit data descriptor (contents 0 or 1, any limit, granularity,
writable or read-only); the empty form and the all-zero form clear the entry.  ELF32 exec keeps a null FS (hardware FS0) as before.  ELF64/WoW64 tasks share the same array
(`set_thread_area` through the core's `int $0x80` conversion).  Source: `kernel/arch/lkl/kernel/ext_user/ldt.c`, docs/KERNEL_LKL_SEGMENT_ABI.md sections 4, 11, 12.

How a selector the hardware cannot resolve (FreeBSD's GDT stops at entry 12) reaches the CPU:

* The thread's `fs_sel` / `gs_sel` hold Linux's view (0, a guest LDT selector, or 0x63 / 0x6b / 0x73).  Every register image gets a native stand-in: for an ELF32 task and a FLAT
  descriptor (present, writable expand-up 32-bit data, limit 0xfffff in pages: glibc's TLS) FreeBSD's per-thread flat FS / GS descriptor (0x13 / 0x1b) with the base kept in
  `pcb_fsbase` / `pcb_gsbase` (the native `update_gdt_fs/gsbase` imports; no resource is consumed); for any other descriptor (Wine's byte-granular TEB, anything exotic, every
  descriptor of a 64-bit task) the thread's LDT alias of that slot: an entry of the mm's table above the guest's range, written when the descriptor is set, so the hardware applies
  ANY limit and flags.
* Loads: `mov r/m16,%fs|%gs` of a TLS selector faults (#GP) and the core completes it (the narrow decode exception of KERNEL_LKL_SEGMENT_ABI.md section 11, now also for compat-mode
  code: exactly `8e /4` and `8e /5`, optional `66`, 32-bit addressing, no other prefix), the kernel-mediated loads (clone / fork child start, sigreturn, ptrace SETREGS, exec) map the
  selector at the register image.  Signal frames, ptrace and core dumps show Linux's selector.  Not supported (SIGSEGV as before): `pop %gs`, `lgs` / `lfs`, a far transfer through
  a TLS selector.  `mov %gs,%ax` reads the NATIVE selector, not 0x6b (there is no trap on a read): the flat FS / GS (0x13 / 0x1b) of the ELF32 fast path, or the alias's LDT selector.  A saved native flat selector
  restored later reloads the same flat register, whose base is the CURRENT thread's TLS (getcontext / setcontext keep working, across threads too); an alias selector is the thread's own.  glibc's i386
  `clone()` builds the new thread's `entry_number` from the %gs it read (`shrw $3`): `CLONE_SETTLS` therefore also accepts the native selector's index (3 for the flat GS, the LDT index for
  an alias) and takes it as the slot the creating thread's %gs / %fs holds (`lkl_tls_clone`).  Stock Wine's ntdll does the same with %fs: it reads it once in the main thread (the preloader's descriptor), keeps the value process-wide, and every thread
  it starts calls `set_thread_area(entry = value >> 3)` with its own TEB descriptor and reloads %fs with that value.  `set_thread_area` therefore also takes an entry number that is the
  index of the flat stand-in (2 for FS, 3 for GS) or of the thread's current alias, as the slot that register holds (entry numbers 12..14 are exact; any other number is EINVAL on Linux, so
  nothing valid changes meaning).  A program that reloads the flat stand-in it read keeps its slot (the stand-in's base follows the slot's descriptor, whatever the slot's limit, until the
  next kernel entry puts the exact alias there).  GE-Proton's Wine reloads %fs with 0 (a restored context, `mov %esi,%fs`) between reading it and calling `set_thread_area`; Linux does
  not look at the register, so the index is also mapped to the slot the program LAST loaded into that register (`thread.fs_hint` / `gs_hint`, set by the emulated load) and the register is
  bound to that slot again.  Fixtures: `ia32_tls3 winefs` (both orders).
* Pool: aliases are entries of the native LDT of the PROCESS (machdep.max_ldt_segment, 512 by default, a read-only boot tunable, read and never set), shared by its threads; none for a flat
  ELF32 TLS.  So a glibc program has no thread limit from this; a process with more live non-flat descriptors (Wine threads with a byte-granular TEB) than the table has room for gets ENOSPC from
  `set_thread_area` (counted: `SNAPSHOT ext-user ldt_tls_exhausted`).  The table is shared from both ends: the guest's own `modify_ldt` entries grow up from 0 (every index below the core's 32-bit
  code alias, N-1: 0..510 at the default, 0..8190 with `machdep.max_ldt_segment=8192`; Linux allows 8192), the TLS aliases are taken from N-2 downwards and never below the guest's table
  size, so 511 aliases fit while the guest has no LDT.  A guest write that would reach a live alias is refused ENOMEM (`lkl_ldt_set_locked`).  `modify_ldt(0)` shows exactly the guest's own
  entries (nothing, as on Linux, until it writes one).  Fixtures: `ia32_tls3 ldtwide`, `ldtalias`.
* The hosted-ABI deviation of the earlier design (one slot, index 3, flat descriptors only, `update_gdt_*base` required) is gone.

## Native syscall transport for the i386 vDSO

The i386 vDSO syscall bridge is enabled by default; boot with
`--cmdline 'lkl_ia32_vdso_syscall=0'` to disable it. `AT_SYSINFO`, the i386 vDSO time fallbacks, and the vDSO's two signal
restorers use a far call to the host's native 64-bit user selector and execute
`syscall`. The core recognizes the exact return IP in the current ELF32
task's vDSO and dispatches Linux's i386 syscall table without decoding user
instructions. Ordinary completion returns through `lretl`. Linux sees the
compat EIP/ESP and original argument registers; signal delivery, syscall
restart and clone use that unwind state, not the private far-call frame.

This does not change an application's own `int $0x80` instructions or
libc's inline syscall sites. On PS5 those still take the protection-fault
route. The full `fixtures/ia32.sh run` deliberately covers both transports.
For an isolated counter check, run `fixtures/ia32.sh bridge DIR` (or spawn
`DIR/vdso-bridge` directly). It exercises a restarted read and a vDSO
signal return with no raw `int $0x80`; `vec_int80_served` and
`vec_exceptions` should not increase across that run.

## Fixtures and evidence

`sh fixtures/ia32.sh build DIR` builds static hello, an int80/AT_SYSINFO
entry test, legacy signal/FPU restoration, ELF32-to-ELF64 exec, static/dynamic
lifecycle tests and an oversubscribed TLS test.
`sh fixtures/ia32.sh run DIR` is the LKL-side run, including the i386
loader --version and the hosted TLS-index/descriptor rejection checks.
The lifecycle fixture covers signals/rt_sigreturn, altstack, pthread TLS,
Wine-style modify_ldt %fs, fork+exec, ptrace register/TLS round trips and
syscall stops, and the address ceiling. `ia32-tls3` (libc) and `ia32-tls3-raw` (no libc: three
free entries) check the TLS ABI above: allocation order, ESRCH, descriptor validation,
byte-granular limits, %fs / %gs loads, clone / fork / exec, signals, 300 threads, modify_ldt
next to them (they pass on native x86-64 Linux too).
The ELF64 `ia32-trace` fixture observes the 68-byte and 216-byte register
views at the two exec events, then requires a successful process exit.
The raw entry fixture checks hardware FS0 before any syscall (exit2 identifies
this assertion). Its ELF32 exec parent enters with a live LDT FS; the ELF64
tracer's `--entry` mode checks a single ELF32 exec event. Both parents must
reach the same FS0/int80/vDSO success path after exec.
`sh fixtures/ia32.sh build-windows DIR` uses an i686 MinGW compiler to build
the real PE32 `hello.exe` for the unmodified Ubuntu Wine package.

`ia32-migrate SECONDS` starts 24 i386 threads with different %gs TLS and
Wine-style %fs TEB bases and checks them across syscalls. A TEST blob alone
records actual FreeBSD td_oncpu transitions at vector entries. The existing
168-byte task snapshot's reserved2 word contains CPU mask[7:0] and saturated
CPU-change count[31:8]; production keeps it zero. The controller serializer
emits ia32_host_cpu_mask/ia32_host_cpu_changes only for nonzero payloads.
On the <=8-vCPU acceptance VMs the host harness must observe at least two
CPU bits and multiple changes for every live fixture thread while it runs.
Linux's UP sched_getcpu result is not evidence of host CPU migration.

`fixtures/ia32_mixed.py` is the mixed-width regression: it waits for all 24
compat GS/LDT workers, then concurrently runs 256 i386 fork+exec iterations,
1024 x64 fork+exec iterations and 32 fresh SSH connections (concurrency 4).
Every workload must finish successfully before the workers exit. Supply
the SSH argv as the final `--transport` option, for example:

```sh
python3 fixtures/ia32_mixed.py --directory /tmp/lkl-ia32 --seconds 90 \
  --transport ssh -J kvmhost -p 2362 -i KEY ubuntu@127.0.0.1
```

The same fixture accepts a native reference executor prefix, such as
`--transport podman exec lkl-ia32-fixture-builder sh -c`.

The native Ubuntu 24.04 reference run passed all ordinary fixtures, including
24-thread TLS stress; this proves the fixtures, not LKL compatibility.
`artifacts/ia32/native-ptrace-reference.txt` records the static and dynamic
ptrace register/TLS round-trip controls on the same reference Linux.
The trace renderer's four unflagged x86-64 golden events are byte-identical
and four flagged events identify i386 (`artifacts/ia32/trace-renderer.json`).

### Runtime validation

Private16's matching TEST and production blobs pass the following on
both FreeBSD 14.4 and 11.4: the complete ELF32 fixture run and canonical i386 loader;
stock Ubuntu apt Wine 9 wineboot plus the PE32 hello; stock Wine 11 WoW64
wineboot plus the same PE32 hello; and the mixed 24-worker GS/LDT test with
256 compat fork+execs, 1024 x64 fork+execs and 32/32 fresh SSH connections.
Final endpoint/fork/exec failure counters are zero. Each tier's TEST run forces
all 24 workers through native CPU 0/1/0/1 affinity changes and observes both
CPU bits and increased transition counts for each worker, without TLS errors.
Production task snapshots contain no TEST migration fields. Existing native
interface hooks and exec/TLS/FPU imports pass 19 IDs per tier: 194 checks on
14.4 and 134 on 11.4, zero failures.

Evidence is under `artifacts/ia32/lkl14-sixteenth-*` and `lkl11-sixteenth-*`,
including separate production fixture/Wine and mixed-pressure records.
`artifacts/ia32/loader8-handoff.json` indexes the completed gates and host checks.
The matching source and ten IRQ-fix file hashes are in `sixteenth-source-pair.json`
and `sixteenth-irq-source.json` in that directory. These are the private16
compatibility gates, not a claim that the integration owner's full frozen
host/checkpoint suite has run on the eventual commit.

## Wire-layout contracts and regression coverage

Steam's i386 updater on private16 production 14.4 reported statvfs64 EINVAL
for ".". The independent raw i386 probe supplied statfs64's correct size 84.
The retained ELF proves its compat handler compared against 88, before any
pathname lookup. The table entries already selected compat_sys_statfs64 and
compat_sys_fstatfs64; this was not native-handler dispatch. LKL omitted x86's
UAPI ARCH_PACK_COMPAT_STATFS64 override. The architecture statfs.h now uses
Linux x86's packed/aligned(4) definition; no alternate accepted size or
hand-written statfs converter is introduced.
The obsolete asm/Kbuild generic statfs alias is removed too: that generated
kernel header includes uapi/asm-generic/statfs.h directly and bypasses the
architecture UAPI hook. The new compile-time size/alignment assertions caught
that bypass in the first attempted build, rather than allowing an unchanged
88-byte handler to pass as a fix.

The related layout audit uses Linux's own compat types and conversions:
stat64 has the i386 96-byte packed layout; compat flock64 is packed with its
first 64-bit offset at byte 4; rusage/time32/sigaction and SysV IPC records
use compat-width fields. CONFIG_COMPAT_FOR_U64_ALIGNMENT preserves four-byte
alignment for compat_u64. getdents selects the compat converter, whereas
getdents64 has a common fixed-width record. epoll_event is packed on the
LP64 x86 compiler too (12-byte stride). IPC and socketcall select Linux's
compat multiplexers; native x86-64 semaphore padding remains separate.
Compile-time size/offset checks guard these architecture contracts.

The real ia32_layout.c fixture exercises raw statfs64/fstatfs64 with size 84,
rejects LP64 size 88, and calls glibc statvfs64/fstatvfs64. It also checks
large-file stat/flock records, both directory layouts, sysinfo/rusage,
time32/time64, signal delivery, epoll data, private SysV sem/msg/shm records,
and socketcall's argument vectors and SCM_RIGHTS message packing.
Builds cover i386 time32, i386 time64 and x86-64. Buffers have surrounding
canaries; high-offset sparse files exercise actual 64-bit fields.
`artifacts/ia32/statfs64-root-cause.json` indexes the baseline machine-code
guard, original Steam log and independent failing probe. Extended LKL
validation is required before promoting the packing fix.

## CPU-lease audit

Host-called helpers must not change Linux's global UP IRQ state without the
CPU lease. Generic UP cmpxchg/xchg/atomic64 operations can do so, even when
their name looks like an ordinary atomic memory operation.

The new ABI query is a read-only owned-bound/pinned-PREPARED-handle query
(validation plus READ_ONCE), usable before native first-frame publication
without the lease. It does not accept a stale snapshot handle. New TEST CPU
proof and endpoint-failure records use compiler __atomic operations.
The ia32 syscall, signal/FPU, ptrace and ELF/mm operations run with the Linux
CPU lease; xstate registration explicitly requires it.

The shared LDT-ops publication and four LDT diagnostic counters use compiler
atomics (CoreSkeleton's lease-rule fix). The LDT serial remains a Linux
atomic64: its increments are only dup_mmap and syscall/start-thread LDT
writes under the lease. Shared vDSO calibration arbitration also uses a
compiler CAS; its existing sched_clock/clocksource callers are lease-held,
so that conversion is hardening, not an identified cause of the matrix panic.

## LTP deviations of the LKL kernel (matrix #9 list, written deviations; the LKL-only fails that remain)

* `ioperm01/02`, `iopl01/02` (both ABIs): raw I/O ports belong to FreeBSD (a per-thread TSS bitmap or EFLAGS.IOPL would have to be installed natively, and on the PS5 touching hardware ports
  is a console-safety risk), so the guest is never granted any.  The kernel answers as a Linux kernel under the I/O port lockdown (arch/x86 ioport.c `security_locked_down(LOCKDOWN_IOPORT)`), for
  every caller: EINVAL for a bad range / level, EPERM for anything that would grant access (`ioperm(.., 1)`, `iopl(1..3)`), success for `ioperm(.., 0)` / `iopl(0)` (nothing granted).  ioperm02 /
  iopl02 (EINVAL, EPERM for a non-root caller) pass; ioperm01 / iopl01 expect the grant and still fail.  A real implementation needs a new optional kimport (`amd64_set_ioperm`, FreeBSD 14.4) and
  a KABI/inventory round; owner decision: not done.
* `prctl10` (PR_SET_TSC SIGSEGV / PR_GET_TSC) and `ARCH_SET_CPUID` (`arch_prctl01` expects ENODEV from a CPU without CPUID faulting, which is what ARCH_SET_CPUID now returns; ARCH_GET_CPUID returns
  1): the guest's rdtsc / cpuid run natively and FreeBSD has no per-thread CR4.TSD / MSR_MISC_FEATURES_ENABLES that follows the context switch (no scheduler hook); prctl10 still fails (EINVAL).
* `nice05`: Linux nice is per thread, FreeBSD's is per process and the native threads are scheduled by FreeBSD; the guest's nice values do not change native scheduling.  Needs a new
  kimport and cannot be exact; not done.
* `keyctl05`: needs `modprobe dns_resolver` to succeed; the kernel has the key type built in (CONFIG_DNS_RESOLVER=y) but a distro root has no /lib/modules/<uname -r>/modules.builtin for our kernel, so
  modprobe exits 1 (harness limitation, no kernel mechanism).  With the metadata present (`depmod` over a modules.builtin naming it) modprobe succeeds.
* `fork13` is not a failure: 1,000,000 forks pass in 285 s (Kirk, matrix #9, both ABIs); it is slow (latency phase).  `mlock201` passes on the current kernel.
