# GPU memory is guest memory (core side)

System RAM and GPU memory are the same memory on the PS5.  The guest is given all direct memory except the host's own minimum (compositor and display, the GPU server's heap and stacks).  Every GPU buffer (game, desktop GL, driver internals) lives in guest Linux pages that the guest hands to the GPU server; the host maps only pages it was given.  There is no fixed guest/VRAM split and no second GPU memory pool on the host: GPU memory the guest frees is free Linux memory as soon as the server proved it unmapped.

This document covers the core (`core/dev/dev_gpu*.c`, `dev_gpu_vtest.c`, `dev_gpu_virgl.inc`), which sits between the guest's virtio-gpu driver and the GPU server (gpud, vtest protocol).  The guest kernel's virtio-gpu driver owns the limits and allocation policy; gpud owns the host mapping of the pages.

## How much is GPU memory

All of it, as far as programs can spare it. Nothing is set aside for the GPU, a game or the desktop: programs and GPU buffers use the same memory, in both directions, and Linux owns it.

- A buffer is granted in the ioctl that asks for it, against the real state at that moment (`vgtt_charge`, `virtgpu_gtt_idle.h`): free memory, page cache and programs' pages that nobody used in the last seconds, the latter as far as swap has room (two thirds of those that would go to zram, which stays in memory), plus the blocks kept ready, less what was granted to others and not taken yet.
- No amount is kept for programs, the desktop or a game: a buffer is refused only when what remains is in use. For a game a page counts as unused after 6 to 9 s; for what it is told when it starts, after 3 to 6 s. Up to what a Vulkan program was told when it started, or could have had at any moment since, use does not matter: a game that is refused that mostly ends, so what others took is swapped out, recently used or not (`vgtt_owner_told`). For the desktop, OpenGL programs and the images of a Vulkan program's windows (blobs it shares) it never matters: a game that goes fullscreen needs new images while its memory is full. The compositor's screen buffers are never refused.
- What does not fit is an out-of-memory error at once, or after at most 2 s when memory freed moments ago would make it fit. A GPU buffer never invokes the OOM killer.
- Programs that grow while a game holds most of the memory are swapped. Buffers are not moved, swapped or taken away.
- A freed buffer is free Linux memory as soon as the server proved it unmapped.

The movable zone (`movablecore=` on the guest command line, computed in `core/entry/boot.c`) is three quarters of the guest's memory. It limits only the kernel's own memory, which can be neither moved nor swapped: kept out of the zone, it cannot break up the 2 MiB blocks there. GPU buffers, programs and page cache use both zones; GPU buffers take the normal zone last and only while the kernel can still grow there by 128 MiB (`vgtt_normal_spare`): without that the next kernel allocation would find nothing.

With a display, the zone starts with eleven CMA areas of one screen buffer each (`lkl_screen=WxH` from BOOT, the size of the display the compositor found: no larger buffer can be in one piece; 11 x 32 MiB at 3840x2160): ordinary movable pages use them until a buffer of exactly the display's size is made to be shown, which then is one physical piece and can go to the display without a copy. The display server (KWin: known by its authenticated file of the display node, not by any flag) always finds two swapchains of three, the old and the new one of a mode change; programs share five more, for a fullscreen OpenGL window, X11 or Wayland. The desktop's own large buffers (wallpaper, Steam) hold those five for the whole session. So a Vulkan program's fullscreen images have places of their own: while it has a window, ten pieces of 2 MiB pageblocks of the display's size, wherever nothing unmovable lies in the movable zone, get the areas' type (`MIGRATE_CMA`; no page moves for it, and programs go on using them). They are emptied when the game asks for its fullscreen swapchain, two of five images fit (the old and the new one of a change of settings), and 30 s after the last Vulkan window is gone they are ordinary memory again. Areas and places together are at most half of the zone. GPU blocks are never placed there (`PF_MEMALLOC_NOCMA`). A program's buffer whose piece is not empty within 50 ms is made of ordinary blocks and composited by the host; a buffer of the compositor or a game's fullscreen image waits up to 1 s, and areas that did not empty are tried again meanwhile (`drivers/gpu/drm/virtio/virtgpu_contig.c`).

