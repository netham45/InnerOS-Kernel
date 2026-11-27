# PS5 adapters, package `bridgenet` (kern_socketpair, kern_writev, kern_readv, m_get2)

Files: `core/target/ps5/ps5_ad_bridgenet.{h,c}`, `tests/ps5_ad_bridgenet_host.{c,py}`. Test: `python3 tests/ps5_ad_bridgenet_host.py` (builds with `gcc -O1 -std=gnu11 -Wall -Wextra -Werror`, runs the model, builds the adapter with the
blob's freestanding flags and requires `lkl_printf` to be its only undefined symbol, cross-checks the header's raw offsets against this document and, read-only, against `~/ps5_kernel/kernel_1060.bin` (function starts, the
cited call sites, the sysent slots), then runs the mutation set). Nothing here has run on the console.

Notation: `dis A-B` = `build/ps5core-work/kdis.py A B` over `~/ps5_kernel/kernel_1060.bin` (raw image offsets, relative to the TEXT base, KNOWN_FACTS 55); `R:G Qn` = `~/ps5_kernel/research/G_sockfile.md`;
"proven" = read from instructions in this session; **[INFERENCE]** = stated as such. `data == text` (ps5_abi.h `struct ps5_bases`), so the socket fileops table is bound as `text + 0x1a96688`.

## Result

