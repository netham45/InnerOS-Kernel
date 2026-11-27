# PS5 adapter package `thread1` (thread lifecycle)

Imports: `thread_alloc`, `thread_free`, `thread_link`, `kern_thr_alloc`, `thread_lock_flags_`, `thread_cow_get`.
Code: `core/target/ps5/ps5_ad_thread1.{h,c}` (`ps5_ad_thread1_bind`, `ps5_ad_thread1_install`, `ps5_ki_<import>`).
Test: `python3 tests/ps5_ad_thread1_host.py` (builds `tests/ps5_ad_thread1_host.c` against a Sony model, then kills 31 mutants of the adapter/header).
Nothing here has run on the console: the evidence is instruction reading of `~/ps5_kernel/kernel_1060.bin` (`dis A-B` = `python3 build/ps5core-work/kdis.py A B`; all
addresses are raw image offsets = TEXT-relative, KNOWN_FACTS 55; data offsets too) plus the survey files named below.

## 1. Verdict per import

| import | Sony entry (raw) | adapter behaviour | still refused |
|---|---|---|---|
| `kern_thr_alloc(p, pages, &td)` | none of its own: the allocation half of `thread_create` `0x477a30`, i.e. `0x477afe-0x477b2e`: limit check, then `thread_alloc_charged` `0xb88c20` | limit check, charged allocation, Sony's three outcomes mapped to errno, `*td` set only on success (see 2.1) | creator and target of different charge uid; either process of the special charge type; NULL arguments |
| `thread_alloc(pages)` | `0xb88bb0` | forwarded unchanged: UNcharged, `td_proc` unset, stale `td_pflags` (kthread_add convention, 2.2) | none |
| `thread_free(td)` | `0xb88b10` | forwarded when `td_proc` is set (2.3) | NULL `td`; NULL `td_proc` (the raw entry faults); owner of the special charge type unless `TDP_KTHREAD` is set |
| `thread_link(td, p)` | `0xb881d0` | forwarded unchanged (call shape identical, 2.4) | none |
| `thread_cow_get(newtd, td)` | `0xb88d50` | forwarded unchanged (identical effect, 2.5) | none |
| `thread_lock_flags_(td, opts, file, line)` | `0x4efaf0` | forwarded unchanged (identical shape, only `td` is read, 2.6) | none |

Not used on purpose: `thread_create` `0x477a30` as the route for `kern_thr_alloc` (section 4).

The survey verdict `present_different` of `thread_link`, `thread_cow_get`, `thread_lock_flags_` (`~/ps5_kernel/ps5_compat_import_symbols.json` lines 2391, 2322, 2418)
rests on the native fixture reading fields at FreeBSD-11 offsets (`td_state` 0x3b8, `td_cowgen` 0x3d0, `td_critnest` 0x434); the survey text itself says the call is
adaptable and the shape identical. The core reads those fields only through kabi offsets (`td_state` 0x400, `td_pflags` 0xec: `ps5_bound_table.h:176-198`), which are
the Sony ones. Those three are therefore forwarders. Main may bind them raw through `reviewed_raw` instead; the adapters add nothing but the single binding point and the
host test's model.

## 2. Evidence

### 2.1 `kern_thr_alloc`

* **No entry of that shape.** `thread_alloc` and `thread_alloc_charged` take ONE register argument and return the pointer; neither reads RSI/RDX (`ps5_compat_import_symbols.json:1113`
  region, `ps5/iface/ps5_bindings.json:1757-1775`, `PS5_PORT_PLAN.md:308`).
