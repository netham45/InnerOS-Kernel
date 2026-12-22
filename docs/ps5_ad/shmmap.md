# PS5 adapters, package `shmmap` (shm_map / shm_unmap on the 10.60 kernel)

Files: `core/target/ps5/ps5_ad_shmmap.{h,c}`, `tests/ps5_ad_shmmap_host.{c,py}`. Test: `python3 tests/ps5_ad_shmmap_host.py` (builds with `gcc -O1 -std=gnu11 -Wall -Wextra -Werror`, runs the model, builds the adapter with the blob's
freestanding flags and requires `lkl_printf` to be its only undefined symbol, cross-checks the header's raw offsets against this document and, read-only, re-decodes every cited instruction of `~/ps5_kernel/kernel_1060.bin`, then runs the mutation set).
Nothing here has run on the console.

Notation: `dis A-B` = `build/ps5core-work/kdis.py A B` over `~/ps5_kernel/kernel_1060.bin` (raw image offsets, relative to the TEXT base, KNOWN_FACTS 55; `data` == `text`); "proven" = read from instructions in this session; **[INFERENCE]** = stated as such.
Background: `docs/ps5_ad/shmkq.md` "shm_map / shm_unmap (refused)" proved that the image has neither function and listed the primitives of the FreeBSD 11.0 route (`vm_map_find` into `kernel_map` + `vm_map_wire`) that are not located.

## Result: ADAPTED, by the object-page route (not the `kernel_map` route)

| Import | State | Built from |
|---|---|---|
| `shm_map(fp, size, offset, &mem)` | **adapted** | `vm_page_grab` `0xb851f0`, `pager_getpages` `0x49bcb0` (+ the pager's `haspage` / `pageunswapped` slots), `vm_page_zero_invalid` `0xb85760`, `vm_page_wire` `0xb849e0`, `kva_alloc` `0x52a8b0`, `pmap_qenter` `0x8e3da0`, `pmap_qremove` `0x8e3ed0` |
| `shm_unmap(fp, mem, size)` | **adapted** | `pmap_qremove`, `vm_page_lookup` `0xb81750`, `vm_page_unwire` `0xb84a30`, `kva_free` `0x52a910` |

Why this route: it needs NOTHING that is missing. Sony's own kernel contains both halves, instruction for instruction:
* **uiomove_object `0x818000(obj, objsize, uio)`** (called by `shm_read` `0x817900` and `shm_write` `0x817990`, `dis 0x817911-0x817956`, `0x8179a1-0x817a04`) shows how a page of a shared-memory object is obtained: object lock, `vm_page_grab`, valid check, `haspage` -> pager page-in or zero fill, unbusy, and (write path) dirty marking. The adapter repeats that sequence per 16 KiB page.
* **`vm_thread_new` `0x560900` / `vm_thread_dispose` `0x560a10`** (the kernel-stack allocator) shows how grabbed WIRED pages become a kernel window: `kva_alloc(guard + pages)`, `pmap_qremove(guard)`, `pmap_qenter(va, ma[], pages)` after the object lock is released; teardown `pmap_qremove(va, pages)`, object lock, `vm_page_lookup` + page lock + `vm_page_unwire`, `kva_free(va - guard, pages + guard)`.
The `kernel_map` route would need `kernel_map`, `vm_object_reference_locked` / `vm_object_deallocate`, `vm_map_lookup(_done)`, `vm_map_wire` with its flag values and the VMFS constants, and is no smaller (see "Alternatives").

Contract kept (lkl_kimports.h v4 comment, `core/bridge/window.c`):
* **DTYPE_SHM only**: EINVAL for another file type, a NULL `f_data`, size 0, a NULL result slot, `offset` outside `[0, shm_size)` or `offset + size > shm_size` (FreeBSD's byte-exact check, under the object lock).
* **Wired**: each page's `wire_count` is raised (`vm_page_wire`) before it is mapped and stays raised until `shm_unmap`; the page is dirtied (so the page daemon writes it out instead of dropping it after it is unwired), its swap copy released (`pageunswapped`), exactly as uiomove's write path does.
* **Shrink blocked**: `shm_kmappings` (`shmfd+0x20`) is incremented under the object lock before any page is taken and decremented under it after the last unwire; `shm_dotruncate` answers EBUSY while it is positive (`dis 0x818563`: `cmp dword [shmfd+0x20],0` under the lock of `0x818524`, `mov ebx,0x10` = EBUSY at `0x818575`).
* **Exact-entry unmap**: the adapter keeps a 4096-entry table (static bss, 32 bytes each, lock-free: claim = one compare-and-swap) of `{shmfd, kva, size, first page}`. `shm_unmap` succeeds only for exactly one entry of the same shmfd (EINVAL for a part of one, a shifted/longer range, another object's file, a non-shm file, NULL, a second unmap; nothing changes). Two windows are never adjacent (the unmapped 16 KiB guard in front of each, as `vm_thread_new` leaves), so the chain flush of `window.c` (FreeBSD merges adjacent `kernel_map` entries) never has anything to join. A full table answers ENOMEM with one ring line.
* returns an errno (0 / EINVAL 22 / ENOMEM 12 / EIO 5); `*memp` is written only on success.

Differences from FreeBSD's pair (documented, none breaks a core caller):
* **No object reference.** FreeBSD's `shm_map` takes `vm_object_reference_locked`; here the caller's `struct file` reference pins the shmfd and the shmfd owns the object, and `shm_unmap(fp, ...)` takes the file anyway. All three callers (`window.c`, `dev_gpu_scanout.c`, `dev_gpu_wl.c`) hold `fp` across the mapping and unmap before `fdrop`. A caller that dropped its file before `shm_unmap` would break FreeBSD's too (it dereferences `fp`).
* **16 KiB granule.** The object's pages are 16 KiB (`pindex = offset >> 14`, `shm_dotruncate` `0x818547-0x818552`); `offset` must be a multiple of 16 KiB (else EINVAL + one ring line: a window cannot start inside a page; every core caller maps from 0 or in 64 KiB chunks). `size` may be any byte count within `shm_size`: the window covers `ceil(size / 16 KiB)` pages and the unmap must pass the same `size`.
* The window is a `kva_alloc` extent mapped by `pmap_qenter` (read/write, NX, as every `pmap_qenter` mapping: PTE `0x8000000000000103`, `dis 0x8e3e53-0x8e3e63`), not a `kernel_map` entry.
* The mapping table holds 4096 windows (`LKL_WIN_MAX` is 8192 slots); the next `shm_map` answers ENOMEM, which `window.c` already maps to its out-of-memory answers.

## Evidence

Common shapes (proof of every constant of the adapter):

| What | Offset / value | Proof |
|---|---|---|
| `struct file` | `f_data` +0, `f_type` +0x20 (16 bit), `DTYPE_SHM` 8 | shmkq.md "shm_file_info" (`finit` `dis 0x749730-0x749742`, `cmp word [fp+0x20],8` `0x746399`, `mov edx,8` `0x818fdc`) |
| `struct shmfd` | `shm_size` +0, `shm_object` +8, `shm_kmappings` +0x20 | `dis 0x81794b` (`mov rdi,[rbx+8]` = the object passed to uiomove_object with `rsi = [rbx]` the size); `0x818ab6` (`mov [shmfd+8], obj` in `shm_alloc` `0x818a40`, the shmfd malloc'ed with M_ZERO `0x102` so the count starts 0); `0x818529` (`cmp [shmfd], len`); `0x818563` (`cmp dword [shmfd+0x20],0`) |
| `struct vm_object` | rwlock +0x18, type byte +0x9d | `dis 0x818024` (`lea r13,[rdi+0x18]`), `0x8180c0` (`call 0x7ecec0` = `rw_wlock(obj+0x18,0,0)`), `0x8180db` (`movzx eax, byte [r14+0x9d]`); unlock `0x7ed6d0` `0x818277-0x81827b` |
| pager table | `0x1aa04f0`: `type * 8` -> `struct pagerops *`; `pgo_haspage` +0x38, `pgo_pageunswapped` +0x40 | `dis 0x8180e3` (`lea rcx,[rip+0x1288406]`), the same address from `0x49bcc8` (vm_pager_get_pages), `0x8180fc` (`mov r14,[rax+0x38]`), `0x8182d8` (`mov r14,[rax+0x40]`) |
| CFI tables | haspage `0x2ac9e0`, 14 thunks; pageunswapped `0x2b8120`, 0x88a thunks | `dis 0x8180f5-0x818117` (`(f - 0x2ac9e0) ror 3 <= 0xd`), `0x8182e8-0x818303` (`(f - 0x2b8120) ror 3 <= 0x889`); the image has `ud2` before and after each table and only `e9` thunks inside (re-checked by the test). Sony continues after a failed check; the adapter REFUSES |
| `struct vm_page` (0x78 bytes per 16 KiB page) | `phys_addr` +0x30, `wire_count` +0x58, `busy_lock` +0x5c, `valid` +0x6c (all = `0xffffffff`), `dirty` +0x70 | `dis 0x81821d` (page lock stripe from `[m+0x30]`), `0xb849e0-0xb84a2c` (wire: `[m+0x58]`), `0x81815b` (`cmp dword [m+0x6c],-1`), `0x8181fb` (`lock cmpxchg [m+0x5c]`), `0x8182c2` (`mov dword [rdi+0x70], 0xffffffff`) |
| page lock | `0x3bdc640`: 256 mutexes 0x40 apart; word = `0x3bdc640 + (((u32)phys >> 15) & 0x3fc0) + 0x18`; taken with `mtx_lock` `0x4eec40(word,0,0,0)` / `0x4ef1d0` | `dis 0x81821d-0x81822d`, `0xb85312-0xb85339`, `0x560b17-0x560b2d` (the three sites resolve to the same array: the test re-derives `0x3bdc640` from each `lea [rip+..]`) |

Per call:

| Step | Sony entry | Proof |
|---|---|---|
| object lock | `rw_wlock` `0x7ecec0` / `rw_wunlock` `0x7ed6d0` `(obj+0x18, 0, 0)` | `dis 0x8180c0`, `0x818277-0x81827b` |
| take the page | `vm_page_grab` `0xb851f0(obj, pindex, 0)`: object lock held, returns the page EXCLUSIVELY BUSIED (`busy_lock` 2); sleeps on a busy page / for memory and re-locks | `dis 0x81814c` (`xor edx,edx; call 0xb851f0`), `0xb85220-0xb8526a`, `0xb853a0-0xb853b8` (flags without `0x4200` -> `cmpxchg [m+0x5c] 1->2`), new pages from `vm_page_alloc` `0xb820f0` (`0xb8526a`) arrive busied |
| missing page: zero fill | `haspage(obj, pindex, 0, 0) == 0` -> `vm_page_zero_invalid` `0xb85760(m, 1)` | `dis 0x8181b2-0x8181b7` (`call r13` with `rdi=obj, rsi=pindex, edx=ecx=0`), `0x8181e0-0x8181e8` (`mov esi,1; call 0xb85760`); `0xb85760-0xb857c0` zeroes the invalid 512-byte blocks and sets `valid = 0xffffffff` |
| paged-out page | `haspage != 0` -> `vm_pager_get_pages` `0x49bcb0(obj, &m, 1, 0, 0)`; 0 = OK | `dis 0x8181b9-0x8181ca`; the function `0x49bcb0-0x49bd2e` (pager `+0x20`, then `vm_page_zero_invalid` on any still-invalid page) |
| page-in failure | page lock, `vm_page_free` `0xb812d0(m)`, unlock, unlock object, **EIO (5)**; the adapter adds one ring line | `dis 0x818429-0x8184a0` (`mov ebx,5`) |
| dirty + swap copy | `m->dirty = 0xffffffff`, then `pgo_pageunswapped(m)` when non-NULL | `dis 0x8182c2` and `0x8182d8-0x81830f` (uiomove's write path, object lock held) |
| wire | page lock; `vm_page_wire` `0xb849e0(m)`; unlock | `dis 0xb849e0-0xb84a2f` (`wire_count++`, dequeue when it was 0); callers `0x3218df` (`0x3218c0-0x3218fe`: page lock, call, unlock), the same inline code in `vm_page_grab` `0xb85312-0xb8537b` |
| unbusy | `lock cmpxchg [m+0x5c], 1` from 2; on failure `0xb80e60(m)` (waiters) | `dis 0x8181f1-0x818207`, `0xb80e60-0xb80eb5` |
| kva window | `kva_alloc` `0x52a8b0((pages + 1) << 14)` (0 = failure, never sleeps: vmem flags `0x2001`), `pmap_qremove(base, 1)` on the guard, window = `base + 0x4000` | `dis 0x560901-0x560925` (`movsxd rdi,r15d` = (pages<<14)+0x4000; `call 0x52a8b0`; `mov esi,1; call 0x8e3ed0`; `add r13,0x4000`), `0x52a8b0-0x52a8f9` |
| map | `pmap_qenter` `0x8e3da0(va, ma[], groups16k)` (one `vm_page *` per 16 KiB group, four PTEs), at most 32 groups per call, after the object lock is dropped | `dis 0x5609a7-0x5609b3`; `0x8e3dd8` (`lea ecx,[rdx*4]`), `0x8e3e10-0x8e3e87` (4 PTEs per group); console-proven through `ps5_ki_pmap_qenter` for RAM |
| unmap | `pmap_qremove` `0x8e3ed0(va, groups16k)`; object lock; per page `vm_page_lookup` `0xb81750(obj, pindex)` + page lock + `vm_page_unwire` `0xb84a30(m, 0)` + unlock; `shm_kmappings--`; unlock; `kva_free` `0x52a910(base, (pages+1)<<14)` | `dis 0x560ac7`, `0x560b00-0x560b6a` (vm_thread_dispose; it passes queue `0xff` and frees the page, the adapter passes queue 0 and keeps it), `0x560b88-0x560ba8` |
| unwire queue | `vm_page_unwire(m, 0)`: the page goes back to the INACTIVE queue and the page daemon manages it again | `dis 0xb84a30-0xb84b17` (queue `0xff` = no queue, else enqueue at `queue << 7` of the page-queue array `0x3be0700`; queue 0 also clears flag `0x40`: `0xb84aa0-0xb84aa2`); `vm_page_deactivate` `0xb81460` = `jmp 0xb84b60(m, 0)` stores `m->queue = 0` and enqueues in the same array offset 0 (`dis 0xb84c01`, `0xb84c0b-0xb84c7d`), so 0 is the inactive queue [the same lists, same lock `+0x18`, tail `+0x28`, counter `+0x30`] |

Table of the header's raw offsets (the doc check requires each): `rw_wlock 0x7ecec0`, `rw_wunlock 0x7ed6d0`, `mtx_lock 0x4eec40`, `mtx_unlock 0x4ef1d0`, `vm_page_lookup 0xb81750`, `vm_page_grab 0xb851f0`, `vm_page_wire 0xb849e0`, `vm_page_unwire 0xb84a30`, `pmap_kextract 0x8e3450`,
`vm_page_free 0xb812d0`, `xunbusy slow path 0xb80e60`, `vm_page_zero_invalid 0xb85760`, `vm_pager_get_pages 0x49bcb0`, `kva_alloc 0x52a8b0`, `kva_free 0x52a910`, `pmap_qenter 0x8e3da0`, `pmap_qremove 0x8e3ed0`; data: `pager ops 0x1aa04f0`, `page locks 0x3bdc640`,
`haspage CFI 0x2ac9e0` (14), `pageunswapped CFI 0x2b8120` (0x88a). The test checks each function entry's first bytes (`vm_page_wire` `0xb849e0` is the one entry without a frame setup: its predecessor ends with `ret`, six direct callers).

## Refusals (the request shapes the Sony kernel cannot express; each: errno, ONE `lkl_printf` ring line, nothing mapped / wired)
* `offset` not a multiple of 16 KiB (EINVAL).
* mapping table full (ENOMEM); `kva_alloc` returned 0 (ENOMEM).
* the object's pager slot (`haspage` / `pageunswapped`) is not a member of its CFI thunk table, or the pager table has no ops for the object type (EIO).
* `vm_pager_get_pages` failed (EIO, the busied page freed as Sony's uiomove does).
* `shm_unmap` finding a wired page missing from its object (cannot happen: counted in `lost_pages`, ring line; the window is still torn down).

## What stays unproven (**[INFERENCE]** until a console run)
1. That `vm_page_grab(obj, pindex, 0)` followed by `vm_page_wire` on an exclusively busied page behaves like uiomove's `vm_page_hold` on the same page (read from the instructions of both; not run). `vm_page_grab` itself can do the wiring (`allocflags & 0x20`: `0xb85312-0xb8537e`, as `vm_thread_new` uses `0x220`), the adapter does not use that flag because a failed page-in must free an UNWIRED page (`0x818470`).
2. That Linux's accesses through `pmap_kextract(kva)` of a `pmap_qenter` window see the same bytes the FreeBSD server wrote through its own (user) mapping: same physical page, WB attribute taken from the page (`[m+0x4c]`, `0x8e3e29`); cache coherence is the hardware's.
3. Dirty tracking: a page the core wrote through the window is marked dirty at map time, never again; if FreeBSD cleans it (laundry writes it to swap) while it is wired, a later write through the window dirties nothing. **Wired pages are not laundered** (the page daemon skips `wire_count != 0` pages), so this is moot while mapped; after `shm_unmap` the page is already dirty.
4. Swap: `pageunswapped` is called with the object lock held, the page busied and valid (uiomove's order). On OBJT_DEFAULT objects (nothing paged out yet) the slot may be NULL or a no-op.
5. Memory pressure: with flags 0 `vm_page_grab` sleeps in `VM_WAIT` when no page is free; `0x8000` (`VM_ALLOC_NOWAIT`, firmware constant `ps5.const.vm_alloc_nowait`, tested at `0xb85278`) answers NULL instead. `shm_map` passes 0: its callers run on threads that may sleep. `ps5_ki_shm_map_nowait` passes `0x8000` for the chunk of a guest page fault, which runs on a thread that holds a Linux CPU: a shortage (of pages, or of kva) unmaps what was taken, logs nothing and answers 35 (`EAGAIN`), and the caller sleeps in Linux and asks again.

## Console questions (one probe lifts the remaining doubt; all read-only apart from the objects the probe creates)
1. `shm_create` + `kern_ftruncate(fd, 0x40000)` + `fget` + `shm_map(fp, 0x40000, 0, &mem)`: expect 0, `mem` 16 KiB aligned, `mem - 0x4000` unmapped (a read faults), the page lock/`wire_count` of every page 1 (`[m+0x58]`), `shm_kmappings == 1`; write a pattern, `shm_unmap(fp, mem, 0x40000)` -> 0; then `kern_ftruncate(fd, 0x4000)` -> 0 (shrink allowed again) and a second `shm_unmap` -> EINVAL; `shm_map` again over `[0x4000, +0x4000)` and check the pattern survived (the page was dirty and either stayed resident or went through swap).
2. The same with `kern_ftruncate(fd, 0x4000)` while mapped: EBUSY (16).
3. Read `*(u8*)(obj + 0x9d)`, `*(u64*)(0x1aa04f0 + type*8)` and the two slots (`+0x38`, `+0x40`) of an object just made by `shm_create` and one after the memory was pushed to swap: confirms the type byte, the table address and that both slots pass the CFI check (`ring: pager function outside its CFI table` otherwise).
4. Count `vm_stats` wired pages (`[0x2a... v_wire_count]`, `0xb84a74` decrements the per-domain counter at `+0x84`) before/after `shm_map` of 1 MiB: +64 pages.

## pmap_kextract (import `pmap_kextract(va) -> pa`, adapted as a raw PASS-THROUGH to `0x8e3450`)

`dis 0x8e3450-0x8e34fe` (a leaf: no frame setup, no calls, no locks; 200 direct callers, `ret` before it, entry bytes `8b 35 3e dd 0c 03`), re-decoded by the test:
* **DMAP branch** (`0x8e3450-0x8e348b`): `rsi = [0x39b1194]` (PML4 slot), `ecx = [0x39b1198]` (PDPT slot) (both raw DATA offsets, TEXT based, `0x8e3450 + 6 + 0x30cdd3e`, `0x8e3456 + 6 + 0x30cdd3c`); `DMAP_BASE = 0xffff800000000000 | slot_pml4 << 39 | slot_pdpt << 30`
  (`shl rcx,0x1e`, `shl rax,0x27`, `or`); `rax = va - DMAP_BASE`; if `va < DMAP_BASE` (`jb`) go to the page-table branch; if `va < 0xffff800000000000 | (slot_pml4 + 1) << 39` (`inc esi; shl rsi,0x27; cmp rsi,rdi; ja 0x8e34fe`) **return `va - DMAP_BASE`**. The base is dynamic (research/B1_pmap.md: `0x1fe`/`0` is only the fallback); the function reads it each call.
* **Kernel page-table branch** (`0x8e348d-0x8e34fa`): `ptslot = (int)[0x39afd4c]`; the recursive window `0xffff800000000000 | ptslot << 39 | ptslot << 30` indexed by `(va >> 21) & 0x7ffffff` reads the **PDE** (`0x8e34b3-0x8e34c0`).
  * PDE bit 7 set (`test dl,dl; js`): **2 MiB leaf**: `pa = (pde & 0xffffffe00000) | (va & 0x1fffff)` (`add rax,-0x1ff000` on `0xffffffffff000`, `and edi,0x1fffff`, `0x8e34e8-0x8e34f7`).
  * else: the PT page is `(pde & 0xffffffffff000) + DMAP_BASE`; the entry read is the FIRST of the 16 KiB group: byte offset `(va >> 9) & 0xfe0` = group index `((va >> 14) & 0x7f) * 32` (`0x8e34ce-0x8e34df`); **`pa = (pte & 0xffffffffff000) | (va & 0x3fff)`** (`0x8e34d0`, `0x8e34e3`).

Results for the cases the core uses:
* **(a) DMAP address**: `va - DMAP_BASE`, exactly.
* **(b) a `kva_alloc` + `pmap_qenter` address** (a 4 KiB piece of a 16 KiB leaf): `pmap_qenter` writes the four entries of a group as `pa`, `pa + 0x1000`, `pa + 0x2000`, `pa + 0x3000` (`dis 0x8e3e63-0x8e3e83`; the descriptor's `phys_addr` is 16 KiB aligned), so `(pte0 frame) | (va & 0x3fff)` is exactly the physical address of the 4 KiB piece that `va` falls in; `PHYS_TO_VM_PAGE` of any of the four returns the same descriptor (survey). The host model checks every 4 KiB piece of a mapped window against the page's `phys_addr + offset`.
* **(c) an unmapped address: NO fault check and NO validity check** (FreeBSD's `pmap_kextract` has none either: it masks the PTE it finds). Page table present and entry 0 (a page that was just `pmap_qremove`d, the guard page): returns `va & 0x3fff` (0 for a 16 KiB-aligned address, never garbage); no page table / PDE 0: the entry is read from DMAP + the group offset, i.e. low physical memory, so the answer is **garbage** (not 0, no fault: the DMAP covers low memory); an address in an unpopulated kernel PML4/PDPT slot would fault on the PDE read. The core may therefore rely on `0`/offset-only only for addresses inside a `kva_alloc` extent whose page table exists; **it must call `pmap_kextract` only for addresses it mapped itself** (as `lkl_win_page` / `lkl_win_pa` do: the slot's pages stay wired until Linux has removed its mappings). A returned 0 is NOT a reliable "not mapped" signal.
* **(d) locks / concurrency**: none taken and none required to read a mapping nobody is changing (the PDE through the recursive window, the PTE through the DMAP, no pmap lock, no `pmap_kextract` equivalent of `PMAP_LOCK`); like FreeBSD's, it is racy against a concurrent `pmap_qenter`/`pmap_qremove` of the SAME range, which the window owner serialises itself. Callable from any context (it never sleeps).

The contract equals FreeBSD's for (a) and (b), so `ps5_ki_pmap_kextract` forwards `va` and returns the result unchanged (no extra kernel calls, no ring line). `pmap_kextract 0x8e3450` is in the header's raw table.

## Alternatives (not built)
* **User mmap + mlock + pmap walk** (Ps5Mem's idea: map the shm fd into the app's VA with `kern_mmap` `0xab6130`, wire with `kern_mlock` `0xab7140` -> `vm_map_wire` `0x31beb0(map, start, end, 1)`, walk the app's pmap, `pmap_qenter` the pages): rejected. The shm fds arrive in the kproc's table asynchronously (bridge, vtest, presenter) and a kproc/kthread has no user vmspace to map into; the mapping would also depend on the lifetime of one application's vmspace. Missing facts besides: `vm_map_wire` flag values for the kernel route, an app-pmap lookup entry.
* **`vm_map_find` into `kernel_map`** (FreeBSD 11.0 `uipc_shm.c:978/1036`): `vm_map_find` `0x318140` (11 arguments, `research/B2_vm.md`), `vm_map_wire` `0x31beb0`, `vm_map_unwire` `0x31b9a0` are located; still missing: the `kernel_map` pointer (two candidates `0x3400ab0`, `0x3400ab8`), `vm_object_reference_locked` / `vm_object_deallocate`, `vm_map_lookup` / `vm_map_lookup_done` (to find the entry for the whole-entry unmap), the VMFS placement constants and the wire flag for a system mapping. One console probe reading the first call shapes of those candidates would supply them; the adapter above makes it unnecessary.
* **Core-owned page runs** (the `page_block_alloc` idea: a window whose pages the core owns, `kva_alloc` + `pmap_qenter`, a user alias via `pmap_enter`): not needed. It would change the core: `window.c` would have to import the SHM fd's bytes by copying (or ask the FreeBSD-side server to write into core pages through a user alias), `dev_gpu.c` / `dev_gpu_wl.c` would create the pool pages themselves instead of `shm_create` + `shm_map`, and the object would no longer be shareable with the compositor without a second mapping path. The object-page route keeps all three callers unchanged.

## Integration notes for the owner
* `ps5_tables.c`: `ps5_ad_shmmap_bind(b); ps5_ad_shmmap_install(imp);` right after the shmkq install installs `shm_map`, `shm_unmap` and `pmap_kextract`. All three are OPTIONAL imports: they are not in `st.adapted`; `optional_bound` rises by 3 and the shim test's `imp.shm_map == NULL` expectation becomes `!= NULL`. The gates of `window.c:256`, `dev_gpu.c:1835` and `dev_gpu_wl.c:418` additionally need `shm_file_info`, `PHYS_TO_VM_PAGE`, `shm_create`, `kern_ftruncate` (shmkq / survey) and, for the GPU device, `kq_op`, `m_freem`, `kern_socket`...
* `core/build/core.mk` (`ps5_ad_shmmap.c`) and `tests/ps5_shim_host.py` `STAGED_SOURCES` gain the source; `tests/ps5_ad_host.py` gains the package.
* `pmap_kextract(kva)` on a `pmap_qenter` window returns the physical address of the 4 KiB piece (`PHYS_TO_VM_PAGE` of any of the four returns the same 16 KiB descriptor): `ps5_ki_pmap_kextract` (this package, a pass-through to `0x8e3450`, section above).
