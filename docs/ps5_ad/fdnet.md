# PS5 adapters, package `fdnet` (fget, files, sockets, socket upcalls)

Files: `core/target/ps5/ps5_ad_fdnet.{h,c}`, `tests/ps5_ad_fdnet_host.{c,py}`. Test: `python3 tests/ps5_ad_fdnet_host.py` (builds with `gcc -O1 -std=gnu11 -Wall -Wextra -Werror`, runs the model, repeats the run under AddressSanitizer + UBSan, builds the adapter with the
blob's freestanding flags and requires `lkl_printf` and `ps5_cfi_thunk` (the upcall route's thunk) to be its only undefined symbols, cross-checks the header's raw offsets against this document and, read-only, against `~/ps5_kernel/kernel_1060.bin`, then runs the mutation set).
Nothing here has run on the console.

Notation: `dis A-B` = `build/ps5core-work/kdis.py A B` over `~/ps5_kernel/kernel_1060.bin` (raw image offsets, relative to the TEXT base, KNOWN_FACTS 55); `R:G Qn` = `~/ps5_kernel/research/G_sockfile.md`;
`RA §8` = `docs/PS5_RESEARCH_ANSWERS.md` section 8; `plan 4.2` = `docs/PS5_PORT_PLAN.md` 4.2; "proven" = read from instructions in this session; **[INFERENCE]** = stated as such. Every raw entry begins with a function prologue in the image
(`55 48 89 e5` or the leaf bodies of `0x5324c0`, `0x530ac0`, `0x534cc0`): `ps5_ad_fdnet_host.py` checks that when the image is readable.

## Result

| Import | State | Sony entry (raw) |
|---|---|---|
| `fget` | **adapted** | `0x749750(td, fd, out, mode)`; the reference is released with the already-bound `fdrop` `0x749240(fp, td)` |
| `kern_openat` | **adapted** (7th argument supplied) | `0x8fc610(td, dirfd, path, pathseg, flags, mode, 0)` |
| `kern_fsync` | **adapted** (documented) | `0x9009c0(td, fd, full)` |
| `kern_socket` | **adapted** | `0x5557f0(td, args*)` |
| `kern_listen` | **adapted** | `0x5566f0(td, args*)` |
| `kern_accept` | **adapted** | `0x5567c0(td, fd, &name, &namelen, flags, &fp)` |
| `kern_shutdown` | **adapted** | lookup `0x5556b0`, `soshutdown` `0x5324c0`, `fdrop` (not the `(td,args*)` body: ENOTCONN is kept) |
| `kern_setsockopt` / `kern_getsockopt` | **adapted** | lookup `0x5556b0` + option engines `0x532790` / `0x533780` with a kernel-segment option record |
| `kern_sendit` | **adapted** | lookup `0x5556b0` + `sosend` `0x530ac0` with a kernel uio (the tail of the Sony `0x557b00` rebuilt) |
| `sosend` | **adapted, fd-free** | scanned `0x530ac0(so, to, uio, top, control, flags, td)`; shares the Sony partial-result/flag cleanup with `kern_sendit`, without looking up a descriptor in the caller's process |
| `soupcall_set` / `soupcall_clear` / `solisten_upcall_set` | **adapted, routed thunk + records** (`upcall.md`) | no Sony setter: fields under the sockbuf mutex; clear `0x534cc0`; the handler travels in a record behind ONE routed CFI thunk |
| `kern_recvit` | **refused** | none (see below) |

Refusals inside the adapted imports (each: errno `78`, one `lkl_printf` ring line, nothing called): `fget` with a non-empty rights set; `kern_socket` with `SOCK_CLOEXEC`; `kern_setsockopt`/`kern_getsockopt` with a segment other
than 0/1; `kern_sendit` with the Sony-only message flag `0x40000000` (control mbuf freed) or a segment other than 0/1 (`EINVAL`, control freed); upcall setters when the upcall route is not installed or the record table is full, `which` outside {1,2}, NULL `so` / handler.