* **`thread_create` `0x477a30(td, rtp, initialize, thunk, name)` shows the sequence** (`dis 0x477a41-0x477a53` saves the five arguments; `dis 0x477afe-0x477b2e`):
  1. `mov eax,[r15+0xb40]; cmp eax,[rip+0x16266ad]; jge 0x477bee` (`0x477afe-0x477b0b`; `r15 = td_proc` of the calling thread): `p_numthreads` (+0xb40) against the
     global at `0x477b0b + 0x16266ad = 0x1a9e1b8` (`max_threads_per_proc`: RA "Limits", image 1500, 512 at runtime). At or over the limit:
     `inc dword [rip+...]` (a statistics counter, not reproduced) and `mov r13d,0x43` (`0x477bee-0x477bfa`): **EPROCLIM = 67**. The compare is signed (`jge`).
  2. `xor edi,edi; call 0xb88c20` (`0x477b11-0x477b13`): `pages` is 0 here. `cmp rax,-1; je 0x477bff` -> `r13d = 1` (**EPERM**, `0x477bff`); `test rax,rax; je` with `r13d = 0xc`
     (`0x477b25-0x477b2e`, **ENOMEM**); otherwise the thread is `r12`.
  3. (`0x477b34-0x477b6e`) `cpu_copy_thread`, bzero of `td+0xe4`, `0x2cc` bytes (= kabi `td_startzero` 228 .. `td_endzero` 944, `ps5_bound_table.h:177,194`; contains `td_pflags` +0xec), copy of
     `td+0x3b0`, `0x48` bytes; these are the core's own `range_zero/range_copy` (`core/proc/proc_thread.c:49-50`), not part of this import.
* **`0xb88c20` (`thread_alloc_charged`) `dis 0xb88c20-0xb88cd8`:** `r15 = gs:[0]` (`0xb88c2a`), `edi = [[r15+8]+0x5c4]` (`0xb88c33-0xb88c44`), `call 0x5ca470(uid, 0xa, 1, curproc)`
  (`0xb88c37-0xb88c4a`; a nonzero result returns `-1`, `0xb88c4f-0xb88c58`), `thread_reap` `0xb88a10`, zone alloc `0x47b440`, `vm_thread_new` `0x560810(td, pages)`; on its failure the
  zone item is freed and the charge is returned (`0xb88cb0-0xb88cc4`, `0x5ca900`), result NULL; on success `cpu_thread_alloc` `0xa50ae0` and `vm_domain_policy_init` `0xaa2990`.
  So the entry **bills the CURRENT process's uid word `proc+0x5c4`**.
* **`pages` unit.** `vm_thread_new` (`dis 0x560836-0x56084b`): `cmp esi,1; jg` else default `kstack_pages`; `cmp esi,0x20; cmovl` clamps to 32 (`PS5_FIRST_CORE_RUN.md:174`, Q12:
  16 KiB units). The adapter passes `pages` unchanged (the core passes 0 here, `proc_thread.c:46`; any nonzero value is read as Sony 16 KiB units, never as 4 KiB pages).
* **Why the charged allocator and not `0xb88bb0`.** `thread_free` credits `proc+0x5c4` of `td_proc` unless `td_pflags & 0x200000` (2.3). A user-style thread (no `TDP_KTHREAD`:
  `td_pflags` is in `td_startzero`, which `thread_create` zeroes, `0x477b3f-0x477b50`, and the core zeroes) is credited when it dies through the kernel's reaper. Allocating it
  uncharged would credit a charge nobody made. `thread_create` itself uses the charged entry (above).
* **Adapter ordering:** arguments; pairing (below); special type (below); limit; charged allocation; `td_pflags &= ~0x200000`; `*newtd = td`.
  The `td_pflags` clear is the one bit of Sony's zeroing (`0x477b3f-0x477b50`) the charge pairing needs: `thread_ctor` `0xb88330-0xb88516` never writes `+0xec` (it writes `+0x400`, `+0x524`,
  `+0x9c`, `+0x47c`, `+0xe0`, `+0x5a8`, `+0x5e8`), so a zone item last used by a kernel thread keeps `TDP_KTHREAD`; without the clear a failure before the core's own zeroing would skip the credit.
* **Pairing refusal (EINVAL, nothing called).** The charge goes to `gs:0->td_proc` (`0xb88c33-0xb88c44`) and the credit to `td_proc` (`0xb88b5a`, `0xb88b71`, which the core sets to `p`,
  `proc_thread.c:51`). They cancel only when both processes carry the same `proc+0x5c4` word. `proc+0x5c4` is the "charged uid": fork writes `0xffffffff` into the child
  (`dis 0xcac724-0xcac72c`), `0x5cac2f` (`mov [r14+0x5c4], ebx` under the process lock `0x148`) and `0x5cb987` assign a uid, `0x5cbab9` resets it to `-1`
  (all found with `build/ps5ad-thread1/scan_5c4_ec.txt`: every `[reg+0x5c4]` access of the text). The core's `p` is `TD_PROC(td)` of the calling thread (`proc_thread.c:36`), so the check is expected to hold; a creator that is
  not that thread, or an endpoint whose uid word changed while a thread was in flight, is refused instead of unbalancing a per-uid count.
