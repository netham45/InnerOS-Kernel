# Lease-free Linux-kernel-overlay call audit (2026-11-21, after the R4g check_irqs_on panic)

Static audit of every kernel-overlay function the core / host threads call WITHOUT the CPU lease (rule: docs/KERNEL_LKL_KPI.md "Host-called Linux helpers and the CPU lease").  Result: 66 functions, 65 OK, 1 flagged: `lkl_cpu_lease_peek` read the per-CPU softirq mask through `local_softirq_pending()` (`__this_cpu_read`: a plain load in every shipped config because CONFIG_DEBUG_PREEMPT is off, but config-dependent); it now uses `raw_cpu_read(local_softirq_pending_ref)`, which is a plain load in every config (the SNAPSHOT bits 8..23 of lkl_snap_lease.irq_flags are unchanged).  The earlier offender `lkl_guest_clock_origin_ns` (generic cmpxchg + pr_info) is already fixed and listed as OK below.  Re-run this audit whenever a new exported kernel helper is called from a host thread.  Seven exported helpers with no core caller (`lkl_external_stuck_snapshot`, `lkl_wake_audit_kernel_snapshot`, `lkl_cpu_lease_snapshot`, `lkl_cpu_fatal_snapshot`, `lkl_cpu_lease_profile_snapshot`, `lkl_sched_profile_snapshot`, `lkl_thread_cap_snapshot`) are not classified; `lkl_external_stuck_snapshot` enters `rcu_read_lock()` after a failed lease try and must not be called from a host thread as is.


## Scope and rule

This audit starts from `kernel/arch/lkl/Makefile` exports and the kernel declarations/calls in `core/entry`, `core/proc`, `core/vec`, `core/bridge`, `core/dev`, `core/console`, and the PS5 sampler/stat paths. It applies the rule in `docs/KERNEL_LKL_KPI.md` lines 796–830: while another host thread may own the single LKL CPU lease, a host-called overlay helper may use only plain loads/stores, `READ_ONCE`/`WRITE_ONCE`, or compiler `__atomic_*`/`__sync_*` operations on plain storage. Generic UP `cmpxchg`, kernel atomic RMW, IRQ/preemption operations, per-CPU operations, Linux locks/RCU, allocation, and printk/WARN are not lease-free.

A guarded host-entry frame is not the CPU lease. The SNAPSHOT fills therefore remain lease-free unless the kernel helper explicitly obtains the lease. Conversely, ordinary external-task/syscall/file/mapping entry points that call `lkl_cpu_get()`/`external_cpu_get()` are listed separately and are not counted as executing lease-free.

## Results

**Counted direct lease-free overlay entry points: 66 — 65 OK, 1 OFFENDER.**