## Evidence per import

### fget (plan 4.2 row `fget`; R:G Q34)
* `0x749750` is `int (td, fd, struct file **out, int mode)`. `dis 0x749750-0x749850`: `[rdx] = 0` first (`0x74975e`), table `[[td+8]+0x48]`, entry stride 0x30 (`0x749794-0x74979c`), file at entry+8, refcount CAS on `file+0x28`
  (`0x7497c0-0x7497d1`); EBADF (9) when the fd is out of range or empty (`0x749770`, `0x74986e`).
* Mode: `lea eax,[rcx-1]; cmp eax,2; jae 0x749827` then `cmp ecx,0x40000; jne 0x749840` (`0x749808-0x74982d`): mode 0 goes straight to the success store `*out = fp` (`0x749840`) with no `f_flag` test. Modes 1/2 test `f_flag & mode`
  (`0x749814`); `0x7498b0` / `0x7498d0` are the FREAD / FWRITE wrappers. A file whose `f_ops` is the bad-file table (`0x7497fb-0x749806`) is dropped and EBADF returned. Success also calls `0x7ca2f0(td, fp)` (`0x749849`), a store into `td+0x4f8`: Sony-internal, unchanged.
* Rights. The core passes NULL or the empty set built by the bound `cap_rights_init_` `0x3089c0`; its body (`dis 0x3089c0-0x308a7d`) stores `{0x0200000000000000, 0x0400000000000000}` for a zero-terminated vararg list. Rights are never consulted by the Sony lookups:
  `0x746c50` (called by `0x5556b0`, `kern_fsync` and `0x749750`'s siblings) never reads its rights argument (`dis 0x746c50-0x746cf9`: `rdx` is dead). The adapter calls `fget(td, fd, fpp, 0)` for NULL / empty rights and **refuses** any other set: it cannot be
  turned into a mode without guessing the mapping (R:G Q34 says the same: "must separately preserve/enforce any caller cap-rights semantics rather than silently discard them").
* `fdrop` `0x749240(fp, td)` (`dis 0x749240-0x74942f`): `lock xadd [fp+0x28]`, last reference -> destructor `0x746b00(fp, td)` (`0x7493f5-0x74940d`); vnode files (`f_type == 1`) first release POSIX locks (`0x74926e-0x7493e2`). The import table already binds it raw (survey one-to-one).
* Console question that would lift the rights refusal: none needed (no core caller). If a caller with real rights appears, a run would call `fget` with each of `mode` = 0/1/2 on files opened O_RDONLY/O_WRONLY and record which succeed, to prove a rights-to-mode map.

### kern_openat (plan 4.2 has no row; survey: `kern_openat binds seven raw inputs`, RA §12)
* The surveyed entry `0x8fc610` takes seven arguments (`dis 0x8fc610-0x8fc8f8`: `[rbp+0x10]` is the 7th, passed as the 4th argument of the descriptor allocator `0x748390`, `0x8fc7ee-0x8fc800`).
  Every Sony caller passes 0: the syscall bodies (`0x8fc570-0x8fc59b` open, `0x8fc5c0-0x8fc608` openat: `mov dword [rsp],0`) and the 6-argument wrapper `0x8fc5a0` (`dis 0x8fc5a0-0x8fc5b9`) that in-kernel callers use with
  `(td, 0xffffff9c /*AT_FDCWD*/, kernel path, 1 /*UIO_SYSSPACE*/, 2 /*O_RDWR*/, 0)` (`0x74961b`, `0x749658`, `0x7496c9`, `0xc87a41`; `dis 0x749600-0x7496c9`, `0xc87a20-0xc87a41`). The only caller with 7th = 1 is another syscall body (`0x8fcb50-0x8fcb7b`); not used.
  **Console-proven shape**: the interface fixture calls `0x8fc610(td, -100, "/dev/null", 1, flags, 0600, 0)` (`ps5/iface/families/function_file_vfs.h` `ps5_io_open`; ledger `10.60|kimports.kern_openat` good, batch4), which is exactly the adapter's call.
* Result: the descriptor in `td+0x408` (`0x8fca7a`), the core's `td_retval` kabi offset (1032). Flags are FreeBSD-11 values (`flags & 3`, `0x200`, `0x400`, `0x30`, `0x80` tests at `0x8fc6bb-0x8fc7e5`; FFLAGS `inc r15d` at `0x8fc77b`).
* Adapter: `0x8fc610` with the 7th argument 0 (the unadapted table binding would read a garbage 7th argument). Core callers: none in `core/`; required by INIT only.

### kern_fsync (plan 4.2 row; R:G Q34)
* `0x9009c0(td, fd, full)`: `edx` -> `r15d`, `esi` -> `r14d` (`dis 0x9009c0-0x9009e9`); syscall 95 passes `edx = 1` (`0x900be0`), syscall 658 `edx = 0` (`0x900c00`), both `jmp 0x9009c0`. The only `test r15d,r15d` (`0x900b13`) has no consumer
  (R:G Q34; the same VOP_FSYNC mode-1 request is issued for both values). Adapter: clean 0/1 and call; the caller's data-only request (`fullsync == 0`) is honoured as a full sync (stronger, never weaker).

### kern_socket / kern_listen (plan 4.2 "Sockets"; R:G Q32)
* `0x5557f0(td, args*)`: `domain = [args]`, `type = [args+8]`, `protocol = [args+0x10]` as 32-bit loads (`dis 0x55580f-0x555815`); success stores the fd at `td+0x408` (`0x555982`) after `socreate` `0x52e500` (`0x5558cf`).
  The type argument is split: `0x20000000` (SOCK_NONBLOCK) becomes `FNONBLOCK` (`0x555843-0x55584d`, `or r15d,3`) and both `0x20000000` and `0x10000000` are removed from the type passed to `socreate` (`0x5558ac-0x5558bf`: `(nb ^ 0xefffffff) & type`);
  the descriptor allocator gets flags 0 (`0x55589a: xor ecx,ecx`), so **SOCK_CLOEXEC is dropped silently**: the adapter refuses a type with `0x10000000` (the core passes `SOCK_STREAM | SOCK_NONBLOCK` only, `bridge.c:437`).
* `0x5566f0(td, args*)`: `fd = [args]`, `backlog = [args+8]` (`dis 0x556711-0x556714`), lookup `0x5556b0`, `solisten` `0x52f640(so, backlog, td)` (`0x556774`), drop, returns `solisten`'s error (EBADF 9 from the lookup).
  The adapter packs zero-extended 64-bit slots (the bodies read 32 bits).

### kern_accept (plan 4.2 "kern_accept 6 args"; R:G Q32)
* `0x5567c0(td, fd, name**, namelen*, flags, fp**)` (`dis 0x5567c0-0x5567f6`: `rdx`->`r12` name, `rcx` namelen saved at `[rbp-0x98]`, `r8d` flags at `[rbp-0x88]`, `r9` fp at `[rbp-0xa0]`).
  `flags` bit 0 = ACCEPT4_INHERIT (the accepted file inherits the listener's file flags): `test r15b,1` at `0x556c2c`; the plain `accept` syscall body passes `r8d = 1` (`0x556fb0-0x556fbe`). The FreeBSD-11 `kern_accept` is `kern_accept4(..., ACCEPT4_INHERIT, fp)`.
* `name == NULL` / `namelen == NULL` / `fp == NULL` are all supported (`0x557125-0x557146` calls `0x5567c0` with `rdx = rcx = r9 = 0`; `0x556815` tests name; `0x556e24-0x556e3d` the name-less tail). The core's call has `name = namelen = NULL` and a real `fp` (`core/net/net_nat_tcp.inc`).
* `*fp` is zeroed on failure (`0x556b71`) and carries the new file's reference on success (`0x556bae-0x556bb8`: `*fp = nfp; nfp = 0`), i.e. the caller releases it with `fdrop`; the new fd is in `td+0x408` (`0x556c8f`); an empty non-blocking queue returns 35 (R:G Q32, `0x556a83-0x556c5f`).

### kern_shutdown
* The Sony body `0x558a30(td, args*)` (`dis 0x558a30-0x558afe`): lookup `0x5556b0(td, fd, rights{0x0200004000000000,...}, &fp, 0, 0)`, `soshutdown(so, how)` `0x5324c0` (`0x558ab6`), `cmp eax,0x39; cmovne r13d,eax` (**ENOTCONN -> 0**, `0x558abb-0x558abe`), inline drop.
* The adapter reproduces lookup / `soshutdown` / drop **without** the normalisation: the 11.4 / 14.4 tiers return ENOTCONN to a current-osrel caller and `core/net/net_xlate.c:60` maps 57 to the guest's ENOTCONN. (`plan 4.2` says "(td,args*) syscall bodies"; this is a deliberate deviation, same instructions, one comparison fewer.)
  `0x5324c0(so, how)` (R:G Q32, `dis 0x5324c0-0x532556`) rejects `how > 2` with EINVAL itself.
* The lookup `0x5556b0(td, fd, rights*, &fp, u32 *flagsp, filecaps *)` (`dis 0x5556b0-0x5557e9`): `0x746c50` fd lookup (`rdi = [[td+8]+0x48]`), `f_type` must be in {2, 15, 18} (`mov edx,0x48004; bt edx,ecx`, `0x55570c-0x555714`, else ENOTSOCK 38 and the reference is dropped),
  `f_data` (`[fp]`) must be non-NULL (else EBADF 9, `0x55573c-0x555764`), and `byte [so+0x12]... [so_proto+0x12] & 8` gives `0xa3` (`0x55571e-0x555722`, `0x5557b5-0x5557d0`); on success `*fpp = fp`, `*flagsp = f_flag` when non-NULL (`0x55572b-0x555734`). Its callers
  (`0x556758`, `0x558a9d`, `0x558b9e`, `0x558cfe`, `0x557db4`, `0x556855`) all pass `r9 = 0`; `r8` is NULL or a flags out pointer. The rights record is carried, never read (`0x746c50` ignores it).

### kern_setsockopt / kern_getsockopt (plan 4.2 "option engines")
* Records (`dis 0x558b48-0x558b5d` set; `0x558ca6-0x558cbd` get): `{u32 dir (1 set / 0 get); i32 level; i32 name; [pad]; u64 val @0x10; u64 valsize @0x18; u64 td @0x20}`, 0x28 bytes.
  Set calls `0x532790(so, &sopt, td)` (`0x558bbb-0x558bbe`: `rdi = [fp]`, `rdx = td`), get calls `0x533780(so, &sopt)` (`0x558d18-0x558d1b`).
* `sopt.td`: **NULL means kernel data, a thread means user data**. Set engine: `mov rax,[r14+0x20]; test rax,rax; je` at `0x532801-0x532808`, and the copy at `0x532889-0x532b55` (`cmp [r14+0x20],0; je 0x532b44` = in-kernel copy, otherwise `copyin` `0x28e4d0` at `0x5328bb`);
  get engine: `0x5337c4-0x5337cb`, `0x533884-0x533889` (`je 0x533d44` kernel copy, else `copyout` path). The wrapper stores the *thread* there (`0x558b5d`, `0x558cbd`), which is why the unmodified syscall bodies cannot be used for kernel buffers (R:G Q32).
  The set engine's third argument (`td`) is only used for `td_ucred` (`[r12+0x140]`, `0x5330f2`, `0x533137`, `0x53355a`, `0x53359b`).
* Argument checks copied from the wrappers: set: `val == NULL && valsize != 0` -> EFAULT 14 (`0x558b2e-0x558b3a`), `(int)valsize < 0` -> EINVAL 22 (`0x558b40-0x558be4`); get: `(int)valsize < 0` -> EINVAL (`0x558c81-0x558c88`), `val == NULL` -> `valsize = 0` (`0x558c34-0x558c9b`);
  the length is written back as 32 bits and only when the engine returned 0 (`0x558d20`, `0x558d47-0x558d49`).
* Lookup and drop as for shutdown (rights `0x0200002000000000` set, `0x0200000400000000` get). The user segment (0) is the wrapper's own behaviour with the thread in the record and is supported; any other segment is refused.
* Segment constants: `UIO_SYSSPACE = 1` (kabi `UIO_SYSSPACE`, `ps5_bound_table.h`), `UIO_USERSPACE = 0` (`0x557e3e-0x557e59` hardcodes the user value).

### kern_sendit (plan 4.2 "Sockets": sosend route; R:G Q32)
* `0x557b00(td, fd, msg, flags)` is user-only: it copies `msg_name` / `msg_control` in (`0x557c8f`, `0x557bea`) and builds a uio with `segflg = 0` (`0x557e3e-0x557e59`). Its tail, rebuilt by the adapter: lookup (`0x557dbd`, rights `{0x0200000000000002}`, with a name `+0x7ffffffe` = `0x0200000080000002`, `0x557d4c-0x557d9d`),
  uio (`dis 0x557e3a-0x557ea0`): `iov = [msg+0x10]`, `iovcnt = (int)[msg+0x18]`, offset 0, `resid` = running 64-bit sum of `iov_len` (negative -> `0x557e87` -> EINVAL, control freed with `m_freem` `0x4689c0`, file dropped, `0x557eea-0x557f0a`), `segflg` (u32 `+0x20`) 0, `rw` (`+0x24`) 1, `td` (`+0x28`), size 0x30 — the kabi `uio_*` offsets of `ps5_bound_table.h`.
* `sosend` `0x530ac0(so, to, uio, top, control, flags, td)` with `td` on the stack (`dis 0x557f1b-0x557f3d`: `rdi = so`, `rsi = [msg]`, `rdx = &uio`, `rcx = 0`, `r8 = control`, `r9d = flags`, `[rsp] = td`; R:G Q32). The adapter passes the caller's segment
  (UIO_SYSSPACE for the core). That the socket write path accepts a kernel uio is the same fact the core relies on for `kern_pwritev` (soo_write -> sosend with a `UIO_SYSSPACE` uio, one-to-one imports) and the survey states for `sosend`/`soreceive` (RA §8).
* Result mapping, `dis 0x557f42-0x558056` with the jump table at `0x1589cb4` (read from the image: entries -1, 4, 35 -> `0x557f86` success; 32 -> `0x557fa7`; all others `0x558041`):
  success: `td+0x408 = len - resid` (`0x557f94-0x557f9b`); a partial transfer (resid != len) with `ERESTART`(-1)/`EINTR`(4)/`EWOULDBLOCK`(35) is success; **Sony errno 167** with a partial transfer: if `[so+0x10] & 0x800000` then `[so+0x10] |= 0x10000`, success (`0x558016-0x558039`);
  EPIPE (32), partial or not, unless `so+8 & 0x800` (SO_NOSIGPIPE) or `flags & 0x20000` (MSG_NOSIGNAL) (`0x557fae-0x557fbf`): `mtx_lock([td+8]+0x148)`, `tdsignal(td, 13)` `0x5877a0`, `mtx_unlock` (`0x557fc3-0x558003`, proc mutex word at `proc+0x148`, plan 4.2 "Signals");
  every path clears bit 7 of the byte at `so+0x12` (`and byte [so+0x12],0x7f`, `0x557f97`, `0x558052`; it is the same bit as `so+0x10 & 0x800000`, hence the order above), then drops the file (inline decrement = `fdrop` for a socket).
* Sends never wait in the page allocator. Sony's `sosend` builds its mbufs with a fixed "may sleep" (`0x530802`, `0x5301d1`), so the adapter builds the chain itself with `m_uiotombuf` (`0xa1be00`) and passes it as `top`. A datagram goes whole; a stream takes what the send buffer holds. `ps5_ki_sosend` (the fd-free import of direct guest sends) asks with `M_NOWAIT` and returns `LKL_SOSEND_NOMBUF`, nothing consumed, for the guest to retry. `kern_sendit` (the core's channels) adds `M_USE_RESERVE` and pauses 1 ms between tries: `EAGAIN` after one pause with `MSG_DONTWAIT`, else after 5000. `so+0x12` is cleared after every send. The caller owns the `so` reference.
* `control` is consumed on every path: freed by the adapter on the lookup / resid / refusal exits (the Sony body does it at `0x557dcc`, `0x557eea`), otherwise by `sosend` (the Sony tail never frees it after the call). `core/bridge/bridge.c:663` and `core/dev/*` rely on this.
* Message flags: the Sony body rejects a flag word with `0x40000000` unless all other bits lie in `0x40320080` (`0x557b28-0x557b3b`): a Sony-only flag with its own mask; the adapter refuses it (the core passes `MSG_DONTWAIT | MSG_NOSIGNAL`). Everything else goes to `sosend` untouched, as in the body.
* Not reproduced: the KTRACE hooks (`0x557e00`, `0x557ea3` call `0xb033b0`, observability only).

### kern_recvit: **refused**
* The Sony `0x5581f0(td, fd, msg)` has three parameters and builds a user-buffer uio around `soreceive` (R:G Q32); the FreeBSD-11 import forces `UIO_USERSPACE` for the iov as well (`lkl_kimports.h:231`). Nothing a kernel thread can express.
  Receive in the core already goes through the bound `soreceive` `0x532430` (one-to-one). No core caller exists (`grep kern_recvit core/`: the import table only), so the refusal costs nothing; it exists only because INIT validates the field.
* What would lift it: a caller needing `recvmsg` semantics (control data, `MSG_PEEK`); adapt then as lookup + `soreceive` `0x532430(so, &psa, &uio, NULL, &control, &flags)` with a kernel uio (`uio_rw = 0`), no console question beyond what the receive fixtures already answer.

### soupcall_set / soupcall_clear / solisten_upcall_set (plan 4.2 "Socket upcalls"; R:G Q33)
* No Sony setter (R:G Q33: only the accept-filter writer `0x53486e-0x534899` stores the callback). Geometry, all from instructions:
  receive sockbuf `so+0x88`: callback `+0x108` (`so+0x190`), argument `+0x110` (`so+0x198`), flags u16 at `+0xf0` (`so+0x178`) with `SB_UPCALL = 0x20` in the low byte, mutex lock word `+0x68` (`so+0xf0`): `dis 0x534cc0-0x534cf7`
  (clear: `qword [rdi+0x108] = 0; [rdi+0x110] = 0; and byte [rdi+0xf0],0xdf`), wake `0x9244c0-0x924577` (`r15 = [sb+0x108]`, `rsi = [sb+0x110]`, `edx = 1`, `call r15` at `0x924555`; unlock of `sb+0x68` at `0x924577`).
  **Send sockbuf `so+0x1d0`**: `0x534cc0` maps selector 2 to `so+0x1d0` (`0x534cd3`), the generic wake `0x9244c0(so, sb)` is called with `rsi = so+0x1d0` (`0x924436`, `0x487897`, `0x6aaf8b`, ...), its flags word is `so+0x2c0` (`0x924428`) and its lock word `so+0x238`
  (`0x92444c-0x924459`, `0x92446a-0x92447a`). Selectors: `SO_RCV = 1`, `SO_SND = 2` (kabi consts).
* `soupcall_set(so, which, func, arg)`: lock `sb+0x68` (`mtx_lock` `0x4eec40(word, 0, 0, 0)`: the register shape of every Sony call site, e.g. `0x534819`), claim a record, store the routed thunk as callback, the record address as argument, compiler barrier, OR `0x20` into the flag byte **last**, unlock (`0x4ef1d0`). Held across the writes
  because the wake path reads all three under that lock. The native tier's thunk (`kmod/lkl_loader/lkl_tables.c:541-575`) takes the lock itself too: the core never holds it.
* `soupcall_clear`: lock, read the argument slot and find the record armed for exactly (so, which), `0x534cc0(so, which)` (requires the held lock, it does none: `0x534cc0-0x534cf7` contains no call), release the record, unlock. Because the wake path runs the handler with the same lock held (entered with it, call at `0x924555`, released at `0x924577` / `0x924599`), once the clear returns no invocation of the old handler is in flight.
* `solisten_upcall_set(so, func, arg)`: the 11.4 form (`lkl_tables.c:592-605`): non-NULL func -> `soupcall_set(SO_RCV)`, NULL -> `soupcall_clear(SO_RCV)`. A Sony listener has no `solisten` union: its accept wake is the ordinary receive wake (`0x534ab3-0x534acc`: flags test then `0x9244c0(so, so+0x88)`).
* **CFI gate (the soupcall wedge, `ps5/iface/session2-soupcall-wedge.md`)**: the wake path checks `(r15 - (text+0x2b7670)) ror 3 <= 0xa4` before `call r15` (`dis 0x924528-0x924540`; violation `0x9245ed` -> `0x48e100` -> `ud2`). The table `[text+0x2b7670, +0xa5*8)` is `e9 rel32; cc cc cc` thunks and ends at a `ud2` (`0x2b7b98`; image bytes checked by the test).
  The core's handlers (`core/net/net_nat.c`, `core/dev/dev_usbip.c`, `core/bridge/bridge.c`) are blob functions, so the adapters do not store them: they store the thunk of ONE route (`PS5_ROUTE_UPCALL`, thunk `0x2b7b18`, landing `0x12bec0`, installed by `ps5_prepare_run` next to the Linux-vector routes; `ps5_cfi_thunk(PS5_ROUTE_UPCALL)`
  is read at every arm and must itself pass `ps5_ad_fdnet_upcall_ok`) and a record `{fn, arg, so, which, generation}` as the argument; the landing jumps to `ps5_upcall_dispatch(so, rec, waitflag)`, which calls `rec->fn(so, rec->arg, waitflag)`. Without the route the setters refuse (nothing stored, the console is not wedged).
  Lock proof, record lifecycle, the thunk's evidence, exhaustion and stale-record rules, the console step: `docs/ps5_ad/upcall.md`.
