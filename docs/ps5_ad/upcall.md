# PS5 socket upcalls: one routed CFI thunk, one record per armed sockbuf

Files: `core/target/ps5/ps5_ad_fdnet.{h,c}` (`ps5_ki_soupcall_set` / `ps5_ki_soupcall_clear` / `ps5_ki_solisten_upcall_set`, `ps5_upcall_dispatch`, the record table), `core/target/ps5/ps5_cfi_route.h` +
`ps5_cfi.{h,c}` (route `PS5_ROUTE_UPCALL`, count 7), `core/target/ps5/ps5_stage.c` (`ps5_prepare_run`, routes branch), tests `tests/ps5_ad_fdnet_host.{c,py}`, `tests/ps5_cfi_host.{c,py}`, `tests/ps5_shim_host.c`.
Nothing here has run on the console. Notation as in `fdnet.md`: `dis A-B` = `build/ps5core-work/kdis.py A B` over `~/ps5_kernel/kernel_1060.bin` (raw offsets = TEXT-relative, KNOWN_FACTS 55).

## Problem
The core hands its own functions (`br_upcall`, `net_upcall`: `core/bridge/bridge.c:465-466, 852`, `core/net/net_sock.c:251-252, 613-618`) to `soupcall_set` / `solisten_upcall_set` as `int (*)(so, void *arg, int waitflag)`.
The 10.60 wake path calls the stored function only after a CFI range check (`ps5/iface/session2-soupcall-wedge.md`); a blob function fails it and ends in `ud2`. The previous adapter therefore refused every handler that was not already a
thunk of the table, which made every bridge/guest socket readiness callback inert. Now ONE thunk of the table is routed (same mechanism as `sy_call`, `sv_trap`, ... in `ps5_cfi_route.h`) to a blob dispatcher, and the handler
travels in a record.

## The wake path, proven (`dis 0x9244c0-0x9245f7`, `dis 0x924400-0x9244bf`, `dis 0x534cc0-0x534cf7`)
`0x9244c0(so, sb)` is the one wake function; `sb` = `so+0x88` (receive) or `so+0x1d0` (send); `r14` = `sb`, `rbx` = `so`.

| Instruction(s) | Fact |
|---|---|
| `0x9244c0` contains no call to the lock entry `0x4eec40` and two calls to the unlock entry `0x4ef1d0` (`0x924577`, `0x924599`) on `r14+0x68` = `sb+0x68` | it is **entered with the sockbuf mutex held and releases it itself**. Callers: `0x924410` is entered with `so+0x238` held (it unlocks it itself on its no-wake branch, `0x92444c-0x924459`) and calls `0x9244c0(so, so+0x1d0)` at `0x924440`; its second wake takes `rbx+0x238` itself (`0x92446a-0x92447a`) before `jmp 0x9244c0` (`0x9244a1`) |
| `0x92451c mov r15,[r14+0x108]` / `0x924523 test r15,r15; je 0x92458c` | the callback is `sb+0x108`; NULL = no upcall (the flag byte is not consulted here) |
| `0x924528-0x924540` `lea rax,[rip-0x66cebf]` (= text+0x2b7670), `mov rcx,r15; sub rcx,rax; ror rcx,3; cmp rcx,0xa4; ja 0x9245ed` | CFI: the callback must be one of the 0xa5 eight-byte thunks (an unaligned or out-of-range pointer is far above 0xa4) |
| `0x9245ed-0x9245f7` `lea rdi,[rip+..]; mov rsi,r15; call 0x48e100` | violation handler (logs, `ud2` at `0x48e181`) |
| `0x924546 mov rsi,[r14+0x110]; 0x92454d mov rdi,rbx; 0x924550 mov edx,1; 0x924555 call r15` | the handler is called `(so, sb+0x110, 1)`: **waitflag = 1 (M_NOWAIT)**, argument read from memory AFTER the check |
| `0x924558 cmp eax,1; jne 0x92458c` | only a return value of exactly 1 (SU_ISCONNECTED) does more |
| `0x92455d-0x924565 mov rdi,rbx; mov esi,1; call 0x534cc0` | return 1: the wake path clears the **receive** upcall (selector constant 1, whichever buffer fired) ... |
| `0x92456a-0x924577 add r14,0x68 ... call 0x4ef1d0`, `0x92457f call 0x5347d0` | ... releases the sockbuf mutex, then runs the accept-filter transition |
| `0x92458c-0x924599 add r14,0x68 ... call 0x4ef1d0` | return != 1 (or no callback): the sockbuf mutex is released here, after the handler returned |
| `0x534cc0-0x534cf7` | clear: `cmp esi,2 / 1`, `add rdi,0x88` or `0x1d0`, `[rdi+0x108] = 0`, `[rdi+0x110] = 0`, `and byte [rdi+0xf0],0xdf`; **no call, no lock**: the caller must hold that sockbuf's mutex |