| Import | State | Sony entries (raw) |
|---|---|---|
| `kern_socketpair` | **adapted** (rebuilt from the body's own calls; `SOCK_CLOEXEC` honoured) | `socreate` `0x52e500`, `falloc` `0x7482b0`, `soconnect2` `0x52ffa0`, `unp_copy_peercred` `0x98e3b0`, `finit` `0x749730`, `fdclose` `0x749440`, `soclose` `0x52f6f0`, `_fdrop` `0x746b00`, `kern_ioctl` `0x514690`, `kern_close` `0x7476a0` |
| `kern_writev` | **adapted** (tail of `sys_writev` `0x513f40`) | `fget` `0x749750` mode 2, `dofilewrite` `0x514030(td, fd, fp, uio, -1, 0)`, inline drop |
| `kern_readv` | **adapted** (tail of `sys_readv` `0x513920`) | `fget` `0x749750` mode 1, `dofileread` `0x513a10(td, fd, fp, uio, -1, 0)`, inline drop |
| `m_get2` | **adapted** (identical entry, forwarded) | `0x4683d0(size, how, type, flags)` |

Refusals inside the adapted imports (errno `78`, one `lkl_printf` ring line, nothing called): `kern_socketpair` with a domain other than `AF_UNIX` (1). Plain argument faults without a kernel call: NULL `rsv` -> `EFAULT`, NULL `uio` -> `EINVAL`.
No import of this package is left refused. All four are OPTIONAL imports (`LKL_KIMPORTS_OPTIONAL`): they count in `optional_bound`, never in `st.adapted` (see integration notes).

## Evidence

### Where the Sony kernel keeps them
* sysent (`research/C1_syscall.md` Q11: table `0xe64bd0`, 677 entries, 0x30 bytes each, `sy_call` at +8, every slot a CFI thunk `e9 rel32`; read from the image): slot 120 -> `0x2b5c70: jmp 0x513920`, slot 121 -> `0x2b70d0: jmp 0x513f40`,
  slot 135 -> `0x2b71a8: jmp 0x557650`; the slot `sy_narg` is 3 / 3 / 4 (readv, writev, socketpair(domain, type, protocol, rsv)). The test re-reads this from the image.
* None of the three bodies calls a separate `kern_readv` / `kern_writev` / `kern_socketpair`: the FreeBSD-11 functions are inlined into the bodies (`dis 0x513920-0x513a01`, `0x513f40-0x514021`, `0x557650-0x5579da`). The adapters rebuild the part after the
  user-argument copy-in from exactly the entries the bodies call, in the bodies' order.

### kern_readv / kern_writev
* `sys_readv` `dis 0x513920-0x5139e5`: `0x79d4a0(iov, iovcnt, &uio)` is the iovec copy-in (`0x513951`, not needed: the core builds its kernel uio), then `fget_read(td, fd, rights, &fp)` (`0x51398b: call 0x7498b0`), then
  `rdi = td, esi = fd, rdx = fp, rcx = uio, r8 = -1, r9d = 0` and `call 0x513a10` (`0x513997-0x5139ae`), then the inline drop `lock xadd dword [fp+0x28], -1`, destructor `0x746b00(fp, td)` when the old value was 1 (`0x5139b6-0x5139d0`), then `0xc04cf0`
  frees the copied iovec array (the caller's business here). `sys_writev` `dis 0x513f40-0x513ff5` is identical with `fget_write` `0x7498d0` (`0x513fab`), `movabs rdx, 0x200000000000002` rights (never read) and `call 0x514030` (`0x513fce`).
* The FreeBSD-11 shape: `kern_readv(td, fd, auio)` = `fget_read` + `dofileread(td, fd, fp, auio, (off_t)-1, 0)` + `fdrop`. The survey's `kern_preadv` `0x513830` is the same with offset and flags 1 (`dis 0x5138a3-0x5138b5`, `ps5_compat_*.json` raw `0x513830-0x5138f5`).
* `fget_read` / `fget_write` are `mov rdx, rcx; mov ecx, 1|2; pop rbp; jmp 0x749750` (`dis 0x7498b0-0x7498bd`, `0x7498d0-0x7498dd`): the adapter calls `0x749750(td, fd, &fp, mode)` with mode 1 / 2 directly (rights are dead). `dis 0x749750-0x74987c`:
  `*out = 0` first (`0x74975e`), mode 1/2 tests `f_flag (+0x24) & mode` (`0x749808-0x749817`), failure drops the reference and returns EBADF 9 (`0x749852-0x749869`).
* Dispatchers. `0x513a10` (`dis 0x513a10-0x513b1b`): resid (`uio+0x18`) 0 returns 0 with `td+0x408 = 0` (`0x513a21`, `0x513adb-0x513b06`); else `uio_rw (+0x24) = 0`, `uio_offset (+0x10) = r8`, `uio_td (+0x28) = td` (`0x513a2f-0x513a47`); calls
  `fo_read` through `[f_ops]` after the CFI range check (`0x513a8a-0x513ab0`); error with a changed resid and error in {4 EINTR, -1 ERESTART, 0x23 EWOULDBLOCK} -> 0 (`0x513abc-0x513ad9`); stores the byte count (old resid - new resid) at `td+0x408` (`0x513ae8-0x513b06`).
  `0x514030` (`dis 0x514030-0x514281`): `uio_rw = 1`, `uio_td = td`, `uio_offset = r8` (`0x51405f-0x51406a`), `fo_write` after the CFI check (`0x51416e-0x5141a3`), same partial-transfer rule (`0x5141b4-0x5141d4`), then **for a file whose `f_type` is not 2 / 0xf / 0x12
  and error 0x20 (EPIPE)**: `mtx_lock([td+8]+0x148)`, `tdsignal(td, 13)` `0x5877a0`, `mtx_unlock` (`0x5141d7-0x514233`); the count goes to `td+0x408` (`0x514271`). The core's uio is the kabi layout (`uio_iov 0, iovcnt 8, offset 0x10, resid 0x18, segflg 0x20, rw 0x24, td 0x28`, `ps5_bound_table.h`).
* Socket write: the socket fileops slot 1 (`0x1a96690` = thunk `0x2acba0 -> 0x431640`, read from the image) is `soo_write(fp, uio, cred, flags, td)`: `sosend(so, 0, uio, 0, 0, 0, uio_td)` and on EPIPE, **unless `byte [so+9] & 8` (SO_NOSIGPIPE 0x800 of `so_options` at +8)**,
  the same lock / `tdsignal(13)` / unlock (`dis 0x431640-0x4316c9`, `0x431672`). So the core's rule "SO_NOSIGPIPE on both socketpair ends leaves nothing pending" holds, and a pipe write EPIPE queues SIGPIPE (`core/bridge/bridge.c` `sigpipe_clear`, kabi `thread_td_siglist` = 160 `0xa0`).
* KTRACE hooks of the dispatchers (`0xb033b0`, `0x79d5c0`, `0x2da30`) are the Sony body's own and run as for the syscall.
* Adapter: `uio == NULL` -> EINVAL (the dispatcher stores through it, `0x513a21`/`0x51405f`; the callers never pass NULL); lookup failure -> its errno; otherwise `fget`, dispatcher, **drop = atomic decrement and `_fdrop` `0x746b00(fp, td)` only when it was the last
  reference** (not the out-of-line `0x749240`: that function is a `closef`-style entry that also releases POSIX locks of a vnode file, `dis 0x74926e-0x7492e3`; the Sony bodies use the inline form shown above). Returns the dispatcher's result.

### kern_socketpair
* Body `0x557650(td, args)` `dis 0x557650-0x5577b3`, args `{domain @0, type @8, protocol @0x10, rsv (user pointer) @0x18}` (`0x557677-0x55767d`, `0x5579b0`). Its tail copies the two descriptors to the user pointer with `copyout` `0x28e420` (`0x5579ae`); `copyout` rejects any
  address at or above `0x800000000000` (`dis 0x28e420-0x28e455`), so a kernel array cannot be passed to the body: the adapter replaces that tail by stores into `rsv`.
* Type flags: `r14d = type & 0x20000000` (`0x5576ad`), `r12d = (r14d ^ 0xefffffff) & type` = the type without bits 28 and 29 (`0x5576b4-0x5576c5`), `r15d = r14d >> 27` = 4 when non-blocking (`0x5576c1`); the file flags passed to `finit` are `r15d | 3` (`0x55787e`).
* `socreate(domain, &so, type, protocol, [td+0x140], td)` `0x52e500` twice (`0x5576dd`, `0x557700`: `rdi = ebx domain, rsi = &so, edx = r12d, ecx = protocol, r8 = [td+0x140], r9 = td`; same call shape as `kern_socket` `0x5558cf`, R:G Q32). Failure of the first returns
  at once (`0x5576e2-0x5577b3`), of the second closes the first socket (`0x557707 -> 0x5577a1`: `soclose` `0x52f6f0`, `dis 0x52f6f0-0x52f71b`, result ignored).
* `falloc(td, &fp, &fd, flags, tag, fcaps)` `0x7482b0` twice (`0x557723`, `0x557753`: `ecx = 0 flags`, `r8d = 0xb`, `r9d = 0`): it allocates a file with the bad-file ops table (`0x748390`, `f_ops = 0x20defa0` at `0x748438-0x74843f`, the same table `fget` compares with at
  `0x7497fb-0x749806`; refcount 1), installs it (`finstall` `0x748140`, which takes the table's reference: `lock add [fp+0x28], 1` at `0x7481e6`) and returns `fp` (caller's reference) and `fd`. Tag `0xb` is what the socketpair body passes (kern_socket passes 6 at `0x555894`); it is only a file-class
  selector of the allocator (`0x748457-0x74847e`, `0x7484e3-0x7484f3`): copied, not interpreted. `fcaps` NULL.
* **CLOEXEC**: `falloc` forwards `flags` unchanged to `finstall` (`0x748300 mov ecx, ebx`), whose `(flags >> 20) & 1` is stored into the descriptor entry's flag byte at `+0x30` (`0x7481eb-0x748210`; `FIOCLEX` sets the same bit, `0x5147df-0x5147f0`, `0x514831-0x514842`). So `O_CLOEXEC`
  (`0x100000`) passed to `falloc` makes the descriptor close-on-exec. The Sony body passes 0 (`xor ecx, ecx`, `0x55771e`, `0x557751`) and thereby drops `SOCK_CLOEXEC`; the adapter passes `0x100000` when the type has `SOCK_CLOEXEC` (`0x10000000`), so the FreeBSD contract the core relies on (lkl_kimports.h) holds.
  (`kern_socket` in package fdnet could do the same: its `falloc` at `0x55589a` also gets `ecx = 0`; fdnet refuses `SOCK_CLOEXEC` instead.)
* After each falloc the file's `f_data` (`[fp+0]`) is set to the socket (`0x55774e`, `0x5577de`).
* `soconnect2(so1, so2)` `0x52ffa0` (`0x5577ed`, `0x557842`): `dis 0x52ffa0-0x52ffc6`: `usrreqs = [[so+0x28]+0x58]`, `pru_connect2 = [usrreqs+0x28]` after a CFI range check, tail jump with the same `(so1, so2)`. Type 2 (SOCK_DGRAM, `cmp r12d, 2`, `0x557834`) connects back
  `soconnect2(so2, so1)` (`0x55783a-0x557849`); any other type with `PR_CONNREQUIRED` (`test byte [[so1+0x28]+0x12], 4`, `0x557851-0x557859`) calls `unp_copy_peercred(td, so1->so_pcb, so2->so_pcb, so1->so_pcb)` `0x98e3b0` (`0x55785b-0x55786e`; body `dis 0x98e3b0-0x98e403`:
  copy the credentials of `td_ucred` into the client, the 0x58-byte peer-credential block from the third argument into the second, flag bits 1 and 4). `so_pcb` is `[so+0x18]`, `so_proto` `[so+0x28]`.
* `finit(fp, flags, type, data, ops)` `0x749730` (`dis 0x749730-0x749743`: `[fp] = data`, `[fp+0x24] = flags`, `[fp+0x20] = type (u16)`, `[fp+8] = ops`), called as `finit(fp, fflag, 0xf, [fp], socketops)` for both files (`0x557882-0x5578a7`), `socketops` = `lea rbx, [rip+0x153ee0a]` at `0x557877` = **`0x1a96688`**
  (also what `kern_socket` uses: `0x5558f3`; eleven CFI thunks, read from the image). The file type of an AF_UNIX socket is `0xf` (`0x5558fe-0x55590f`: domain 1 selects `0xf`, others 2): **the body hardcodes 0xf, so a domain other than 1 is refused**.
* Non-blocking: the body calls the file's own ioctl (`f_ops` slot 3, `0x5578d0-0x557943`) with `FIONBIO` `0x8004667e`. The adapter calls `kern_ioctl` `0x514690(td, fd, 0x8004667e, &1)` (survey-proven import) instead: `dis 0x5146e7-0x51486c` looks the descriptor up, requires `f_flag & 3`, for `FIONBIO` sets / clears `FNONBLOCK` (4) in `f_flag`
  (`0x514817-0x51482a`) and calls the same `f_ops` ioctl slot through the CFI check (`0x514873-0x51489e`): identical effect on the socket, and no copy of the CFI range check in the adapter. It runs after both `finit`s, while the caller's references are still held (the body's order).
* Cleanup (`dis 0x55775f-0x557787`, `0x5577f6-0x55782f`, `0x55778f-0x5577b1`): a falloc / connect failure after a file exists does `fdclose(td, fp, fd)` `0x749440` (`dis 0x749440-0x7494e1`: verifies `ofiles[fd] == fp`, removes the entry, drops the **table's** reference) and the inline drop of the caller's reference,
  for the second file first and then the first; then `soclose(so2)` (when it exists) and `soclose(so1)` **directly**: before `finit` the files carry the bad-file ops (no `fo_close`), so the sockets are not theirs yet. Success: both caller references are dropped (`0x557945-0x557983`),
  and the body's failed-copyout path closes both descriptors with `kern_close` `0x7476a0(td, fd)` (`0x5579c5`, `0x5579d0`); the adapter uses that same pair when `FIONBIO` fails (the files own the sockets after `finit`, so nothing else is freed).
* Result contract of lkl_kimports.h: 0 or a positive errno; `rsv` written only on success; no descriptor left behind (the model's leak check after each of the 8 failure points x 3 errnos).
* Not reproduced (none changes sockets, files or descriptors): the hook `0x483510(domain, type, protocol)` run only when `byte [curthread+0xef] & 1` (`0x557689-0x55769c`, a per-thread record), the user-access hook `0xc16230` before the copyout (`0x55799d`), and the
  per-socket accounting `kern_socket` does (`[so+0x440] = fd`, `0xc32420`, `0x555968-0x555979`: absent from the socketpair body).

### m_get2
* `0x4683d0(size, how, type, flags)` (`dis 0x4683d0-0x468497`) is FreeBSD 11's `m_get2`: `size < 0x89` (MHLEN+1) or (`size <= 0xe0` (MLEN) and `flags & 2` (M_PKTHDR) clear) -> `uma_zalloc_arg(zone_mbuf, &{flags, type}, how)` `0x47b440`; `size <= 0x800` (MCLBYTES) -> the packet zone; `<= 0x2000` -> mbuf plus a jumbo page; else NULL
  (`0x468409-0x46848e`). The Sony `sendit` calls it for its control mbuf: `edi = controllen, esi = 2 (M_WAITOK), edx = 0xe (MT_CONTROL), ecx = 0` (`0x557ba4-0x557bb6`), then stores `m_len` at `mbuf+0x18` (`0x557bbb`) and copies into `[mbuf+0x10]` (`0x557bcf`) — the kabi `mbuf_m_len` 24 / `mbuf_m_data` 16 the core uses
  in `bridge.c rights_control`, `dev_gpu_wl.c rights_control`, `dev_gpu_vtest.c`. The M_WAITOK value 2 and MT_CONTROL 14 the core passes (`FB_M_WAITOK`, `FB_MT_CONTROL`, `WL_M_WAITOK`) are the ones the Sony code uses.
* Adapter: the arguments are forwarded unchanged. The shape is identical, so this is the survey's `one_to_one` shape without a record (the plan said "no record"): the adapter keeps the offset in one place; the Loader may equally bind `kimports.m_get2` raw at `0x4683d0`.
  Size limits are the Sony's own (> 0x2000 -> NULL, handled by every core caller). The control mbuf passed to `kern_sendit` is consumed there (fdnet package), freed with `m_freem` `0x4689c0` on its refusal paths.

## What the host test models and enforces
Sockets (protocol flags byte, `so_pcb`), files (`f_data/f_ops/f_type/f_flag/f_count`, bad-file and socket ops markers), a descriptor table with the close-on-exec byte; `socreate` argument contract (type without bits 28/29, `td_ucred`), `falloc` tag `0xb` / `flags == expected` / `fcaps NULL`, `f_data` set before `finit`, `soconnect2` order and
reverse for DGRAM, `unp_copy_peercred` arguments and gate, `finit` type `0xf` / flags / ops, `FIONBIO` only on finit'd files and only with a non-zero value, `fdclose` verifies the table entry; `fget` mode 1 / 2 and zeroed out pointer, dispatcher `offset -1` / `flags 0` / the adapter never touching `uio_rw/td/offset`, a reference stolen while the dispatcher runs (the adapter's drop must then be the last and
call `_fdrop` exactly once). Every failure point of `kern_socketpair` is injected (first/second socreate, first/second falloc, connect, DGRAM reverse connect, FIONBIO on each descriptor) with three errnos and followed by a leak check (no live socket, file or table entry, `rsv` untouched, who closed each socket: directly or via its file).
Refusals: domain 2 and 0 (nothing called, one ring line each), NULL `rsv`, NULL `uio`. Mutation: 61 deliberate breaks of adapter and header, each must fail the test (`ps5_ad_bridgenet_host.py`).

## Console questions (to confirm the proofs; none is a blocker for a refusal because nothing is refused except non-AF_UNIX)
1. `kern_socketpair(AF_UNIX, SOCK_STREAM | NONBLOCK | CLOEXEC)` in the kproc: expect rc 0, two descriptors, each readable with `fcntl(F_GETFD)`-equivalent via the entry flag byte (`ofiles[fd] + 0x30` bit 0 set), `FIONBIO` state non-blocking (a `soreceive` with no data returns EWOULDBLOCK), both closable with `kern_close`; then
   write 5 bytes through `kern_writev` on one, read them back through the bound `soreceive` on the other; set `SO_NOSIGPIPE`, close one end, write again: EPIPE and no SIGPIPE bit in `td_siglist`; without `SO_NOSIGPIPE` on a socketpair end: EPIPE and bit 12 set (the core clears it).
2. `kern_writev` on a pipe whose read end is closed: EPIPE with SIGPIPE queued (expected from `0x5141e9-0x514233`); `kern_readv` on the same pipe at EOF returns 0 with resid unchanged. No core caller of `kern_readv` exists (`grep kern_readv core/`: the import table only); it is adapted from the same proven shape.
3. `m_get2(24, 2, 14, 0)`: non-NULL, `m_len` writable at `+0x18`, data pointer at `+0x10` with room for 24 bytes, then a `kern_sendit` with SCM_RIGHTS over a socketpair delivering the descriptor (this is the end-to-end fdnet question 1 with a control mbuf).
4. The skipped hook `0x483510`: only if the kproc thread has `byte [td+0xef] & 1` set; log it once (`td+0xef`) to show the kproc never takes that path. Expected 0.

## Other socket-related imports of core/bridge and core/dev (grep `KI->` / `DK(` / `ki->`)
`fdrop`, `fget`, `finstall`, `kern_close`, `kern_connectat`, `kern_ioctl`, `kern_preadv`, `kern_pwritev`, `soreceive`, `m_freem`, `cap_rights_init_`, `nanouptime`: survey one_to_one (raw, `ps5_bindings.json` proven). `kern_socket`, `kern_setsockopt`, `kern_getsockopt`, `kern_shutdown`, `kern_sendit`, `kern_fsync`, `soupcall_set`, `soupcall_clear`:
package fdnet (adapted). `shm_create`, `shm_map`, `shm_unmap`, `shm_file_info`, `kern_ftruncate`, `pmap_kextract`, `kq_op`: the shm/kqueue package (unproven in the bindings, not this package). Nothing else is needed. Note for the fdnet owner: the core's relay path calls `kern_getsockopt(SO_TYPE)` with a kernel buffer (adapted there).

## Integration notes for the owner (nothing here edits shared files except the approved hunks)
* `ps5_tables.c`: `ps5_ad_bridgenet_bind(b)` then `ps5_ad_bridgenet_install(imp)` right after the fdnet pair. All four fields are OPTIONAL imports: they are counted in `st.optional_bound` (not `st.adapted`, which stays 36; `is_adapter()` only matters for required fields), and the relay (`bridge.c op_relay_open`) and the control-mbuf paths (`rights_control`, `vt_probe_import`) become active on the PS5.
* The bridge's pipe adoption (`relay_adopt`) additionally needs `KB->thread_td_siglist` (bound, 160) — present.
