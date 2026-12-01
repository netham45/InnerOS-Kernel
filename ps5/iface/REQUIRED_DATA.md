# Required data for the remaining PS5 binding gaps

**89 catalog IDs; 19 shared requests, sorted by IDs affected.** Source: `ps5_bindings.json.records`, each unproven record’s `required_data` and authoritative research citations. Every remaining catalog ID appears once. Additional fixture-only helper gaps are separate, under `ps5_bindings.json.helpers`, with their own exact `required_data`. Completing a request closes its stated prerequisite, not automatically the entire fixture.

**Most entries need port implementation, not more data from you.** Actual extraction requests require firmware **10.60** declarations, existing captures or offline disassembly; addresses are raw image offsets. No newly required named sysctl value was identified.

**Binding research uses existing evidence** (captures, offline disassembly); console runs are the harness's. `callback_phase: true` no longer means `exec_forbidden`: callback admission is the final-phase, acknowledged runtime experiment, owned by the harness. Fatal/fault-injection and CHILD private-vector bans remain static-only.

## 1. Exact PS5-build core assembly objects and typed ISA contracts — no new firmware extraction (14 IDs)

No new firmware extraction. The port needs exact PS5-build entry.S/host_jmp.S objects/disassembly and typed contracts for the already-researched REP, CPUID/XGETBV, RDTSC and empty-asm tests. These are core-owned code, not missing firmware functions.

**IDs:** `inline.core.entry.entry.S`, `inline.core.entry.lkl_keep.h.assembly.8900ca0cbf9c`, `inline.core.entry.lkl_keep.h.assembly.e0baf5f46bd1`, `inline.core.host.host_jmp.S`, `inline.core.host.host_str.c.assembly.350b20c77f71`, `inline.core.host.host_str.c.assembly.9566f7499164`, `inline.core.host.host_str.c.assembly.d51cdd44dcea`, `inline.core.proc.proc_xstate.c.assembly.60d0e5d8baa5`, `inline.core.proc.proc_xstate.c.assembly.a30569bb8c9d`, `inline.core.proc.proc_xstate.c.assembly.b9b2548b0445`, `inline.core.vec.vec_dispatch.c.assembly.aa3f91298729`, `inline.core.vec.vec_fast_calc.h.assembly.58cd31053f68`, `inline.core.vec.vec_fast_calc.h.assembly.5a4df3583ac0`, `inline.core.vec.vec_trace.c.assembly.aa3f91298729`.

## 2. Firmware-matched C declarations/debug types for optional fields, sysentvec and sysent (10 IDs)

Provide 10.60 C declarations/debug types, or independently typed reader/writer/stride evidence, for fork_req, proc.p_handler, syscall_args, thread.td_sa, sysentvec and sysent.sy_flags. Resolve optional-member presence, sv_minuser, declared sysentvec size, and sy_flags width. Zero-filled dumps/padding cannot settle these alone; stripped code may never distinguish unused declarations.

**IDs:** `kabi.offset.fork_req.fr_flags2`, `kabi.offset.proc.p_handler`, `kabi.offset.syscall_args.original_code`, `kabi.offset.thread.td_sa`, `kabi.offset.sysentvec.sv_minuser`, `kabi.offset.sysentvec.sv_onexec`, `kabi.offset.sysentvec.sv_onexit`, `kabi.offset.sysentvec.sv_ontdexit`, `kabi.size.sysentvec`, `kabi.constant.SYSENT_FLAGS_SIZE`.

## 3. Compile-local macro contracts — no PS5 extraction (8 IDs)

Nothing to extract from the PS5. The port must encode selected operand types and evaluation/zero/overflow semantics for these compiler/source operators; none has a unique kernel address.

**IDs:** `loader.MAX`, `loader.max`, `loader.__DECONST`, `loader.__offsetof`, `loader.__predict_false`, `loader.nitems`, `loader.powerof2`, `loader.roundup2`.

## 4. Owned memory-adapter implementation; target declarations only for literal macro claims (8 IDs)

The port owes page-block, executable-memory and reclaim adapters, reusing the existing logical-4-KiB/native-16-KiB mechanism. Only literal firmware macro claims need matched M_EXEC/VM_ALLOC_* declarations or typed producers. Reclaim raw 0x57c2c0 needs explicit native-to-target argument/domain conversion; its primitives are already known.

**IDs:** `kimports.page_block_alloc`, `kimports.page_block_free`, `kabi.constant.M_EXEC`, `loader.M_EXEC`, `loader.malloc_exec`, `loader.VM_ALLOC_NOOBJ`, `loader.VM_ALLOC_NOWAIT`, `loader.vm_page_reclaim_contig`.