| Function (definition) | Called from (host context) | Lease held? Evidence | Verdict and transitive audit |
|---|---|---|---|
| `lkl_cpu_prof_configure` (`kernel/arch/lkl/kernel/cpu_irq.inc:116`) | `core/entry/boot.c:1062`, BOOT control thread before `lkl_start_kernel` | No; line 1063 identifies the next step as first kernel start | **OK** — `WRITE_ONCE`; calls only the four lease-free enable helpers below. |
| `lkl_futex_acct_enable` (`kernel/arch/lkl/kernel/ext_user/entry.c:687`) | Transitive from `lkl_cpu_prof_configure` | No | **OK** — `WRITE_ONCE` only. |
| `lkl_wq_acct_enable` (`kernel/arch/lkl/kernel/wq_acct.c:101`) | Transitive from `lkl_cpu_prof_configure` | No | **OK** — `WRITE_ONCE` only. |
| `lkl_sclat_enable` (`kernel/arch/lkl/kernel/ext_user/entry.c:678`) | Transitive from `lkl_cpu_prof_configure` | No | **OK** — `WRITE_ONCE` only. |
| `lkl_bind_prof_enable` (`kernel/arch/lkl/kernel/threads.c:174`) | Transitive from `lkl_cpu_prof_configure` | No | **OK** — `WRITE_ONCE` only. |
| `lkl_ext_user_register_projection_ops` (`kernel/arch/lkl/kernel/ext_user/mm_projection.inc:305`) | `core/mm/mm_proj.c:523`, BOOT initialization | No explicit lease | **OK** — validation and plain pointer publication only; no generic helper. |
| `lkl_ext_user_register_cputime_ops` (`kernel/arch/lkl/kernel/external_cputime.inc:28`) | `core/proc/proc_xstate.c:133`, BOOT | No explicit lease | **OK** — compiler atomic pointer store only. |
| `lkl_ext_user_register_membarrier_ops` (`kernel/arch/lkl/kernel/external_membarrier.inc:10`) | `core/proc/proc_xstate.c:198`, BOOT | No explicit lease | **OK** — compiler atomic pointer store only. |
| `lkl_ext_user_register_cpu_ops` (`kernel/arch/lkl/kernel/external_vcpu.inc:10`) | `core/proc/proc_xstate.c:192`, BOOT | No explicit lease | **OK** — compiler atomic pointer store only. |
| `lkl_ext_user_register_ldt_ops` (`kernel/arch/lkl/kernel/ext_user/ldt.c:57`) | `core/proc/proc_xstate.c:208`, BOOT | No explicit lease | **OK** — compiler compare-exchange plus `WRITE_ONCE`; no generic `cmpxchg`. |
| `lkl_ext_user_register_umh_ops` (`kernel/kernel/umh.c:156`) | `core/proc/proc_umh.c:390,414`, BOOT/HALT host thread while Linux can run | No explicit lease; definition documents this case | **OK** — compiler exchange/compare-exchange only. |
| `lkl_bridge_register_ops` (`kernel/arch/lkl/kernel/bridge.c:96`) | `core/bridge/bridge.c:1376,1517`, bridge init/fini | No explicit lease | **OK** — `WRITE_ONCE` only. |
| `lkl_tty_bridge_attach` (`kernel/arch/lkl/kernel/console.c:56`) | `core/console/console.c:350`, BOOT console setup | No explicit lease | **OK** — plain checks, `WRITE_ONCE`, plain return. The tty mutex is used only later by worker code, not this call. |
| `lkl_external_ident_enable` (`kernel/arch/lkl/kernel/external_handles.inc:1014`) | `core/vec/vec_fast.c:67,103`, BOOT/quiesce | No explicit lease | **OK** — `WRITE_ONCE` only. |
| `lkl_external_futex_fast_enable` (`kernel/arch/lkl/kernel/external_handles.inc:1050`) | `core/vec/vec_fast.c:74,104`, BOOT/quiesce | No explicit lease | **OK** — `WRITE_ONCE` only. |
| `lkl_irq_lease_check_enable` (`kernel/arch/lkl/kernel/irq.c:269`) | `core/entry/boot.c`, BOOT diagnostic knob | No explicit lease | **OK** — compiler atomic bit operation on plain `unsigned long`. |
| `lkl_sched_stale_check_enable` (`kernel/kernel/sched/core.c:4816`) | `core/entry/boot.c`, BOOT diagnostic knob | No explicit lease | **OK** — `WRITE_ONCE` only. |
| `lkl_cpu_sample_configure` (`kernel/arch/lkl/kernel/cpu_irq.inc:125`) | `core/target/ps5/ps5_prof.c:873,887`, sampler start before create / stop after join | No explicit lease | **OK** — two `WRITE_ONCE` stores. |
| `lkl_cpu_ctl_arm` (`kernel/arch/lkl/kernel/cpu_lease.inc:53`) | `core/entry/lease.c:238,240`, BOOT/teardown control thread | No explicit lease | **OK** — four `WRITE_ONCE` stores. |
| `lkl_cpu_dead_mark` (`kernel/arch/lkl/kernel/irq.c:278`) | `core/host/host_dead.c:136`, arbitrary host thread declaring DEAD | No; deliberately any context | **OK** — `WRITE_ONCE` plus compiler atomic OR on plain storage. |
| `lkl_cpu_dead_clear` (`kernel/arch/lkl/kernel/irq.c:285`) | `core/host/host_dead.c:146`, RESET | No | **OK** — compiler atomic AND plus `WRITE_ONCE`. |
| `lkl_cpu_quiesce_arm` (`kernel/arch/lkl/kernel/cpu_irq.inc:314`) | `core/host/host_dead.c:203`, DEAD/HALT waiter | No | **OK** — `WRITE_ONCE` only. |
| `lkl_cpu_quiesce_try` (`kernel/arch/lkl/kernel/cpu_irq.inc:319`) | `core/host/host_dead.c:207`, DEAD/HALT waiter | No | **OK** — `READ_ONCE`/`WRITE_ONCE` and compiler full fence only. |
| `lkl_cpu_quiesce_confirm` (`kernel/arch/lkl/kernel/cpu_irq.inc`) | HALT and host DEAD quiet confirmation | Caller has no lease; closes admission before scanning owners | **OK** — SMP uses a static try guard, then pins an open gate and trylocks the host transition mutex. Confirms no masked owner or outstanding pin; after real shutdown it uses only the static gate and shutdown latch. It never waits in a Linux lock. |
| `lkl_cpu_lease_owner` (`kernel/arch/lkl/kernel/cpu.c:213`) | `core/host/host_dead.c:227`, DEAD unwind | No | **OK** — `READ_ONCE` only. |
| `lkl_is_running` (`kernel/arch/lkl/kernel/setup.c:214`) | `core/dev/dev_virtio.c:800`, pre-start device setup | No; hot-add is rejected before IRQ allocation | **OK** — plain load only. |
| `lkl_get_free_irq` (`kernel/arch/lkl/kernel/irq.c:153`) | `core/dev/dev_virtio.c:813`, pre-start setup | No; caller first proves `lkl_is_running()==0` | **OK for the reached path** — plain table scan/store. Its `irq_set_chip_and_handler` branch is unreachable from this core caller. |
| `lkl_put_irq` (`kernel/arch/lkl/kernel/irq.c:199`) | `core/dev/dev_virtio.c:871,923`, setup unwind or post-stop teardown | No; before first slice or after teardown has stopped Linux | **OK for the reached path** — caller releases the same allocated slot with the same literal `virtio`, so only the plain store executes. The dormant mismatched-owner `WARN` path is not reached by a core call and therefore is not an offender in the audited call graph. |
| `lkl_guest_clock_origin_ns` (`kernel/arch/lkl/kernel/time.c:51`) | `core/entry/boot.c:1541`, SNAPSHOT control thread | No; called after snapshot fill outside lease acquisition | **OK** — `READ_ONCE` and compiler compare-exchange/load. `lkl_fast_time` → `lkl_tsc_time_ns` uses READ_ONCE, barriers, compiler CAS during calibration, arithmetic and host `time`; fallback is host time. Generic `ktime_get_ns` → `ktime_get` is a seqcount read of timekeeper data; the running-state call does not take the timekeeper lock or alter IRQ flags. |
| `lkl_cpu_lease_peek` (`kernel/arch/lkl/kernel/cpu_irq.inc:38`) | `core/entry/lease.c:69,156,190`, watchdog/SNAPSHOT; `core/target/ps5/ps5_prof.c:166`, sampler | **No**; watchdog and sampler are dedicated host threads and the guarded SNAPSHOT frame does not acquire the lease | **FLAGGED, FIXED** (now `raw_cpu_read`) — line 54 called `local_softirq_pending()`, a per-CPU accessor, while a different host thread can own the LKL CPU. All other operations in the function and `lkl_cpu_acct_tsc`/`lkl_tsc_cycles_to_ns` are plain/READ_ONCE/arithmetic. |
| `lkl_cpu_acct_holdhist_snapshot` (`kernel/arch/lkl/kernel/cpu_snapshots.inc:59`) | `core/entry/lease.c:173`; `core/target/ps5/ps5_lease_stats.c:135` | No; SNAPSHOT/timer stats host contexts | **OK** — `lkl_cpu_acct_copy` is a `READ_ONCE` u64 loop. |
| `lkl_ext_user_cpu_acct_snapshot` (`kernel/arch/lkl/kernel/cpu_snapshots.inc:25`) | `core/entry/snap_kernel.c:36`; `core/target/ps5/ps5_lease_stats.c:59` | No; guarded SNAPSHOT/timer stats, no lease acquire | **OK** — `READ_ONCE` u64 loop. |
| `lkl_cpu_acct_irqs_snapshot` (`kernel/arch/lkl/kernel/cpu_acct.inc:401`) | `core/entry/snap_kernel.c:60`; PS5 stats/profiler | No | **OK** — `lkl_cpu_acct_copy`, `READ_ONCE` only. |
| `lkl_ext_user_uaccess_profile_snapshot` (`kernel/arch/lkl/kernel/ext_user/uaccess.c:93`) | `core/entry/snap_kernel.c`, ext-user SNAPSHOT | No | **OK** — argument checks and `READ_ONCE` only. |
| `lkl_ext_user_lockless_profile_snapshot` (`kernel/arch/lkl/kernel/ext_user/uaccess.c:107`) | `core/entry/snap_kernel.c`, ext-user SNAPSHOT | No | **OK** — argument checks and `READ_ONCE` only. |
| `lkl_ext_user_fault_log_snapshot` (`kernel/arch/lkl/kernel/ext_user/signal.c:813`) | `core/entry/snap_kernel.c`, ext-user SNAPSHOT | No | **OK** — compiler atomic loads; it deliberately does not take the producer raw spinlock. |
| `lkl_ext_user_ldt_snapshot` (`kernel/arch/lkl/kernel/ext_user/ldt.c:78`) | `core/entry/snap_kernel.c`, ext-user SNAPSHOT | No | **OK** — `READ_ONCE` and compiler atomic loads. |
| `lkl_ext_user_entry_diag_snapshot` (`kernel/arch/lkl/kernel/ext_user/entry.c:110`) | `core/entry/snap_kernel.c`, ext-user SNAPSHOT | No | **OK** — compiler atomic loads; no diagnostic ring lock/print path. |
| `lkl_ext_user_mm_profile_snapshot` (`kernel/arch/lkl/kernel/ext_user/mm_projection.inc:267`) | `core/entry/snap_kernel.c`, ext-user SNAPSHOT | No | **OK** — `atomic_read` is a non-RMW load plus compiler atomic load; no generic atomic RMW. |
| `lkl_ext_user_uaccess_guard_rejections` (`kernel/arch/lkl/kernel/ext_user/uaccess.c:72`) | `core/entry/snap_kernel.c`, ext-user SNAPSHOT | No | **OK** — compiler atomic load only. |
| `lkl_ext_user_fault_profile_snapshot` (`kernel/arch/lkl/kernel/ext_user/mm_fault.inc:1386`) | `core/entry/snap_kernel.c`; `core/target/ps5/ps5_prof.c:478`; PS5 lease stats | No | **OK** — plain structure copy; writers are lease-serialized. |
| `lkl_ext_user_native_ready_snapshot` (`kernel/arch/lkl/kernel/ext_user/mm_fault.inc:1394`) | `core/entry/snap_kernel.c`, ext-user SNAPSHOT | No | **OK** — plain structure copy only. |
| `lkl_ext_user_inval_profile_snapshot` (`kernel/arch/lkl/kernel/ext_user/mm_projection.inc:575`) | `core/entry/snap_kernel.c`, ext-user SNAPSHOT | No | **OK** — plain structure copy only. |
| `lkl_irq_lease_check_get` (`kernel/arch/lkl/kernel/irq.c:301`) | `core/proc/proc_core.c:1755`, SNAPSHOT | No | **OK** — `READ_ONCE` only. |
| `lkl_sched_stale_new_get` (`kernel/kernel/sched/core.c:4821`) | `core/proc/proc_core.c:1763`, SNAPSHOT | No | **OK** — `READ_ONCE` only. |
| `lkl_cpu_acct_keystat_snapshot` (`kernel/arch/lkl/kernel/cpu_snapshots.inc:66`) | `core/target/ps5/ps5_prof.c:392`, profiler thread | No | **OK** — `lkl_cpu_acct_copy`, `READ_ONCE` only. |
| `lkl_cpu_acct_runs_snapshot` (`kernel/arch/lkl/kernel/cpu_snapshots.inc:52`) | `core/target/ps5/ps5_prof.c:558`, profiler thread | No | **OK** — `lkl_cpu_acct_copy`, `READ_ONCE` only. |
| `lkl_cpu_acct_idle_snapshot` (`kernel/arch/lkl/kernel/cpu_snapshots.inc:80`) | `core/target/ps5/ps5_prof.c:779`, profiler thread | No | **OK** — `lkl_cpu_acct_copy`, `READ_ONCE` only. |
| `lkl_wq_acct_snapshot` (`kernel/arch/lkl/kernel/wq_acct.c:106`) | `core/target/ps5/ps5_prof.c:617`, profiler thread | No | **OK** — `READ_ONCE` u64 loop. |
| `lkl_cpu_acct_switch_steps` (`kernel/arch/lkl/kernel/threads.c:192`) | `core/target/ps5/ps5_prof.c:657`, profiler thread | No | **OK** — `READ_ONCE` u64 loop. |
| `lkl_cpu_acct_syscall_steps` (`kernel/arch/lkl/kernel/cpu_snapshots.inc:196`) | `core/target/ps5/ps5_prof.c:671`, profiler thread | No | **OK** — `READ_ONCE` u64 loop. |
| `lkl_bind_why_snapshot` (`kernel/arch/lkl/kernel/threads.c:179`) | `core/target/ps5/ps5_prof.c:665`, profiler thread | No | **OK** — `READ_ONCE` u64 loop. |
| `lkl_futex_acct_snapshot` (`kernel/arch/lkl/kernel/ext_user/entry.c:692`) | `core/target/ps5/ps5_prof.c:501`, profiler thread | No | **OK** — `READ_ONCE` u64 loop. |
| `lkl_cpu_samples_snapshot` (`kernel/arch/lkl/kernel/cpu_irq.inc:148`) | `core/target/ps5/ps5_prof.c:209`, profiler thread | No | **OK** — `lkl_cpu_acct_copy`, `READ_ONCE` only. |
| `lkl_cpu_acct_phases_snapshot` (`kernel/arch/lkl/kernel/cpu_snapshots.inc:87`) | `core/target/ps5/ps5_prof.c:429`, profiler thread | No | **OK** — `lkl_cpu_acct_copy`, `READ_ONCE` only. |
| `lkl_cpu_acct_longholds_snapshot` (`kernel/arch/lkl/kernel/cpu_snapshots.inc:73`) | `core/target/ps5/ps5_lease_stats.c:165`, host timer stats | No | **OK** — `lkl_cpu_acct_copy`, `READ_ONCE` only. |
| `lkl_cpu_sample_request` (`kernel/arch/lkl/kernel/cpu_irq.inc:131`) | `core/target/ps5/ps5_prof.c:187`, profiler thread | No | **OK** — `READ_ONCE`, compiler `__sync_val_compare_and_swap`, `WRITE_ONCE`. The cross-boundary request is consumed explicitly in `lkl_cpu_poll_irqs` and `lkl_cpu_courtesy_due`, which call holder-only `lkl_cpu_sample_take`. |
| `lkl_cpu_sample_missed` (`kernel/arch/lkl/kernel/cpu_irq.inc:142`) | `core/target/ps5/ps5_prof.c:170`, profiler thread | No | **OK** — compiler CAS plus `WRITE_ONCE`; it explicitly withdraws the pending request. |
| `lkl_external_task_acct_stamps` (`kernel/arch/lkl/kernel/external_handles.inc:1109`) | `core/vec/vec_dispatch.c`, endpoint thread after Linux entry returns | No | **OK** — validation and plain structure copy. |
| `lkl_external_task_sclat_get` (`kernel/arch/lkl/kernel/external_handles.inc:876`) | `core/vec/vec_dispatch.c`, endpoint thread after Linux entry returns | No | **OK** — `READ_ONCE`, plain copies, `WRITE_ONCE`. |
| `lkl_external_task_note_user_ns` (`kernel/arch/lkl/kernel/external_handles.inc:908`) | `core/vec/vec_dispatch.c`, endpoint user-time accounting outside entry | No | **OK** — compiler atomic fetch-add on plain u64. |
| `lkl_external_task_fast_bind` (`kernel/arch/lkl/kernel/external_handles.inc:958`) | `core/vec/vec_fast.c`, endpoint fast-time path outside entry | No; file explicitly identifies all four fast calls as lease-free | **OK** — validation and `lkl_fast_task_quiet` are plain/READ_ONCE checks; vDSO/ns pointers use READ_ONCE; `arch_get_vdso_data` is pointer derivation only. |
| `lkl_external_task_fast_recheck` (`kernel/arch/lkl/kernel/external_handles.inc:998`) | `core/vec/vec_fast.c`, endpoint fast-time path | No | **OK** — validation and READ_ONCE-only quiet predicate. This is the explicit consuming-side policy recheck after the host clock read. |
| `lkl_external_task_fast_ident` (`kernel/arch/lkl/kernel/external_handles.inc:1019`) | `core/vec/vec_fast.c`, endpoint identity fast path | No | **OK** — READ_ONCE/WRITE_ONCE and compiler-atomic gate protocol; no Linux atomic RMW or lock. |
| `lkl_external_task_fast_futex_wake` (`kernel/arch/lkl/kernel/external_handles.inc`) | `core/vec/vec_fast.c`, bound native endpoint in an admission-pinned host frame | No | Native TLS and owner checks precede handle dereferences. Policy and accounting use explicit-task loads. The shared Linux private-key/hash path performs a full hardware barrier and count load, without a Linux lock or token. UP uses a real fence as its normal `smp_mb()` compiles away; unsupported instrumentation and fault-injection builds cannot admit the probe. |
| `lkl_ext_user_ia32_task` (`kernel/arch/lkl/kernel/ext_user/process.c:103`) | `core/proc/proc_start.c:41`; `core/proc/proc_exec.c:146`, endpoint lifecycle outside entry | No; declaration explicitly says lease-free query | **OK** — `validate_handle` uses plain loads and result uses `READ_ONCE`. |