GPU buffers are made of 2 MiB blocks. The desktop has cleared blocks ready (an eighth of the available memory, 64 to 256 MiB), games have an eighth too, at most 64 MiB; a worker refills them from free memory and page cache nobody uses, and Linux takes back what is too much for the memory there is. A buffer that finds none, not even in the games' stock, makes room itself, and one of several blocks gets help from workers (one for every two CPUs at most, for all buffers together): it empties the cheapest 2 MiB of the movable zone in place (page cache that was read once and that nobody read since the last look at the place is dropped; the rest, also what was read ahead and is still to be read, is moved, also to the normal zone; places with pages under I/O are left out), else it takes a block of the normal zone, has programs swapped out only when there is nowhere to move pages to, and fails only when nothing is left to free or no block came within 15 s (`vgtt_block_get`, `virtio_gpu_vacate`).

The drivers' own memory (command buffers, descriptor pools, the GPU server's large heap blocks) lies in pool chunks of 2 MiB the guest gives the server. The server places each new one as low as it can, asks for more before it runs out, and may keep some empty for the next allocations: a sixteenth of the available memory, 16 to 192 MiB. When the guest gets short of memory it says so and takes the empty chunks beyond that back, whichever they are. With more memory again the server may keep more once it uses those it has.

A program reads its Vulkan heaps once, when it starts. So the guest measures at that moment, when the Venus context is made, what a game could get (the same sum as above plus what the program holds already, less the thirteenth its driver takes for itself, in steps of 64 MiB, at least 256 MiB) and sends it with `LKL_SET_LIMITS`; the server reports it as the heaps. OpenGL's video memory is part of the virgl capset, which programs and the core compare, so it stays at what was free at boot. It is no limit: a game may get more later, or less when swap has no room for what others took.

## Guest <-> core: private virtio-gpu commands

Every entry is a `struct virtio_gpu_mem_entry`; addresses are multiples of 16 KiB.  None of these commands holds the core's GPU worker while the server works on it (maps pages, takes its renderer lock): guest-page blobs wait on their context's connection, `LKL_SIZE_3D` and `LKL_POOL_GIVE` on the server-global connection, `LKL_CREATE_3D_STORAGE` on the virgl anchor; only the commands that need the same connection wait behind them, in order.

| command | request | answer |
|---|---|---|
| `0x0f00 LKL_SET_LIMITS` | `game_heap_bytes`, `gl_vram_bytes` | OK_NODATA after the server took them; the first one also makes the core re-read the capsets |
| `0x0f01 LKL_SIZE_3D` | the fields of RESOURCE_CREATE_3D (`resource_id` 0) | `0x1180 LKL_RESP_SIZE {le64 bytes; le32 alignment}`; 0 bytes = use the normal create |
| `0x0f02 LKL_CREATE_3D_STORAGE` | a complete RESOURCE_CREATE_3D (hdr.ctx_id = the creating context), `nr_entries`, entries | the resource's GPU storage IS those pages |
| RESOURCE_CREATE_BLOB, HOST3D, `nr_entries > 0`, Venus context | entries follow | never MAP_BLOB: the guest maps its own pages.  The core sends the request one chunk at a time and waits for each answer without holding its worker: only that context waits while the server maps the pages |
| `0x0f03 LKL_POOL_GIVE` | `chunk_index`, `nr_entries`, entries (2 MiB per chunk) | OK_NODATA |
| `0x0f04 LKL_POOL_TAKE` | `chunk_index`, or `0xffffffff` for any empty one, and `spare`: how many empty ones the server may keep from now on | `0x1182 LKL_POOL_CHUNK` {`chunk_index`, pad} = its pages are the guest's again; OK_NODATA (any) = no more than `spare` are empty; ERR_UNSPEC = still in use, retry at the next pool event |
| `0x0f05 LKL_BACKING_NONE` | `resource_id` | OK_NODATA: no CPU backing will come for it (see BACKING hold) |
| `0x0f06 LKL_PROOFS` | - | `0x1181 LKL_RESP_PROOFS {le32 count, pad; le32 resource_ids[count <= 64]}`: resources whose pages the server proved unmapped since the last read |
| `0x0f07 LKL_CTX_CLOSING` | hdr.ctx_id | OK_NODATA: the guest's DRM file is closing; the server drops that context's devices at once (before CTX_DESTROY, which may wait for proofs), once their work has run (work that waits for a semaphore or an event only that program would have signalled is ended: vkr 0231), and still answers the fences of that work; CTX_DESTROY is answered at once and the connection closes after the last of them |