* A Sony quirk the core must know: when a handler returns 1 the wake path clears the **receive** upcall with a constant selector 1 (`0x924560: mov esi,1; call 0x534cc0`) whichever buffer fired, then calls the accept-filter transition `0x5347d0`. The core's upcalls return 0 (SU_OK); the dispatcher releases the receive record if a handler does return 1.

## What the host test models and enforces
fget mode 0 and zeroed out; accept flags 1 and fp/name pass-through; the three args records and their 32-bit slots; rights records per operation; sockopt record dir/level/name/val/valsize/td and the engine's third argument; uio fields, the chain `sosend` is handed and its send-buffer limit, the no-memory retries; control mbuf consumed exactly once
(sosend XOR m_freem); every lookup balanced by exactly one drop; non-recursive lock model: the proc mutex around `tdsignal`, the sockbuf mutex around the upcall fields (lock word addresses `so+0xf0` / `so+0x238` checked), `0x534cc0` only called with its lock held; every refusal path (calls counted, ring line count = `stats.refused`).
Upcalls (`upcall.md`): a model of the wake path (mutex held, CFI range check of the stored callback, dispatch through the routed thunk, return 1 clears the receive slot), the record table filled to its 4096 records, stale/forged/out-of-table pointers, a record reused by another socket, a release inside the dispatcher's read window, refusal without the route.
Mutation: 95 deliberate breaks of adapter and header are applied one at a time (one of them under AddressSanitizer); each must fail the test (`ps5_ad_fdnet_host.py`).
Not host-testable: store ORDER of the upcall fields (callback, argument, then flag) - a compiler barrier separates them under the lock; it needs reading the instruction stream. Real SMP interleaving of record claim/release.

