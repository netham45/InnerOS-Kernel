# 04 — Memory: who owns it and how it is mapped

Question: GameOS pages are 16 KiB; Linux pages are 4 KiB; Linux's `mm` must stay authoritative while GameOS owns every native page table. Who owns which memory, and what is the mapping mechanism? Paths are relative to `~/lkl-kernel`; `W/` = `~/ps5_wayland`, `L/` = `~/ps5_module_loader`. Conventions: [README](README.md). Fault entry is in [02](02-syscall-dispatch.md#page-faults-take-the-same-route).

## Ownership

```mermaid
flowchart TB
  subgraph GOS["GameOS kernel"]
    DMEM["Direct memory pool, 16 KiB units (12 GiB title pool)"]
    PMAP["Native pmaps and page-table pool (Sony)"]
    KMEM["Kernel allocator: loader blocks"]
  end
  subgraph FE["GameOS frontend"]
    DON["ps5wl session: allocate, map, donate, unmap"]
    SHM["SHM objects: wl_shm pool, host3d blobs"]
  end
  subgraph IOS["InnerOS kernel subsystem"]
    IMG["Core image: 64 MiB, RX / RW+NX / R+NX"]
    RAM["Guest RAM: frame table of 16 KiB blocks"]
    PROJ["Projector: MAP / UNMAP / PROTECT"]
    LMM["Linux mm: authoritative 4 KiB page tables"]
    WIN["Windows: imported SHM mapped into guest physical space"]
  end
  subgraph LUS["Linux userspace"]
    UVA["User VA of a Linux process"]
  end
  KMEM -->|"loader allocates"| IMG
  DMEM -->|"allocate type 12"| DON
  DON -.->|"LKL_CTL_RAM extents (about 11 GiB)"| RAM
  SHM -.->|"import, reserve flexible budget"| WIN
  RAM --> LMM
  WIN --> LMM
  LMM -->|"PTE change, fault, notifier"| PROJ
  PROJ -->|"pmap_enter, PTE edit"| PMAP
  PMAP --> UVA
```

The diagram's point: the frontend *allocates and lends* physical memory but never maps it into guests itself; Linux's `mm` decides what a process may see; the projector is the only writer of native mappings for guest user space, and it writes them from Linux's PTEs.

## Address spaces

![Address spaces and owners](04-memory-map.svg)

### The 64 MiB core image

The image is **not** guest RAM. `IMAGE_BYTES = 64 MiB`; its regions are header/keep area, code, rodata/dynamic data, writable data, a pristine copy of the data for re-init, relocation table, BSS and the log ring, then padding. Final permissions are RX for code, RW+NX for writable segments and R+NX for uncovered pages, not one RW block (`core/build/ps5_container.py:8-18,35-36`; `core/build/blob-ps5.lds:3-7`; `core/build/layout.py:25-42`). A *fixed* 12 MiB code/data boundary (`LKL_PS5_CODE_END = 0xC00000`, so a re-arm never changes a page between NX and X) exists in the working tree's `core/build/blob-ps5.lds` but is **not yet committed** (HEAD 1b66b526a links code to its natural size); treat it as in-flight. The loader allocates the image with the kernel allocator (WAITOK|ZERO) as part of three allocations (code/image backing of 64 MiB + 4 KiB, state/journal, clone), journals every code page, and then copies and verifies the blob (`L/loader_bootstrap1060.inc:429-439,474-483,614-650`; `L/phase3_runtime1060.c:114-133`). The blob self-relocates on first use (`core/entry/entry.S:39-108`; `core/entry/blob_header.c:14-35`).

### Guest RAM: the donation