**Errors of a create that gives pages** (CREATE_3D_STORAGE, guest-page blob, POOL_GIVE):

- `ERR_OUT_OF_MEMORY`: the server did not map the pages; they stay the guest's.
- `ERR_INVALID_CONTEXT_ID` (the context's connection is gone) and `ERR_INVALID_PARAMETER` (malformed request; CREATE_3D_STORAGE without virgl): nothing was sent, the pages stay the guest's.
- `ERR_UNSPEC`: uncertain.  The server may have mapped some of the pages (an EIO answer on the final chunk, a connection lost mid-request).  The pages are counted in the record and the guest must keep them until a proof names the resource id (pool chunks: until a POOL_TAKE succeeds).

**A Vulkan buffer nobody waits for.**  The answer to a guest-page blob create with REPORT_ID (bit 31 of the blob flags) is `{le32 server id, le32 n, le32 first, le32 units}`: besides the blob's id, `n` tickets from `first` on, for blobs of `units` times 64 KiB more in all.  A ticket is the server id of one blob to come in that context, and gpud and the core keep room for it: page tables and addresses at gpud, a resource slot in the core.  The guest sends the next create with one (bit 30 of the blob flags, the ticket in the header's `fence_id`, no fence flag) and its ioctl returns as soon as the command is queued (`virtgpu_tickets.c`); the answer brings the next ticket.  A context has at most 64 tickets and 256 MiB on their way; when all are, the next create waits for the first answer.

- A refusal reaches the program as before, as VK_ERROR_OUT_OF_DEVICE_MEMORY from vkAllocateMemory: what Linux has no memory for is refused before anything is sent, and when gpud has no more room it gives no tickets, so the create waits for its own answer.
- A create with a ticket that is refused all the same ends its context (VK_ERROR_DEVICE_LOST): the program may already use the buffer.  Pages the server says it never mapped are free without a proof, after ERR_UNSPEC they wait for one as always.
- Order: the context's later commands wait in the core behind the create, and so does any other program's command that names the blob, also while the create itself still waits behind earlier ones (`parked_create_dependency`).  Venus itself waits on its ring for the control queue before it uses a new blob.