## 5. Loader-owned objects and thunks — no dump can supply their eventual addresses (6 IDs)

No missing image address: the port must create/register M_LKL and supply the free_soname/unwind thunks and empty-rights object. For _ucodesel, provide a genuine DATA object/width if known; otherwise the port owns an integer containing the established 0x43 selector. No new sysctl value is requested. `kabi.constant.UTICK_NS` is now derived from the live `symbol.stathz` binding rather than a fixed firmware literal.

**IDs:** `kimports.m_lkl`, `symbol.M_LKL`, `kimports.free_soname`, `kimports.thread_unwind_safe`, `symbol.cap_no_rights`, `symbol._ucodesel`.

## 6. Checked LDT adapter and loader-local request layout — no new setter address needed (6 IDs)

Nothing further to extract for the known building blocks. The port owes a checked allocate/lock/validate/store wrapper, loader-local request layout and executable binding over raw 0x4b9390/0x4b9620, using live max_ldt_segment. An internal descriptor writer is not native amd64_set_ldt.

**IDs:** `kimports.ldt_set`, `loader.amd64_set_ldt`, `inline.sizeof.i386_ldt_args`, `inline.struct.i386_ldt_args.start`, `inline.struct.i386_ldt_args.num`, `inline.struct.i386_ldt_args.descs`.

## 7. Receive/listener callback setter implementation and retirement (6 IDs)

The port owes owned setters, receive-lock discipline and callback retirement; typed receive flag/function/argument helpers and wake/clear evidence now exist. Callback admission is measured in the separately acknowledged final phase, not required as prior static proof. Supply exact function bodies/callers only if proposing an additional image-resident setter. The image’s accept-filter installer is not an arbitrary caller-owned setter.

**IDs:** `kimports.solisten_upcall_set`, `kimports.soupcall_set`, `loader.solisten_upcall_set`, `loader.soupcall_set`, `hook.kimports.solisten_upcall_set.func`, `hook.kimports.soupcall_set.func`.

## 8. Owned syscall-helper metadata, private-vector lifecycle and SYSINIT binding (6 IDs)

No missing firmware object: the port owes helper metadata/sentinel declarations, private-vector publication/rollback/retirement and target-versioned SYSINIT binding. Supply matched headers only for independent literal NO_SYSCALL/SYSCALL_INIT_LAST claims; existing tables/dispatcher do not define loader-owned metadata sizeof.

**IDs:** `inline.sizeof.syscall_helper_data`, `loader.NO_SYSCALL`, `loader.SYSCALL_INIT_LAST`, `loader.syscall_helper_register`, `loader.syscall_helper_unregister`, `loader.sysinit_tslog_shim`.

## 9. Exact target nameidata declaration and VOP argument-record/callback contracts (3 IDs)

Provide declared sizeof(nameidata) and typed VOP_GETATTR/VOP_UNLOCK argument-record/callee contracts from 10.60 declarations/disassembly and callers. The known write through +0xe7 is not declared sizeof. Also identify a suitable target read-only fixture path; its vnode/credential/lock behavior remains unobserved, not authorized to probe here.

**IDs:** `inline.sizeof.nameidata`, `loader.VOP_GETATTR`, `loader.VOP_UNLOCK`.

## 10. Private mutex/SX helper bodies and direct callers, or use public-operation adapters (3 IDs)

Provide full 10.60 bodies and direct-caller argument setup for __mtx_lock_sleep at raw 0x4eed40 and any real _sx_slock_int/_sx_sunlock_int entries. Otherwise the port can adapt already-bound public operations. The mutex second input is requesting td, not native observed-owner.

**IDs:** `loader.__mtx_lock_sleep`, `loader._sx_slock_int`, `loader._sx_sunlock_int`.

## 11. SX assertion declaration/predicate — static inspection only (3 IDs)

Provide exact assertion-mode declarations/predicate or a genuine direct entry’s disassembly/prototype. The class callback raw 0xc45090 is a no-op, not _sx_assert. The port may implement a static ownership predicate; never trigger assertions/panic.

**IDs:** `loader.SA_XLOCKED`, `loader._sx_assert`, `loader.sx_assert`.

## 12. Credential/filecaps adapter implementation — no new fixture alias can prove a raw function (3 IDs)

Nothing additional to extract unless proposing independent raw crcow/filecaps functions: then supply their complete bodies/callers. Otherwise the port owes credential hold/release/generation and filecaps-initialization adapters. Endpoint/fd-install fixture aliases do not prove those standalone functions.