The **foreground app**, not the loader, allocates guest RAM: type-12 (CPU write-back) direct memory in extents of 2–256 MiB, maps it, submits the virtual extents via `LKL_CTL_RAM`, unmaps its own views, then boots (`ps5/app/ml_app_donate_probe.c:2-5`; `W/compositor/src/session.c:205-218`; `W/compositor/src/session_ps5.c:1052-1067`; `docs/PS5_FULL_SYSTEM_RAM_DESIGN.md:131`). The ABI is `struct lkl_ctl_ram_args` (command, count, flags, up to 16 `struct lkl_ram_extent {va,len}`, outputs) (`core/include/lkl_core_abi.h:279-295`). The core builds a frame table of `struct lkl_ram_frame { pa, page }`; `.page` is NULL because no Sony `vm_page` exists for this memory (`core/host/lkl_host.h:189-204`; `core/host/host_mem.c:216-281`).

Facts that surprise: guest RAM is **16 KiB blocks concatenated in allocation order**, four 4 KiB frames per block, not physically contiguous across blocks (`docs/PS5_ZERO_STAGING_BACKING.md:8-12`). The title direct-memory pool is 12 GiB, but the recorded contiguous GiB-aligned allocation retained **11 GiB** and BOOT used 11072 MiB, leaving room for page tables; that is a measured availability, not a fixed 12→11 rule (`docs/PS5_PT_CAPACITY_DESIGN.md:152-154`). Kernel-side access to this RAM is either DMAP (whole 1 GiB leaves switched UC→WB, restored on release; requires a BOUND donor and contiguous physical coverage) or an arena of 4 KiB-PTE groups or core-managed 2 MiB leaves (`core/target/ps5/ps5_ram.c:76-77,704-708`; `core/include/lkl_core_abi.h:272-273`). Large whole-GiB donations select DMAP, small sessions use the leaf mode (`W/compositor/src/session_ps5.c:1052-1067`). `docs/PS5_DIRECT_MEMORY_NOTE.md` is the original static analysis of this pool; its DMAP speculation is superseded by the UC→WB implementation.

Linux consumes it as ordinary RAM: `bootmem_init` calls `memblock_add(__pa(memory_start), mem_size)` and `mem_init` frees it into the buddy allocator (`kernel/arch/lkl/mm/bootmem.c:19-46,61-88`).

## Projection contract

Linux page tables are authoritative; native mappings follow them. Sony's `pmap_enter` maps one 16 KiB descriptor as four 4 KiB PTEs, so the native unit is a **granule**: a 16 KiB-aligned VA range backed by one **owner** of four consecutive 16 KiB-aligned frames. The core then sets the hardware protection of each slot itself (`docs/PS5_QUARTET_DESIGN.md:7-11`).

| Op | Meaning | Source |
|---|---|---|
| MAP | Complete desired state of one granule: owner offset plus four access nibbles (R=1, W=2, X=4, 0=hole); nothing is sent if no slot is accessible | `core/mm/lkl_mm.h:29-63`; `core/target/ps5/mm_proj_target.inc:289-363` |
| UNMAP | Any 4 KiB-aligned range: slots become holes; empty granules are removed | `docs/PS5_QUARTET_DESIGN.md:28` |
| PROTECT | Per slot `access &= prot`; never an upgrade | `docs/PS5_QUARTET_DESIGN.md:29` |

The invariants: (Q1) a granule is mappable only if every present PTE of its four slots maps frame `owner + slot` with `pfn & 3 == 0`; (Q2) hardware access never exceeds Linux's PTE grant and hardware PA equals Linux's frame; (Q3) revocation is synchronous before Linux frees, replaces or shares a frame, while upgrades stay lazy (`docs/PS5_QUARTET_DESIGN.md:15-20`). The hole encoding is V=1, U=0, RW=0, NX=1 because Sony's `pmap_remove` one-group fast path tests only PTE0, so V=0 in slot 0 would leak the other slots (`core/target/ps5/mm_pte.h:4-14,43-48`; `docs/PS5_QUARTET_DESIGN.md:31-33`).