**UNREF of a resource with guest-page storage** (CREATE_3D_STORAGE, Venus guest-page blobs) is answered OK_NODATA at once; the pages stay the server's until a proof.  It does not wait for the owner's connection either: while that connection owes an answer (the program's next blob being mapped, a ring wait), the blob's RESOURCE_UNREF is kept and goes out as soon as the connection is free.  The core asks the server to prove that the GPU can no longer reach them: virgl resources with RESOURCE_RETIRE kind REF on every virgl connection that imported them and OWNER on the creator's (their references are gone), then with kind PAGES (7) for the pages; Venus blobs with kind GUEST_BLOB (6) on the core's connection for server-global requests.  PAGES and GUEST_BLOB are asked for each resource by itself and retried with backoff (8 ms up to 512 ms) while the server answers "not yet": pages that something still uses, for whatever time, delay no other resource's.  There is no deadline: a GPU that never finishes keeps its pages.  A proved resource's id is queued for `LKL_PROOFS` and `1<<10` is raised; the guest frees the pages only then.  A REFUSED proof (or a connection lost before DONE) never reports the id: the guest keeps those pages reserved for the rest of the session.  A context destroyed while its guest-page resources wait for proofs is destroyed at once, except that the CTX_DESTROY of a virgl context that imported a resource still waiting for its proof is held until that proof.

**BACKING hold.**  An in-stream transfer (TRANSFER_3D, COPY_TRANSFER3D on its guest side) naming a resource without CPU backing holds that context's command stream: the bytes before it reach the server, the rest waits.  The core publishes the resource id at config offset 36 and raises `1<<9`.  The guest answers every such request with either the normal ATTACH_BACKING (never queued behind the stream that waits for it) or `LKL_BACKING_NONE`; a transfer that arrives while an ATTACH_BACKING of its resource is on its way waits for that answer.  With NONE, or a refused attach, or an UNREF of the held resource, or no answer in time, the held transfer is left out, the stream resumes in order, and its submit is answered `ERR_OUT_OF_MEMORY` (its fence signals as usual).  In time is 5 s for all the backings one submit needs, counted from its arrival when it waited behind a submit that ran out of time (100 ms at least).  Later submits wait 100 ms for a resource that ran out of time until it has backing, and the guest is asked for it again each time.  One wanted id at a time.

The guest keeps 16 control-queue descriptors for ATTACH_BACKING, UNREF, `LKL_BACKING_NONE`, `LKL_PROOFS` and `LKL_CTX_CLOSING`, so the answers that let a held stream or a proof move on never wait behind the commands they unblock; a command waiting for queue space drops its buffers' reservation locks meanwhile.

Config space is 40 bytes: `le32 lkl_pool_chunks_wanted` at 32, `le32 lkl_backing_wanted_res` at 36.  Events: `1<<8` POOL (the wanted chunk count changed: the guest gives chunks under free indices, or takes empty ones, until it holds that many), `1<<9` BACKING, `1<<10` PROOFS.

**Old Mesa clients** (Venus HOST3D blobs without entries) still work: the server allocates them from the pool chunks, which are guest pages too.

## Boot ordering

The server's devices allocate only from guest pages, so nothing virgl runs before the guest gave them:

1. BOOT: the core connects, requires `GET_PARAM(VT_PARAM_GUEST_GPU 0x10A7) = [1,2]` (no server without guest memory: BOOT fails), reads the Venus capset if the server offers it already (the PS5's offers none before SET_LIMITS), then turns that connection into the pool subscription (`POOL_SUBSCRIBE`); its first answer is in the config before the guest's driver probes.  Only the Venus capset is published.
2. Guest probe: POOL_GIVE chunks 0..wanted-1, then LKL_SET_LIMITS, then capsets.
3. On SET_LIMITS the core forwards the limits and re-reads the capsets (virgl 1/2, the retire / runs / scanout probes) on its connection for server-global requests; only then are virgl and the scanout gate (0x10A4) available, and `num_capsets` becomes 3.  A lost pool subscription is re-opened on the next SET_LIMITS.

## Core <-> server (vtest, private)

Runs are `[offset lo, offset hi, length]` in chunks of `VT_RUNS_CHUNK` (128), any order: offset = guest address - RAM base on the PS5 (the FreeBSD test build sends physical addresses, its RAM frames are not contiguous).  Every non-final chunk is answered with one errno; an error on it drops the partial set.  EIO is only ever the final chunk's answer and means "uncertain" (the core answers the guest ERR_UNSPEC).

| command | words | answer |
|---|---|---|
| `0x120 SET_LIMITS` | heap lo/hi, gl vram lo/hi | errno |
| `0x121 SIZE_3D` | the 11 words of RESOURCE_CREATE_GLOBAL, id 0 | errno, bytes lo/hi, alignment |
| `0x122 CREATE_GLOBAL_STORAGE` (a virgl context's connection) | 11 create words, total, start, n, runs | errno per chunk |
| `0x123 RESOURCE_CREATE_BLOB_PAGES` (the Venus context's connection) | type, flags, size lo/hi, blob id lo/hi, total, start, n, runs | errno per chunk; final: errno, res_id (two words even on error) |
| `0x12A RESOURCE_CREATE_BLOB_TICKET`, when `GET_PARAM(0x10AA)` = `[1, 64]` | the same with a ticket or 0 after the blob id | errno per chunk; final: errno, res_id, n, first, units |
| `0x124 POOL_GIVE` | index, total, start, n, runs | errno |
| `0x125 POOL_TAKE` | index or `0xffffffff`, spare | errno (EBUSY = in use, or nothing to spare), index |
| `0x126 POOL_SUBSCRIBE` (the BOOT connection) | - | wanted chunks, then one unsolicited word per change |
| `0x127 GUEST_PAGES_RELEASE` | - | errno (EBUSY = not yet), bytes lo/hi still mapped |
| `0x128 CONTEXT_CLOSING` (the Venus context's connection) | - | none |
| RESOURCE_RETIRE `[6 GUEST_BLOB, srv_id, nonce]` | - | the retire answer; DONE = every page of that blob unmapped |
| RESOURCE_RETIRE `[7 PAGES, resource id, nonce]`, after the id's OWNER was DONE | - | the retire answer; DONE = every page of that 3D resource's storage unmapped |
| RESOURCE_RETIRE `[8 LOST, resource id, nonce]`, when `GET_PARAM(0x10A9)` = `[1, 1]`; the connection that created the 3D resource is gone without an OWNER proof | - | the retire answer; DONE = its last reference is gone and no page of its storage or its backing is mapped |
| `0x129 RETIRE_LIST` `[n, frame, 6, 7 or 8, (id, number, 0) * n]`, n up to 64, when `GET_PARAM(0x10A8)` = `[1, 64]` | - | n, frame, done bits lo/hi, refused bits lo/hi: the questions above for n ids at once |
| RESOURCE_IMPORT `[srv_id, size lo, size hi, 1]`, no fd | - | the server's guest-page resource imported into another virgl context |

The server checks with `LKL_CTL_RAM` `LKL_RAM_MAP_ROOM` (bytes in `donated`, answer in `taken`) that the page-table pool of its title has a page for every 2 MiB before it maps guest pages; no room = ENOMEM for that create.

## The record and teardown

`lkl_host_gpu_guest_bytes` (core/host) counts the guest bytes the server may map: added when the server accepted them (or answered "uncertain"), removed only on its proof (or a pool TAKE it accepted).  It outlives the device.  While it is nonzero the target releases no guest RAM and HALT refuses (`gpu-guest-pages`).  On the PS5 the pages are recorded in the page-ownership ledger as class `gpu` (`gpu-guest-pages`).  2D dumb scanout windows the server maps count too.

At device teardown the core takes back every pool chunk and asks the server to release the rest (`GUEST_PAGES_RELEASE`), retrying (10 ms up to 250 ms) until the server answers that nothing is mapped; only then is the record cleared.  Meanwhile HALT returns EBUSY.  A server that cannot be reached proves it only once every server process the core ever connected to has exited: the core learns each one's pid from its connection (`LOCAL_PEERCRED`) and asks the kernel whether it still exists (`kq_op` `LKL_KQ_PROC_GONE`: no such process, or a zombie, whose address space is gone).  A server that is alive but silent, or whose pid the core cannot learn or check (the PS5 tables answer neither), keeps the guest's RAM claimed: HALT refuses rather than hand pages the GPU may still write to back to the host.

On the PS5 the server is part of the process that donated the RAM.  When that process exits (closed from the home screen, killed, crashed) its `process_exit` handler runs HALT and does not return before HALT is complete, so the process can neither answer nor finish exiting first.  The handler sets `lkl_host_donor_exiting`: the device teardown then stops asking and clears the record.  Nothing can reuse the pages before the mappings are gone, because the kernel tears the process's address space down before it frees the donated memory.

## The donation on the PS5

The launcher donates one contiguous run of direct memory, 2 MiB aligned and a multiple of 2 MiB, through Sony's DMAP (`LKL_RAM_F_DMAP`).  Sony maps direct memory uncached in 1 GiB DMAP leaves; BOOT switches exactly the guest's 2 MiB-rounded range (guest RAM, page-table reserve, disk and transfer buffers) to write-back with Sony's `pmap_change_attr` (recipe `ps5.func.pmap_change_attr`), which splits a partly covered GiB into 2 MiB leaves with one page of domain 0's page-table pool.  The switch is refused while that pool is at its floor (`PS5_PTPOOL_FLOOR`, 1024 pages) or when a leaf is neither uncached nor write-back; HALT puts the range back to uncached (a split GiB stays split: Sony never re-promotes).

The guest's RAM is that one physical run, so the core keeps no frame table: guest frame `i` is at `base + i * 4 KiB` (`lkl_ram_linear_pa`).  The core's own share of the donation is the page-table reserve (96 MiB whatever the RAM size), the disk buffers, the GPU device's one 4 MiB transfer buffer (guest transfers go through it in pieces) and the page-ownership ledger (4 bytes per 4 KiB of the donation, the last pages of the write-back range).  When the GPU server maps guest pages (RAMMAP exports), every whole 2 MiB of contiguous, 2 MiB-aligned frames at a 2 MiB-aligned address is one 2 MiB leaf and takes no page table from the reserve; the server should place its mappings of large buffers 2 MiB aligned.