## Offender

### `lkl_cpu_lease_peek` — `kernel/arch/lkl/kernel/cpu_irq.inc:53-54`

The watchdog (`core/entry/lease.c:69`) and PS5 sampler (`core/target/ps5/ps5_prof.c:166`) invoke this function while another host thread can hold the CPU lease. The expression at line 54 calls `local_softirq_pending()`. That is a Linux per-CPU accessor, which is outside the lease-free primitive set stated by the KPI and can consult per-CPU state from a non-owner host thread. The function is otherwise lease-safe.

Suggested minimal fix: stop sampling the softirq mask from the non-owner and leave those diagnostic bits zero:

```c
out->irq_flags = READ_ONCE(cpu.irqs_pending) ? 1u : 0u;
```

If the softirq mask is required diagnostically, add a plain holder-published mirror: update it with `WRITE_ONCE` only from lease-holder poll/IRQ-exit points, and read the mirror here with `READ_ONCE`. Do not call `local_softirq_pending()` from the host sampler.

## Caller obtains the lease inside the callee (not counted as lease-free execution)

The following core calls originate without a caller-held lease, but the exported kernel entry obtains/tries the lease before using Linux facilities. Their post-acquisition lock/RCU/allocation use is therefore not a lease-free violation:

- `lkl_trigger_irq` (`kernel/arch/lkl/kernel/irq.c:79`) → `lkl_cpu_try_run_irq`; core IRQ threads call it from bridge/console/device/net paths.
- `lkl_external_guest_census_snapshot` (`kernel/arch/lkl/kernel/external_signals.inc:119`) → `lkl_cpu_try_get_nowait`; only after success does it use task-list/RCU helpers.
- `lkl_external_count_user_tasks` → `lkl_cpu_get_borrowed`, then a read-only RCU task walk. The idle carrier needs no shared control task because this path cannot schedule.
- `lkl_external_task_get_identity` → `lkl_cpu_get_borrowed`, then a registry-spinlock membership/generation check under RCU and an RCU identity snapshot. The handle's task reference is retained until its RCU reclaim, so the reader needs no potentially final task put. The other identity/comm/exe-path entry points still acquire through `external_cpu_get`/`lkl_cpu_get` where their operations may sleep.
- `lkl_ext_user_take_lifecycle`, `lkl_ext_user_lifecycle_started`, `lkl_ext_user_detach_vmspace`, task signal/reap/notifier operations, and ordinary ext-user syscall/fault/resume/segment operations acquire the lease internally.
- `lkl_external_console_install`, external file/mapping APIs, and ordinary `lkl_syscall` paths enter through their lease-acquiring wrappers.
- `lkl_external_task_set_reap_notifier` acquires with `lkl_cpu_get` before modifying the Linux task registry.
- `lkl_ext_user_register_xstate_ops` is called between explicit `lkl_cpu_get`/`lkl_cpu_put` in `core/proc/proc_start.c:160-162`.