**Definition (answer to "does the callback run under the sockbuf lock?"): yes.** The mutex `sb+0x68` is held from before `0x9244c0` is entered (taken by its callers) until after the handler returned (`0x924577` / `0x924599`).
fn (`0x92451c`), argument (`0x924546`) and the call (`0x924555`) are all inside that window. `0x534cc0` needs the same mutex. So the adapters set and clear under `sb+0x68`, and a set/clear can never overlap a dispatch of
the same sockbuf: once `ps5_ki_soupcall_clear` returns, no invocation of the old record is running or can start. The handler runs with that mutex held and must not sleep, take another sleepable lock or call back into set/clear of its own
sockbuf (the core's handlers raise an interrupt and return 0, `bridge.c:199`, `net_sock.c:204`).

Producers of `sb+0x108` in the stock image: only the accept-filter transition `0x5347d0` (`0x53486e-0x534899`; R:G Q33): with `so_head = [so+0x30]` and `obj = [so_head+0x340]` it stores callback `[[obj]+0x10]` and argument `[obj+8]` and calls it at `0x5348de` under the
same table check (`0x5348c9 cmp rcx,0xa4`; `lea rdx,[rip-0x27d210]` at `0x534879` = text+0x2b7670). The accept-filter framework exists (`accept_filter_mtx`, string at `0x10db371`) but no built-in filter does (the strings `dataready`, `httpready`, `dnsready` and `accf_` do not occur in the image), and
`0x534cc0` has exactly one caller, `0x924565` (the transition's own clear at `0x5348ea-0x534900` is inline). So no stock socket user of this table exists; a KLD accept filter could add one (not in this system).

## Route and dispatcher
* `PS5_ROUTE_UPCALL` = 6, `PS5_ROUTE_COUNT` = 7. Spec `{table 0x2b7670, 0xa5 entries, thunk 0x2b7b18, landing 0x12bec0}`. The landing is rewritten to `movabs rax, ps5_upcall_dispatch; jmp rax` (same bytes, same page-table dance, same verify-first and
  restore as every other route; `ps5_cfi_remove_all` removes it newest first at FINI).
* Installed in `ps5_prepare_run` (routes branch: the plain payload only, kernel text patching) before the ctl and Linux-vector routes, so a refusal changes nothing else. `ps5_cfi_thunk(PS5_ROUTE_UPCALL)` is the single source of truth:
  the setters read it at every arm; 0 = route not installed = **refuse** (ring line, nothing stored). The app (`routes == 0`) patches no text, so its core arms nothing unless the payload routed it first.
* `ps5_upcall_dispatch(so, rec, waitflag)` is what the kernel's `call r15` reaches through the thunk. It calls `rec->fn(so, rec->arg, waitflag)` and returns its value (the core returns 0 = SU_OK).

### Records (static table, `PS5_FDNET_UPCALL_RECORDS` = 16,384 × 32 bytes = 512 KiB BSS)

Worst case of the core: host sockets 4,096 × 2, bridge 64 × 2, relay 32, and ICMP 1 = 8,353 records. The host-socket registry grows in 64-slot chunks and stops at 4,096 or at the native descriptor limit, whichever comes first. `ps5: stats: host-sockets` captures live and peak occupancy, separate counters for registry exhaustion and native `EMFILE`/`ENFILE`, and cumulative `opened` (created + accepted) and `closed` sockets: a leak is a growing `opened - closed` beyond `live`. `ps5: stats: host-files part_open= part_close= part_ref= part_unref=` does the same for the disk part files the block backend installs into the kproc table (`dev_blk_file.c`: `part_open`/`part_close` descriptors, `part_ref`/`part_unref` the BOOT `fget` references); it prints once a part was opened.
`{fn, arg, so, gen:u32, which:u32}`. `gen` = lifetime << 2 | state, state 0 free, 1 armed, 3 being released.
* **Claim**: lock-free, one compare-and-swap free -> armed, `so` still 0 (nobody can match it); **publish**: `fn`, `arg`, `which`, then a release store of `so`. Full table: `soupcall_set` unlocks, counts `upcall_full`, writes ONE ring line, stores nothing (an
  armed buffer being re-armed keeps its old arming).
* **Stored in the socket**: callback `sb+0x108` = the routed thunk, argument `sb+0x110` = the record address, then the flag `0x20` last (same order and lock as before). Re-arming a sockbuf claims a new record, points the slot at it and releases the old one.
* **Clear**: under the sockbuf mutex, read the slot's argument, `upc_owned(arg, so, which)` (inside the table, on a record boundary, armed, bound to exactly this `so` and `which`), `0x534cc0`, release that record, unlock. The release happens before the unlock.
  A second clear finds an empty slot, releases nothing (the raw clear is idempotent). Clear never needs the route (an arming made while routed is cleaned up even after the route was removed).
* **Release**: exactly one caller wins armed -> releasing (compare-and-swap), clears the fields, then publishes free with the next lifetime. A double release of one arming therefore cannot free a record that was re-armed in between.
* **Dispatch** accepts a record only if its pointer is inside the table on a record boundary (a pointer past the end or between records is rejected before any read), its state is armed, it is bound to the `so` the kernel passed, and its generation is
  unchanged after `fn`/`arg` were read. Anything else is **stale**: counted (`upcall_stale`), the handler is NOT called, the answer is 0 (SU_OK: keeps the registration, no wake-path clear). Records are never freed (static, type-stable), so even a pointer to
  a stale record is memory-safe to read. A call of the stripped `deci5_sdk_eventlog` d_read through the thunk (never happens on stock: its body is int3) would hand `(cdev, uio, ioflag)`; `uio` is not in the table: stale, 0.
* **SU_ISCONNECTED** (return 1): the wake path itself clears the receive slot afterwards (`0x924565`), so the dispatcher releases the receive record of that `so` (whichever buffer fired). The core never returns 1.
* Stats (`ps5_ad_fdnet_stats`): `upcall_live` (armed records; FINI refuses, EBUSY / `PS5_E_FINI_ROUTES`, and keeps the routes while it is non-zero: Open questions 1), `upcall_calls`, `upcall_stale`, `upcall_full`, plus the existing `refused` / `upcall_refused`.

## Thunk choice: `0x2b7b18` (landing `0x12bec0`), evidence
Constraints: inside the table `[0x2b7670, +0xa5*8)` (the wake path's check; the sysent/sv_trap/... thunks of the other routes cannot pass it), not one already routed (`0x2b5aa8 0x2b5b58 0x2b5cf0 0x2bc5c8 0x2b3ba0 0x2aea38`), not the loader's `0x2b5d20`, not the
interface module's soupcall thunk `0x2b76e8` (`ps5/iface/runtime/cfi_route.h`, so a route left by a killed module of either kind cannot collide), no stock user.
* Census (`ps5/iface/cfi_thunk_census.json`): table `soupcall_0x2b7670`, 165 entries, 20 free (landing = 32 x `cc`), 18 free and unreferenced; in use: `0x2b76e8` only. `0x2b7b18` is listed free_unreferenced.
* Image (raw bytes): thunk `e9 a3 43 e7 ff cc cc cc` = `jmp 0x12bec0` (index `0x95` of 0xa5); landing `0x12bec0-0x12bedf` is 32 x `cc`, with 16 x `cc` before and 16 x `cc` after: the interior of a stripped function body.
* My own scan, wider than the census: over the whole text (`[0, 0xcc0000)`) no 4-byte window at any alignment is a rel32/rip displacement reaching `0x2b7b18..+7` (0-4 trailing operand bytes allowed); the only displacement reaching the landing is the thunk's own `jmp`.
  Data pointers (not scanned by the census): the image is relocated for TEXT = `0xffffffff9bc50000` (the sysent table at `0xe6d120` holds `sy_call` = `base + 0x2b6df8`, ... inside the 0x2b5980 table); scanning the whole image at every byte
  alignment for `base + 0x2b7b18` finds exactly ONE absolute pointer, at image offset `0x1a5ea38`; none points into the landing.
* That one pointer: the d_read slot of a static device-switch entry. Its name pointer (`0x1a5ea18`) is the string `deci5_sdk_eventlog` (`0x1055495`); the slots are open `0x2afd18` (another table's thunk), fdopen 0, close 0, **read `0x2b7b18`**,
  write `0x2b7758` (the same entry, also a free thunk), ioctl `0x2b7f58`. d_read has the shape `int (cdev, uio, ioflag)` = `(ptr, ptr, int)`, which is why it lives in this table [INFERENCE: cdevsw layout; the name and slot order are read from the image].
  The function body is the 32 x int3: a call through this slot traps on the stock kernel, so no working stock path calls it. It is a Sony debug-event-log device, not a socket user.
* The other 16 free candidates are likewise cdev slots of Sony devices (`fpd_fb`, `ibs`, `bpf`, `deci*`, `mp1_bapm_logger`, `smcram`, `trace`, ...); `0x2b7b18` was chosen over `0x2b7758` (its d_write neighbour) arbitrarily, and over
  `bpf` / `mp1_bapm_logger` deliberately (network tap / power logger might be live).
* `PS5_ROUTE_UPCALL`'s landing `0x12bec0` is below `0x200000` like every other landing and distinct from all of them (`tests/ps5_cfi_host.c` checks pairwise distinctness and the exclusion list; `ps5_ad_fdnet_host.py` re-reads the image).

## Console step (socketpair): arm, one byte, handler once, clear, second byte does nothing
Preconditions: PREPARE ran from the plain payload (`ps5: upcall route rc=0 thunk=<text+0x2b7b18>`), the ROUTE stage test passed in an earlier boot or the same one (landing bytes read back). Memory-only accounting: the stand-in handler counts and records into static
memory, never prints (it runs under the sockbuf mutex); the stage code prints after the writes.
1. `kern_socketpair(AF_UNIX, SOCK_STREAM)` (bridgenet adapter) -> fd0, fd1. `fget` fd0 -> `fp0`, `so0 = *(void **)fp0`.
2. Arm: `soupcall_set(so0, SO_RCV = 1, handler, COOKIE)` with `COOKIE` a distinctive 64-bit value. Check in memory: `[so0+0x190]` = routed thunk, `[so0+0x198]` = an address in the record table (not `COOKIE`), `[so0+0x178] & 0x20`, stats `upcall_live == 1`.
3. Write one byte from the peer (`kern_writev`/`kern_sendit` on fd1).
4. Expect: the handler ran exactly once, with `so == so0`, `arg == COOKIE`, `waitflag == 1`, returned 0; stats `upcall_calls == 1`, `upcall_stale == 0`; the byte is receivable from fd0.
5. `soupcall_clear(so0, 1)`: `[so0+0x190] == 0`, `[so0+0x198] == 0`, flag bit clear, `upcall_live == 0`.
6. Write a second byte from the peer: the handler count stays 1, `upcall_stale` stays 0.
7. `kern_close` both, `fdrop(fp0)`. Then the same on the send buffer (selector 2: arm, drain the peer's buffer, expect one call) and on a listener (`solisten_upcall_set`, connect, expect one call).
Failure readings: a ring line `fdnet soupcall_set refused ... route is not installed` = PREPARE did not route; no handler call after step 3 with `upcall_stale > 0` = the kernel passed something that is not a record (the argument slot was changed); a hang or panic at step 3 =
the landing / thunk did not do what the host model assumes (run ROUTE and the other routes' cases first; this is the first console use of THIS thunk and of a dispatcher in the landing; the mechanism itself has a console precedent, see Open questions 3).
Cases that wedged before (`session2-soupcall-wedge.md`) were direct blob functions without a route; this step is only valid with the routed thunk.

## Host test (what it proves, what it cannot)
`tests/ps5_ad_fdnet_host.c`: the kernel side is modelled (`kernel_wake`: sockbuf mutex held, CFI range check of the slot, `ps5_upcall_dispatch(so, [sb+0x110], 1)`, return 1 clears the receive slot), the route is scripted (`ps5_cfi_thunk`).
Checked: the slot holds the routed thunk and a record (never the caller's argument), flag last, lock words `so+0xf0` / `so+0x238`, handler called with the caller's argument, `waitflag` 1 and the mutex held, send/receive/listener forms, re-arm replaces,
clear releases under the lock (live count already down at unlock), double clear, no route / thunk outside the table / invalid request refused with one ring line each and nothing stored (clear still works without the route), a full table (16,384 records armed,
one contiguous table of distinct 32-byte records) refuses the next arm with one ring line and one lock round trip, a freed record reused by another socket is never called through the old holder's pointer or a forged slot and is not released by the old
holder's clear, pointers outside/between/past the table are never called (and, under AddressSanitizer, never read), a release between the dispatcher's reads and its generation re-check (test hook `ps5_upcall_test_hook`, `PS5_HOST_TEST` only) is detected,
SU_ISCONNECTED from either buffer. `ps5_ad_fdnet_host.py` additionally builds the same run under ASan+UBSan and mutation-checks every rule (see the MUTANTS list: stale record, exhaustion, double clear, wrong argument stored, route not installed, ...).
Not host-testable: genuine SMP interleaving of claim/release (the compare-and-swap protocol is reasoned, not raced), the store order inside the sockbuf (a compiler barrier separates the stores), that `movabs rax; jmp rax` in the landing reaches the dispatcher with `rdi`,
`rsi`, `edx` intact (same bytes as the console-proven routes; `rax` is the only register the landing uses).

## Open questions
1. (Resolved) FINI refusal: `ps5_fini_main` checks `ps5_ad_fdnet_stats().upcall_live` before `ps5_cfi_remove_all`. A non-zero count returns EBUSY with `PS5_E_FINI_ROUTES`, detail `0x100 | min(live, 0xff)` (route-removal failures carry a count below 8, so the 0x100 bit tells them apart), the ring line `ps5: FINI: N socket upcalls still armed: routes kept`, nothing sealed and the routes still installed.
   Reason: removing the route restores the stock thunk, whose landing is the stripped d_read stub (int3), so a still-armed sockbuf's next wake would panic. The core clears every upcall before teardown completes, so this fires only on a core bug; a retry succeeds once the arming is cleared (`tests/ps5_shim_host.c`, `test_route_stage`).
2. The 16,384 records cover the core's worst case (8,353 arms, see Records). A full table would still refuse new arms only (the guest socket gets no readiness, one ring line each), never an older one.
3. Console precedent: the interface fixture `ps5/iface/families/function_socket.h:622-739` routes ITS thunk `0x2b76e8` straight to a module handler, stores `{thunk, state}` into a private datagram socket's receive sockbuf under the receive lock, sends one datagram, and clears with `0x534cc0(so, 1)` under that lock;
   ledger `10.60|kimports.soupcall_clear` = good (batch91, 40 checks, 2026-11-20): exactly one completed callback, `so` as expected, `nowait == 1`, callback/argument/flag zero after the clear. Not yet seen on the console: a landing that jumps to a dispatcher which then calls through a record (steps 1-7 above), and thunk `0x2b7b18` itself.