## Console questions (to lift refusals or confirm the proofs)
1. kern_sendit end to end: over a loopback `AF_UNIX` pair (created with `kern_socket` + `kern_bindat`/`kern_connectat`, or any socket the fixtures own), send 5 bytes with a one-iovec `UIO_SYSSPACE` message and `MSG_NOSIGNAL`; expect rc 0, `td+0x408 == 5`, the bytes received through the bound `soreceive`. Then close the peer and send again: expect EPIPE (32) without SIGPIPE;
   without `MSG_NOSIGNAL` expect SIGPIPE queued. Confirms the kernel-segment uio contract of `sosend` (RA §8 states it, the console has not seen it).
2. Meaning of Sony errno 167 and of the `so+0x12` bit 7 / `so+0x10` bit 0x800000: observe whether any send ever returns 167 on a socketpair; unreproduced behaviour is copied from instructions only.
3. `kern_socket` with `SOCK_CLOEXEC`: `socket(AF_UNIX, SOCK_STREAM | 0x10000000)`, then read the descriptor's close-on-exec flag; the adapter refuses until it is shown to be set (or the core stops needing it).
4. Upcalls: the socketpair step of `docs/ps5_ad/upcall.md` (arm with a cookie, one byte from the peer, the handler runs once with `waitflag == 1` and `arg == cookie` under the sockbuf lock, clear, a second byte does nothing), then the same on `SO_SND` (selector 2, so+0x1d0) and on a listener (accept wake).
   Only with the routed thunk (`PS5_ROUTE_UPCALL`, installed by PREPARE): a direct function pointer is a `ud2` panic, which is why the setters refuse without the route.