* **Special charge type (EINVAL, nothing called).** `0x5ca470` -> `0x5ca590` (`dis 0x5ca5cd-0x5ca61c`): when `[proc+0x578] != NULL` and `[[proc+0x578]+0x60] == 0x2000100` (`0x9fe1e0: mov eax,[rdi+0x60]`)
  and the resource is 10, the charge uses a global thread counter capped at 15 and **panics (`ud2`, `0x5ca77b-0x5ca7b3`) when `[obj+0x10]` is not the expected id**; the credit
  `0x5ca9d0` has the same shape (`0x5caa58-0x5caa8d`, panic stub `0x5caab8-0x5caaf0`). Nothing proves an endpoint can never be of that type, so a creator or target of that type is refused.
  A non-NULL info object of another type takes the ordinary path (the model's `PB`).
* Resource 10 itself, ordinary path (`dis 0x5ca635-0x5ca6f3`): scans the uidinfo's limit array for id 10; no entry = success, an entry at its limit = failure (`0x10`) = `-1` to the caller = EPERM here.
  The credit clamps at 0 (`dis 0x5caa4c-0x5caa53`: `sub ; cmovae`), so a wrong credit is benign accounting, never a panic, outside the special type.

### 2.2 `thread_alloc`

`dis 0xb88bb0-0xb88c17`: `call 0xb88a10` (thread_reap), `zone = [rip+0x3059422]` (`0xb88bc6 + ... = 0x3be1fe8`, `ps5_compat_import_symbols.json` target_evidence line 2271), `0x47b440(zone, 0, 2)`,
`0x560810(td, pages)`, success: `0xa50ae0(td)`, `0xaa2990(td+0x90)`, return `td`; failure: `0x47bd50(zone, td, 0)`, return NULL. It never returns `-1`. One argument, the 16 KiB unit above. Same entry as `kthread_add`
(`dis 0x92b342`), which then sets `or byte [r15+0xee],0x20` = `td_pflags |= 0x200000` (`0x92b413`) before anything else. The returned thread is unlinked, uncharged, `td_proc` unset,
`td_pflags` stale. **No core code calls it** (`grep -rn thread_alloc core/`: only the kimports table and the INIT required list); the adapter is the faithful forward and its contract
(owner and flag before `thread_free`) is the kthread_add convention, enforced by the model.

### 2.3 `thread_free`

`dis 0xb88b10-0xb88bab`: `cpuset_rel(td+0x60)` if set, `0xa50b60` (cpu_thread_free), `0x560a10` (vm_thread_dispose) if `td+0x470 != 0`, `0xaa2aa0(td+0x90)`, `r14 = [td+8]` (`0xb88b5a`),
`r12d = [td+0xec]` (`0xb88b65`), `r15d = [r14+0x5c4]` (`0xb88b71`: **unconditional load, a NULL `td_proc` faults at address 0x5c4**), zone free (`0xb88b78`), and unless `r12d & 0x200000` (`0xb88b7d`)
`0x5ca900(uid, 0xa, 1, proc)` (the credit, `0xb88b86-0xb88b9e`). Survey: `ps5_compat_import_symbols.json:2367` ("A newly allocated ... detached object with unset NULL/stale owner cannot satisfy that
requirement"), `ps5_bindings.json:3762`, `29870-29901`.
Adapter: `td == NULL` or `td_proc == NULL` -> one ring line, nothing called (the thread is leaked; safe). Not NULL: if `TDP_KTHREAD` is clear and the owner is the special charge type, refused (the credit would reach the
panic stub above). The core never calls `thread_free` today (`grep`: only the INIT required list); its NEW_THREAD sequence sets `td_proc = p` immediately after `kern_thr_alloc`
(`proc_thread.c:51`), after which the failure credit balances. Linked threads must not be freed (the model flags it): a never-linked thread's `td+0x10/+0x18` hold stale zone contents, so the adapter cannot test it.

### 2.4 `thread_link`

`dis 0xb881d0-0xb88266`: `td_state(+0x400) = 0`, `td_proc(+8) = rsi`, `td_flags(+0xe4) = 4`, `+0x128 = 0`, `+0x4b8 = 0`, `+0x4c0 = 0`, `sigqueue_init(td+0xa0, p)` `0x582950`, `callout_init(td+0x420, 1)` `0xb92110`,
`TAILQ_INSERT_TAIL` into `p+0x10/+0x18` (`0xb88233-0xb8824d`), `inc [p+0xb40]` (`0xb88251`), `+0x528 = 0`, tail call `0xc95cb0(td)` (a process-monitor event emitted only when `[proc+0x558] & 1`,
`dis 0xc95cb0-0xc95d70`; every Sony `thread_create`/`kthread_add` thread takes the same call). Shape `(td, p)` = RDI, RSI, identical to 11. The proc lock `p+0x148` (p_mtx 0x130 + mtx_lock 0x18) is held at both Sony call
sites (`0x477c0a-0x477c2e`, `0x92b389-0x92b4ab`) and by the core (`proc_plock(p)`, `proc_thread.c:70`); the model enforces it. A refusal cannot be expressed (void) and an unlinked running thread corrupts the process list at its exit, so the adapter always forwards.

### 2.5 `thread_cow_get`

`dis 0xb88d50-0xb88d94`: `td_ucred(+0x140) = crhold(src+0x140)` (`0x2f7590`: `lock add [rdi],1; return rdi`), `td_limit(+0x148) = lim_hold(src+0x148)` (`0x4cb460`: `lock add [rdi+0xf0],1`), `td_cowgen(+0x418) = src+0x418`. Same as 11 (survey notes the
`td_cowgen` offset difference only). The core only reaches it with the creating (current) thread as `td`. Forwarded.

### 2.6 `thread_lock_flags_`

`dis 0x4efaf0-0x4efe51`: only RDI is kept (`mov r15, rdi`); RSI/EDX/ECX are overwritten before use. `lock = [td]` (td_lock), the word at `lock+0x18` is taken by `cmpxchg 4 -> gs:0` (`0x4efb7b-0x4efb8a`; unowned = 4, owner = curthread),
spinlock_enter `0xa0baf0` (`+0x480` spin count, `cli`, `0x6bd160` critical count `+0x47c`), warning at 45M and panic at 60M iterations (`0x4efbce-0x4efc41`, RA "Spin locks"). The lockstat hooks at `[..+0x48]` are called
with the mutex only (`0x4efcf2-0x4efcff`). `file`/`line` are not read, so `"lkl"`/0 from the core are harmless. The release side is the already-bound raw `mtx_unlock_spin_flags_(lockword)`: Sony's own `thread_unlock` is
`0x4ef760([td]+0x18)` (`0x477c6f-0x477c7c`), the exact lock word the core passes (`proc_td_lockword`). Forwarded.

## 3. Console questions (what would lift each refusal)

| refusal | what a console run has to observe |
|---|---|
| creator and target of different uid word | At the first NEW_THREAD of an endpoint process log `[p+0x5c4]` and `[curproc+0x5c4]` (reads of fields Sony itself reads). Expected `0xffffffff` for both (fork child, `0xcac72c`). If they differ in a normal NEW_THREAD, the core's creating thread is not the target's: then either charge/credit must be matched through the target's uid (not possible with the one-argument entry) or the allocation moved onto the target's own thread. Also log it after `endpoint_cred_set` (thread2): a `setuid`-style change of `proc+0x5c4` while threads are alive would credit another uid. |
| special charge type | Log `[p+0x578]` and, when non-NULL, `[[p+0x578]+0x60]` for the endpoint and the `lkl` kproc. NULL or another type everywhere = the refusal can never trigger and is dead code; `0x2000100` would need the global id word `[0x351fe48]` and counter `[0x351fe4c]` (`dis 0x5ca5ff-0x5ca611`, TEXT-relative) read to prove the id matches before lifting. |
| `thread_free`, NULL `td_proc` | Not liftable by observation: the entry cannot work without an owner (`0xb88b71`). The core's path sets `td_proc` right after `kern_thr_alloc`. Any new caller of `thread_alloc` must set `td_proc` and `TDP_KTHREAD` first. |
| `kern_thr_alloc` EPROCLIM | Not a refusal in the adapter's sense: console check that creating threads in one endpoint stops at the live `max_threads_per_proc` (`[0x1a9e1b8]`; survey says 512 at runtime) with errno 67 and no leak. |
| `thread_create` as a route | see 4. |

## 4. `thread_create` `0x477a30` (not used)

It cannot replace the core's sequence: (a) `initialize(newtd, thunk)` is called through a CFI range check that requires kernel text (`dis 0x477baa-0x477bc8`, `0x477d71` is the failure report; DN7 row 10,
`PS5_PORT_PLAN.md:553`); (b) it **starts the thread** before returning (`td_state = 2` `0x477d3b`, `0x6d17c0` = sched_add), so the core's `cpu_fork_kthread_handler(newtd, lkl_thread_start, ep)` (`proc_thread.c:61`)
would be applied to a running thread. What a kernel-text landing would have to be: a function of kernel text, `int f(struct thread *, void *)`, that performs `cpu_fork_kthread_handler` for the thunk argument's
`ep` and returns 0; no such function is known, so this route stays unused. Console question that would lift it: is there a kernel-text trampoline with a valid CFI landing that
tail-calls an address passed in its second argument (the loader thunk table, DN7)? Until then `kern_thr_alloc` = `thread_alloc_charged` + the core's own setup + `thread_link`, the plan's preferred route (`PS5_PORT_PLAN.md:308`).

## 5. Observations for neighbouring packages / Main (no action taken here)

* The core zeroes `td_startzero..td_endzero` and then calls `cpu_copy_thread` (`proc_thread.c:49-59`): that is `kthread_add`'s order (`0x92b39f` bzero, `0x92b400` `0xa50c70`). `thread_create` calls `0xa50c70` first (`0x477b3a`), then zeroes.
* `thread_create` also does what the core does not: `or byte [td_flags+1], 0x88` when `[p+0xb2] & 0xe` (`0x477c81-0x477c8f`), `or byte [td+0x2c1], 2` when `[p+0xb4] & 0x10`, `0xa36870(newtd, p)` (reads `[p+0x458] & 1`, builds a record
  from `p+0x3f0..0x418`; purpose not proven), `vm_domain_policy_copy(newtd+0x90, td+0x90)` `0xaa29e0`. `kthread_add` does none of the first three. The core's NEW_THREAD child is a normal user thread, so the first two (stopped/traced process
  inheritance) may matter if an endpoint is ever stopped while a thread is created; unproven either way.