**IDs:** `loader.crcowfree`, `loader.crcowget`, `loader.filecaps_init`.

## 13. Kernel-pointer sigaction implementation and owned sendsig interposition (3 IDs)

Provide a genuine five-input kernel-pointer sigaction body/callers if known; raw 0x583680 is a two-input user-pointer syscall, not that API. Otherwise the port owes an implementation. Target vector+0x30 and the three-input callback ABI are bound in `helpers.sysentvec.sendsig_callback`; all three typed stock vector objects (677 `0x1a7a850`, 734 `0x1a7a6d8`/`0x27ae240`) point to thunk 0x2aea50. The fixture still needs a private owned-vector installer, synchronous chain to its captured original, signal-state retirement and user observation; do not modify any stock vector.

The image's only arbitrary disposition writer is inlined inside syscall
`0x583680(td,user_uap)`: it copyins a 0x20-byte user action and copyouts the
old action to a user pointer. Its two-input ABI cannot be rebound to
`kern_sigaction(td,sig,kernel_act,kernel_old,flags)`; a direct call would
dereference the integer `sig` as a request pointer. Querying the current
process's borrowed `sigacts` while holding proc+0x148 then sigacts+0xcc0 may
copy a snapshot into owned storage, but it does not install/query/restore
through the selected five-input contract. Never keep an interior sigacts
pointer after unlocking, or mutate/restore dispositions shared with the
user's other threads without an isolated owned process and complete locking,
refcount and rollback proof (`research/E_fpu_sig.md:23-48`).

**IDs:** `kimports.kern_sigaction`, `loader.kern_sigaction`, `hook.sysentvec.sv_sendsig`.

## 14. Exclusive ownership evidence for candidate proc/thread application slots (2 IDs)

Provide matched declarations and typed constructor/reuse/destructor plus reader/writer evidence establishing exclusive ownership of proc+0xbb8 and thread+0x518, or the port must use an external registry. Zero captured values prove nothing about ownership; neither slot is cleared on reuse. No live write test.

**IDs:** `kabi.offset.proc.p_emuldata`, `kabi.offset.thread.td_emuldata`.

## 15. Static containment/ABI proof for the two kernel fault fixtures — never run them (2 IDs)

Static recovery-owner/trapframe/lifecycle analysis only: consistently use PCB recovery+0x108 and the 0x110-byte target trapframe. Both IDs deliberately fault the kernel and remain exec_forbidden. No console fault or recovery experiment can be requested as their test.

**IDs:** `inline.core.entry.fault.c.assembly.cff9572afccb`, `inline.core.entry.test_k1.c.assembly.5bc7efcc5760`.

## 16. Disambiguate retained header-only names before requesting firmware data (2 IDs)

First establish a real caller: these retained declarations have no use sites. Only then request the exact version[] DATA object or the intended socket API/callable. Kernel socreate is not automatically userland socket(int,int,int); this is an inventory/name ambiguity.

**IDs:** `symbol.version`, `loader.socket`.

## 17. Actual ia32 dispatcher body/callers, if claiming one exists (1 IDs)

Provide an identified 10.60 ia32 dispatcher’s full body/callers/frame-return ABI if claiming one exists; otherwise the port needs its own translation binding. The surveyed DPL0 int80 gate and bare compat return are not that function. No IDT changes or trap probes.

**IDs:** `kimports.ia32_syscall`.

## 18. User-FPU image accessor/extent and already-captured enabled-state evidence (1 IDs)

Provide matched FPU accessor/allocation extent evidence for the inline user image at PCB+0x1c0, and enabled XSAVE mask/size from existing captures. Do not treat the inline image or PCB+0x148 as an unconditional user-save pointer. Uncaptured runtime/thread coverage remains unknown; no new CPU/memory probe.

**IDs:** `kabi.offset.pcb.pcb_save`.

## 19. Whole-lockstat enable global and its typed producer/consumer (1 IDs)

Provide the whole-lockstat enable DATA address, width and actual typed readers/writers, or specify an adapter policy. Known per-probe IDs/enables are not a single global boolean; a stripped-name search alone does not prove absence.

**IDs:** `symbol.lockstat_enabled`.

## 20. Owned callback fixture prerequisites (helpers, not catalog IDs)