```mermaid
sequenceDiagram
    autonumber
    participant T as Native endpoint thread
    participant K as Linux mm (InnerOS kernel)
    participant P as Core projector
    participant G as GameOS pmap

    T->>K: user page fault, lkl_ext_user_page_fault
    K->>K: handle_mm_fault under mmap_lock read
    K->>K: sample the four PTEs of the granule under one PTL, pin RAM pages
    alt all present slots are DIRECT (owner+slot)
        K->>P: MAP granule, owner offset, access nibbles
        P->>G: pmap_enter of the 16 KiB group
        P->>G: per-slot PTE edit (restrict, holes)
    else MIXED (neighbours in other frames)
        K->>K: lkl_quartet_rehome: copy into a fresh order-2 owner
        K->>P: MAP
    end
    P-->>T: fault returns, instruction retried
    Note over K,P: later munmap, COW, mprotect, migration
    K->>P: notifier START: UNMAP or PROTECT, synchronous, before the frame is reused
    P->>G: remove or restrict slots
```

Linux side (`CONFIG_LKL_EXT_USER_QUARTET`): anonymous faults in managed VMAs get one zeroed order-2 allocation split into four independent folios, with fallback to a normal page; page-cache and shmem folios are likewise colour-aligned; `lkl_quartet_rehome()` repairs a MIXED granule by copying into one aligned owner after a `MMU_NOTIFY_CLEAR` invalidation; shared mappings must be placed with `(VA/PAGE_SIZE − pgoff) & 3 == 0` or the call fails `-EINVAL`; a shared MIXED granule fails with counted `-EOPNOTSUPP`/SIGBUS rather than copying (`docs/PS5_QUARTET_DESIGN.md:39-88`). Fault-time exhaustion of repair returns `-EAGAIN` after releasing the lease so the access refaults (`kernel/arch/lkl/kernel/ext_user/mm_fault.inc:771-785,860-875`). MMU notifier START takes `projection_lock`, flushes and calls `lkl_kernel_revoke()` synchronously (`kernel/arch/lkl/kernel/ext_user/mm_pte_notifier.inc:171-197`). Counters live in `/proc/lkl_quartet`; no fault path prints.