* `thread_link` leaves `td_lock` (`td+0`) untouched; it is set by `sched_fork_thread` `0x6d0140(td, newtd)` (called by `thread_create` `0x477c6a` and by the core, `proc_thread.c:82`).

## 6. Test model summary (`tests/ps5_ad_thread1_host.c`)

Enforced by the Sony model (a violation counter must stay 0): charged allocator bills the current thread's process uid word; `-1` on a refused charge; stack pages clamped; recycled items carry `TDP_KTHREAD`;
`thread_free` faults without `td_proc`, flags a still-linked thread, credits `td_proc`'s uid unless `TDP_KTHREAD`, flags the special type; `thread_link` needs the proc lock word to hold the caller and links once;
`thread_cow_get` needs both source references; `thread_lock_flags_` is a non-recursive spin lock on `*td->td_lock`. Covered: install, bind arithmetic, constants independent of the header's macros, every
errno path, the limit boundaries (live read, signed), pairing and special-type refusals, argument order/forwarding of all six, the whole NEW_THREAD sequence of `proc_thread.c` over the adapters with balanced accounting, the documented
`thread_alloc` caller contract (credit without `TDP_KTHREAD` is recorded). 31 mutants (swapped arguments, dropped guards, wrong constants, wrong errno, wrong allocator) are all killed.