## Exported helpers with no core/host caller found

These symbols were present in the export list but had no call in the audited `core` tree, so there is no caller lease state to classify and they are not included in the 66-count:

- `lkl_external_stuck_snapshot` (`kernel/arch/lkl/kernel/external_signals.inc:39`)
- `lkl_wake_audit_kernel_snapshot`
- `lkl_cpu_lease_snapshot` (`kernel/arch/lkl/kernel/cpu_snapshots.inc:7`)
- `lkl_cpu_fatal_snapshot` (`kernel/arch/lkl/kernel/external_handles.inc:32`)
- `lkl_cpu_lease_profile_snapshot`
- `lkl_sched_profile_snapshot` (`kernel/arch/lkl/kernel/external_handles.inc:1118`)
- `lkl_thread_cap_snapshot` (`kernel/kernel/fork.c:170`)

`lkl_external_stuck_snapshot` deserves attention before any future core call is added: when its nonblocking lease attempt fails, its fallback later enters `rcu_read_lock()` while still lease-free. It is not reported as a current offender because no core/host callsite exists.

## Verification note

No build or test was run, as requested. This is a static call-graph and primitive audit of the current working tree.

## Addendum (2026-12-15): `lkl_wait_track_snapshot` (`kernel/arch/lkl/kernel/wait_track.c`)

Added after this audit (de05ae925). Caller: `core/entry/wakewd.c` scan thread, no lease (documented in the function's comment). It read `lkl_wt_dropped` with `atomic64_read`, which on UP is `local_irq_save/restore` of the global flag: **OFFENDER**, the cause of the `irq_work.c:245` VM-tier panic (docs/KERNEL_LKL_KPI.md "Fourth incident"). Fixed: `lkl_wt_dropped` is a plain `u64` read with `__atomic_load_n` and written (under the lease) with `__atomic_fetch_add`; the rest of the snapshot reads only the static slot table with `READ_ONCE` and `lkl_cpu_acct_tsc()` (rdtsc). **OK** after the fix.