`helpers.private_vector_callback_owner`,
`helpers.private_vector_callback_active`,
`helpers.private_vector_stock_sendsig_original`, and
`helpers.private_vector_original_syscall/fetch/set/trap` are **proven
interface-loader-owned extension fields**, not native sysentvec members.
The interface-only patch copies 0x200 bytes of the stock vector into its
writable private clone, stamps `helpers.iface_clone_owner_magic`
(`0x3145584543494649`) at `+0x200`, initializes the typed `uint64_t` owner
pointer at `+0x208`, zeroes the `uint32_t` active callback count at `+0x210`,
and captures the real stock `sysentvec.sendsig_callback` from native `+0x30`
at extension `+0x218` **before** publishing `proc.p_sysent`. Four further
original hook slots at `+0x220` sy_call, `+0x228` fetch, `+0x230` retval-set
and `+0x238` trap start zero; each case ARM must snapshot its observed
original before publishing the replacement, without claiming loader stamped
nonzero originals. The extension occupies clone `+0x200..+0x23f` (64 bytes,
vector extent `0x240`); the private syscall table starts at clone+0x2000.
An inactive/unowned sendsig wrapper must chain the captured nonzero canonical
stock handler, not drop signals. Other hooks must fall back to their case-owned
snapshots after ARM, including native NULL behavior where applicable.
Callbacks must derive
`td+8 -> proc+0xa00 -> private vector`, verify identity and magic, increment
and decrement the active counter around each invocation, then restore the
slot and wait for counter drain before releasing their owner. This static
contract does not claim a PS5 callback has executed or passed CFI.
Image-zero native words `sysentvec+0x110/+0x118` remain unowned; no stock
vector is writable.

`helpers.uma_zcreate` now has a proven eight-input 10.60 entry and typed
ctor/dtor/init/fini signatures. An owned zone still requires
`helpers.uma_zdestroy`: identify its exact kernel entry and prototype and
prove all outstanding items, per-CPU caches and callbacks have retired before
zone destruction. `helpers.vmspace_alloc` and `helpers.vm_map_init` are not
independently callable blank-object constructors: `research/B2_vm.md:11`
instead gives the owned-zone, embedded `pmap_pinit`, map/ref initialization and
matched `vmspace_free` recipe. `helpers.private_vm_map_init_destroy` requires
that complete adapter and lock/ref teardown; a fork-copy or exec-on-another
process cannot be substituted.

`helpers.thread_reap_barrier` needs a bounded native stack/object retirement
witness *after* the thread-dtor callback at `0xb88520`, not only a callback
event. `helpers.owned_thread_lifecycle` and
`helpers.bounded_worker_stop_join` require a matched enter/exit/cancel/join
handshake before freeing test-owned worker state. `helpers.runtime_owned_process_504`
also needs a non-callback worker identity and lifetime witness; no private
`p_sysent` CHILD fork is permitted in the meantime.

`helpers.owned_sibling_detach_trigger` remains unproven: the native `+0xe8`
callback is dispatched only on a losing sibling under true SINGLE_EXIT mode
(proc phase `0x80000`, mode bit `0x400`, not the leader). Ordinary user
pthread exit/`kern_thr_exit` does not call it. An isolated owned
two-sibling process needs a legal process-private vector swap, exact
proc-mutex and thread-suspend handoff, and bounded reaper retirement; do
not run `thread_single` on the user's syscall-504 process or hand-call
the callback.

`helpers.owned_thread_signal_delivery` needs an independent live user
sibling, not a sender self-signal: block SIGUSR1, record the sibling's typed
`thr_self` TID, register its own `td` through syscall 504, signal that `td`
under target proc lock `+0x148`, observe bounded user `sigtimedwait`, and
restore the mask and join/retire the sibling. The target `tdsignal` producer
at `0x5877a0` and per-thread pending queue `td+0xa0` are already proven;
the outstanding proof is the user/loader-owned recipient lifetime.

`helpers.taskqueue_dispatch` needs target enqueue/drain entry ABIs and an owned
queue callback lifetime; callout proof does not prove taskqueue. The already
bound `module_register_init` load callback cannot balance an installed module:
`helpers.module_register_init_unregister` still needs a real deregister/
rollback ABI, ownership token and callback drain.

`helpers.m_get`/`helpers.m_extadd` are unproven as *standalone function names*.
The proven mbuf-zone/UMA allocation and guarded
`mbuf_external_init(owned_buffer, 256, mbuf)` adapter can construct a distinct
owned fixture: check M_EXT is unset before attachment, preserve ownership of
the external buffer, and release through final `m_freem`. In particular
size 16 is a target panic path. `helpers.kern_unlinkat` requires a native
kernel-path entry and full prototype, not a user-pointer syscall wrapper;
`helpers.vnode.v_bufobj`, `helpers.bufobj.bo_dirty.bv_cnt` and
`helpers.bufobj.bo_numoutput` require producer/consumer offsets, widths and
locking in the target image before asserting a fsync buffer-state predicate.