`docs/PS5_QUARTET_DESIGN.md` header says "nothing here has run on a console" and `docs/PS5_FULL_SYSTEM_RAM_DESIGN.md` says nothing is implemented: both are stale against the source (`docs/PS5_QUARTET_DESIGN.md:3`; `docs/PS5_FULL_SYSTEM_RAM_DESIGN.md:5`; the doc's own section 7 records console milestones). `docs/PS5_P3_MEMORY_SEQUENCE.md` is a model replay on a FreeBSD VM against a pmap model, not hardware proof (`docs/PS5_P3_MEMORY_SEQUENCE.md:11,26`).

### Uaccess

The kernel never dereferences a native user pointer. `lkl_ext_user_walk_page` walks the bound task's Linux PGD→P4D→PUD→PMD→PTE under the PTL, checks access and takes a page reference (or, for a PFNMAP memfd, a hostshm pin with no `struct page`), and `__lkl_ext_user_map_page` returns a stable kernel mapping under `mmap_lock`, so a copy touches guest RAM directly and `-EFAULT` semantics are Linux's (`HEAD:kernel/arch/lkl/kernel/ext_user/uaccess.c:160-262,263-356`; the pin is at `:235`; invariant `~/lkl-freebsd/AGENTS.md:16`). The working tree also adds a resolver for virtio-gpu blob (host-visible window) PFNs via the core (`lkl_hostshm_window_kaddr`, `lkl_virtgpu_blob_vma`); that is uncommitted at HEAD and I did not cite it as committed behaviour.

## Windows: sharing with the frontend

Shared-memory services (wl_shm pool, host3d blobs) are not guest RAM. `import_common` takes a file reference, checks SHM metadata, reserves budget and `shm_map`s the backing into kernel space; `lkl_win_pa` resolves window address → kernel VA → physical so the projector can map frames beyond RAM; `RAMMAP` is the reverse, mapping guest RAM frames into a caller's pmap and revoking before RAM release (`HEAD:core/bridge/window.c:262-298,982-989`; `core/target/ps5/mm_proj_target.inc:315-363`; `core/include/lkl_core_abi.h:297-301`). The quartet design's phase 1 listed hostshm windows as not representable (counted `-ERANGE`/`-EOPNOTSUPP`, SIGBUS) (`docs/PS5_QUARTET_DESIGN.md:132`); the projector in source resolves offsets beyond RAM through `lkl_win_pa` and validates the owner's 16 KiB shape (`core/target/ps5/mm_proj_target.inc:315-363`), so windows are projectable when they are owner-shaped. Which window layouts fail in practice was not traced (`[INFERENCE]`).

**Direct vs flexible memory.** Guest RAM is *direct* memory: allocated by `sceKernelAllocateDirectMemory`, no vm_object staging, no duplicate. Memory the frontend maps for SHM and anonymous use is *flexible* memory. The measured availability for a foreground app is about **409 MiB**: 256 MiB SHM maps pass and a 1 GiB mmap fails `ENOMEM` (`W/docs/PS5-DEV-GUIDE.md:136-137`; `W/gpu-server/probes/RESULTS.md:155-162`, probes C1/N2). `docs/PS5_ZERO_STAGING_BACKING.md:3-6` records that the compositor's private anonymous and shared maps are charged against that budget and a 66 MB staging mmap returned `ENOMEM`, which is why the zero-staging design makes the server use guest RAM in place. One caution from the probe results: `AvailableFlexibleMemorySize` did not change when SHM mappings were touched, so the figure cannot be turned into a byte quota or a free-memory estimate (`W/gpu-server/probes/RESULTS.md:159-162`); the "charged by virtual size" model is the zero-staging doc's reading of the ENOMEM, not an API guarantee.

## Page-table pool

Sony's page-table pool is a preallocated per-domain list; an empty list panics (`docs/PS5_PT_CAPACITY_DESIGN.md:35`; `docs/PS5_QUARTET_DESIGN.md:114`). Because the guest bypasses `vm_map`, Sony's own reservation scheme (one PT page per 2 MiB of every `vm_map` entry) does not protect it (`docs/PS5_PT_CAPACITY_DESIGN.md:38`). The core therefore installs a private reserve domain (domain 9, pmap domain byte 0x280, minimum target 96 MiB, 64-page free margin, domain-0 floor of 512 pages while the reserve is installed); `ps5_pt_need_split()` decides, per MAP, whether PT pages come from the reserve with domain 0 supplying upper levels (`core/target/ps5/ps5_ptpool.h:63-72,113-115`; `core/target/ps5/mm_proj_target.inc:383-393`). The pre-implementation numbers (~8241 nodes, ~3000 free; a desktop needs ~6300 pages even with all anonymous memory as leaves) come from the design doc and justified the reserve (`docs/PS5_PT_CAPACITY_DESIGN.md:15-19`); the doc's "No code" header is stale. On process exit the exit hook waits for the reserve to be released before RAM cleanup ([07](07-lifecycle.md)).

## Virtual address ceilings

Linux's user limit is `0x00007ffffffff000`; the native projector's ceiling is `1<<47` (`kernel/arch/lkl/include/asm/ext_user.h:11-12`; `core/mm/mm_proj.c:97-98`). `0x3f0000000000`, which appears in docs, is the memory *self-test* VA, not an endpoint arena (`core/target/ps5/ps5_mm_selftest.c:24`).

## Corrections to the first draft

- "12GB memory block" → about 11 GiB donated, as many separate 16 KiB blocks (see [00-overview](00-overview.md#corrections-to-the-first-draft)).
- "64 MB RW kernel memory block" → the code/data image, not memory handed to Linux.
- "Takes 16KB quartets and applies 4KB protections": correct, with the nuance that the 4 KiB protection is applied by the *core* editing PTEs after a 16 KiB `pmap_enter`, not by the GameOS API.