5. `kern_shutdown` on an unconnected socket: expect 57 from `soshutdown` (the body would show 0).

## Integration notes for the owner (nothing here edits shared files)
* `ps5_tables.c`: call `ps5_ad_fdnet_bind(b)` then `ps5_ad_fdnet_install(imp)` before the refusal pass, and add the 14 adapter addresses to `is_adapter()` (they are not raw).   `fdrop` stays raw (`0x749240`, one-to-one). `ps5_bound_table.h` binds `kern_openat` to `0x8fc610` (the 7-argument function): it must not be used raw; the adapter calls it with the 7th argument 0.
* The adapter uses `mtx_lock` `0x4eec40` / `mtx_unlock` `0x4ef1d0` / `tdsignal` `0x5877a0` raw (Sony call shapes proven at the cited sites); if the signal package owns `tdsignal`, this package needs no change: it calls the entry the Sony sendit itself calls.
* No change needed in `core/` callers: the upcall handlers are plain blob functions; the readiness path works once the stage installed `PS5_ROUTE_UPCALL` (PREPARE in the plain payload). FINI refuses (EBUSY, `PS5_E_FINI_ROUTES`, routes kept) while `ps5_ad_fdnet_stats().upcall_live != 0`.

## Block path (P3 root disk)
The file-backed virtio-blk backend (`core/dev/dev_blk_file.c`) uses `fget` and `kern_fsync` of this package; its readiness audit, risks and console probe ladder are in `docs/ps5_p3/blk_readiness.md`, and the host test links the real `dev_blk_file.c` over a Sony-faithful model of
fget/finstall/fdrop/kern_close/kern_preadv/kern_pwritev (`tests/ps5_ad_fdnet_host.c`, `test_blk_path`). Console evidence found for this package after the first write-up: the interface fixtures already ran `fget(td, fd, &fp, 0)`, `0x8fc610` with 7th argument 0, the socket/listen/accept(flags 1)/shutdown bodies,
the option engines with a kernel option record and `sosend` with a `UIO_SYSSPACE` uio on the console (`ps5/iface/results-ledger.json`, 10.60 `good`), i.e. the shapes this package calls are console-proven; `kern_fsync`, the routed-thunk upcall setters and `kern_sendit` as composed here have no console record.
