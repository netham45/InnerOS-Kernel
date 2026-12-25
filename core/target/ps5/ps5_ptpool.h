/*
 * ps5_ptpool.h - Sony's page-table-page pool (docs/PS5_FULL_SYSTEM_RAM_DESIGN.md 8) and the core's private page-table reserve.  Owner: Ps5Mem.  Position independent, no libc.
 *
 * Proven facts (kernel_1060.bin, raw image offsets; read from instructions, console survey `vm pt pool` of artifacts/ps5-loader-review/core8-a-ring.txt):
 *   - every page-table page of every pmap comes from `0x8f7460(domain, zero)`, a title's from its own domain (ps5_ptpool_room): a per-domain pool struct at 0x39afd90 + domain*0x68 whose sleep mutex word is at +0x18 (`mtx_lock 0x4eec40`) and
 *     whose free list head is at +0x20: a singly linked list of 0x30-byte nodes (`next` = first qword).  An EMPTY list is not an error: it is `panic("page table memory exhausted %td")`
 *     (0x8f7579-0x8f75a3).  There is no free counter; the pool never grows after boot.
 *   - nodes live in an array: first node +0x28, 0x30 bytes each, `s32 count` at +0x50 (domain 0: 0x2031 = 8241 nodes; the head at the first console survey pointed 3164 nodes into the array,
 *     i.e. about 5000 pages free at idle).  A second array (+0x30 nodes / +0x48 pages) exists in the code but is empty on domain 0 (+0x30 = 0).  Domains 8 and 9 have empty pools: every page-table
 *     page comes from domain 0 (the page descriptors the core passes carry domain 0).
 *   - pmap_enter, the physical-range mapper 0x8f2d80 (through 0x8e8240) and pmap_qenter's table walks all take pages from there; a missing PML4/PDP/PD/PT level costs one page each.
 *
 * The core reads the free count by walking the list under the pool's own mutex (bounded by the node count; every node pointer is checked to lie inside the node array).  Nothing refuses a mapping
 * on the pool's free count: there is no floor.
 */
#ifndef PS5_PTPOOL_H
#define PS5_PTPOOL_H

#include "ps5_abi.h"

extern ps5_u64 ps5_pt_pool_raw, ps5_pt_pool_stride, ps5_pt_node_bytes;
extern ps5_u32 ps5_pt_pool_lock, ps5_pt_pool_head, ps5_pt_pool_nodes, ps5_pt_pool_nodes_b, ps5_pt_pool_count;
#define PS5_RAW_PT_POOL ps5_pt_pool_raw
#define PS5_PT_POOL_STRIDE ps5_pt_pool_stride
#define PS5_PT_POOL_LOCK ps5_pt_pool_lock
#define PS5_PT_POOL_HEAD ps5_pt_pool_head
#define PS5_PT_POOL_NODES ps5_pt_pool_nodes
#define PS5_PT_POOL_NODES_B ps5_pt_pool_nodes_b
#define PS5_PT_POOL_COUNT ps5_pt_pool_count
#define PS5_PT_NODE_BYTES ps5_pt_node_bytes

/* Pages of domain 0's pool the core never takes the last of: a DMAP leaf split (pmap_change_attr) and a mapping by a GPU server outside a title (LKL_RAM_MAP_ROOM) are refused when they would leave fewer free
 * (an empty pool is Sony's panic "page table memory exhausted", see above). */
#define PS5_PTPOOL_FLOOR       1024u

/* Labelled free-count samples are bounded. */
#define PS5_PTPOOL_SAMPLES     64u

struct ps5_ptpool {
    ps5_u32 capacity;       /* nodes in the array */
    ps5_u32 free;           /* nodes on the free list (a lower bound when `unsure`) */
    ps5_u32 unsure;         /* 1: the list or the struct did not look as proven (stray pointer, longer than the array, a second array): `free` is what was counted before that */
};

struct ps5_ptpool_stats {
    ps5_u32 walks;                        /* free-list walks */
    ps5_u32 min_free;                     /* lowest free count any walk saw (0xffffffff: no walk yet) */
    ps5_u32 last_free;
    ps5_u32 reserve_exhausted;
};

/* ---- the private PT reserve (docs/PS5_PT_CAPACITY_DESIGN.md L0) -----------------------------------------------------------------------------------------
 * The pool is per domain (record = pool + d*0x68) and every user table page is allocated from the domain in the byte at pmap+0x280 (set to 0 by pmap_pinit, 0x8e40db; read only by the four
 * table-allocation sites 0x8e53ad, 0x8e82ac, 0x8e93dc, 0x8f91dc).  Domains 8 and 9 are valid VM domains whose PT pool record is EMPTY and unused (console ring core8-a: mutex word 4 = unlocked,
 * head/arrays/counts/enabled all zero, so no pmap ever allocates from them).  The core fills the record of PS5_PT_EXT_DOMAIN with its own node array (array 1 of that record) backed by a contiguous run of donated
 * direct memory and points ITS endpoint pmaps at that domain (pmap+0x280): their table pages come from the reserve, never from the domain-0 pool Sony's own processes use, and every free goes back to
 * the record named by node[+0x2d].  No kernel patching, no quota games (the vm_map reservations of domain 0 are not touched).  Record fields (proven, docs section 3): +0x18 mutex, +0x20 head, +0x28 nodes,
 * +0x40 PA of page 0, +0x50 s32 count, +0x58 quota, +0x5c reserved, +0x60 enabled byte (the PA->node scans skip a record whose byte is 0).  Node: 0x30 bytes, next at +0, +0x2c zeroed flag (0 = the
 * allocator clears the page on demand), +0x2d domain.  Page n of the reserve is PA + n*4096. */
extern ps5_u32 ps5_pt_ext_domain, ps5_pmap_domain, ps5_pt_pool_enabled, ps5_pt_pool_quota, ps5_pt_pool_reserved, ps5_pt_pool_pa;
#define PS5_PT_EXT_DOMAIN ps5_pt_ext_domain
#define PS5_PMAP_DOMAIN ps5_pmap_domain
#define PS5_PT_POOL_ENABLED ps5_pt_pool_enabled
#define PS5_PT_POOL_QUOTA ps5_pt_pool_quota
#define PS5_PT_POOL_RESERVED ps5_pt_pool_reserved
#define PS5_PT_POOL_PA ps5_pt_pool_pa
#define PS5_PTRES_BYTES  (96ull << 20)    /* the reserve, whatever the RAM size (a user decision): page tables for 32 GiB of 4 KiB mappings, 16384 PT pages + PD/PDP and headroom = 96 MiB (24.5k pages).  RAM exports of
                                         * GPU buffers are 2 MiB leaves (ps5_ram_export_map) and need no page table, so nothing grows with the guest's RAM; the desktop measured ~4.5k pages in use */
#define PS5_PTRES_SLACK        64u       /* minimum free private PT pages (no domain-0 fallback) */
#define PS5_PTRES_MIN_BYTES    (4ull << 20)    /* a reserve smaller than this is not worth installing */
/* The second node array of a pool record (docs/PS5_PT_CAPACITY_DESIGN.md: +0x30 nodes2, +0x54 count2): 4 bytes after the array-1 count. */
#define PS5_PT_POOL_COUNT_B (PS5_PT_POOL_COUNT + 4u)

struct ps5_ptres_plan {
    ps5_u64 res_pa;         /* physical start of the carved run */
    ps5_u64 res_bytes;      /* its size */
    ps5_u64 nodes_pa;       /* the node array (inside the run) */
    ps5_u64 pages_pa;       /* page 0 (4 KiB aligned) */
    ps5_u32 pages;          /* number of page-table pages (= nodes) */
};
struct ps5_ptres_stats {
    ps5_u32 installs, removes, remove_busy;
    ps5_u32 pages;          /* of the current reserve (0 = none) */
    ps5_u32 room_checks, room_refused;
    ps5_u32 last_free;      /* free pages at the last full walk (sample lines / remove) */
    ps5_u32 min_free;       /* lowest observed reserve free count (0xffffffff: no sample yet) */
};

/* Pure: lay out nodes + pages inside [pa, pa + bytes) (pa 16 KiB aligned).  0, or 22 when the run is smaller than PS5_PTRES_MIN_BYTES or misaligned. */
int ps5_ptres_plan(ps5_u64 pa, ps5_u64 bytes, struct ps5_ptres_plan *out);
/* Fill the record of PS5_PT_EXT_DOMAIN (under its mutex, one critical section).  The run must be reachable through the DMAP (ps5_mm_raw_get()->dmap) and write-back.  0, 6 (pool unreadable/unbound),
 * 16 (the record is not empty: already installed or used by Sony), 22 (bad plan). */
int ps5_ptres_install(const struct ps5_ptres_plan *plan);
int ps5_ptres_active(void);
/* 1 = the reserve has at least need + PS5_PTRES_SLACK free pages (a walk bounded by that many nodes); 0 = no reserve or not enough.  Counts a refusal when a reserve exists. */
int ps5_ptres_room(ps5_u32 need);
void ps5_ptres_exhausted(void);
/* Number of free pages in the reserve (full walk under the record's mutex; samples and removal only).  ~0u when there is no reserve. */
ps5_u32 ps5_ptres_free(void);
/* Empty the record: every page must be back on the list (the caller released every pmap that allocated from it first).  0 = the record is empty again; 16 = pages are still in use, NOTHING changed except
 * that nothing new is lost (the record stays registered: retry). */
int ps5_ptres_remove(void);
/* ---- table pages of the reserve that Sony NEVER sees (ps5_ownpt.c; docs/PS5_RAMMAP_PMAP_ANALYSIS.md) -----------------------------------------------------------------
 * A page taken here leaves Sony's free list (it is popped under the record's mutex exactly as the allocator 0x8f7460 would) and is zeroed; while it is out its node belongs to the caller: +8 = the caller's entry
 * count (zero on return), +0x10 = PS5_PTRES_OWN_TAG.  Sony never reaches it (no pmap of Sony's points at it), so nothing of Sony's walks, counts or frees it.  A page returns with ps5_ptres_page_put, which
 * relinks it at the head of the same record.  ps5_ptres_remove refuses while any page is out, so every owner releases its pages before the reserve goes. */
#define PS5_PTRES_OWN_TAG 0x4f574e5054303031ull          /* "OWNPT001" */
#define PS5_PTRES_OWN_LINK 0x4f574e5f4c4e4b31ull         /* "OWN_LNK1": node +0 of an owned page (a free node holds the list link there; a page Sony frees itself relinks the node and so stops being owned) */
/* 0, or 12 (no reserve, the reserve is closing for removal, or it is empty).  *pa = the page's physical address (4 KiB aligned, inside the reserve). */
int ps5_ptres_page_get(ps5_u64 *pa);
void ps5_ptres_page_put(ps5_u64 pa);
/* The entry counter of an owned page (node +8), or 0 when pa is not a page of the reserve. */
volatile ps5_u64 *ps5_ptres_page_count(ps5_u64 pa);
/* 1 = pa is a page of the reserve that a caller of ps5_ptres_page_get holds right now (the tag is set). */
int ps5_ptres_page_owned(ps5_u64 pa);
void ps5_ptres_stats_get(struct ps5_ptres_stats *out);

void ps5_ptpool_bind(ps5_u64 text_base);
/* 0, or 6 (ENXIO: unbound or no pool struct). */
int ps5_ptpool_read(struct ps5_ptpool *out);
/* May the process that owns `pmap` map `need` more 2 MiB windows?  1 = yes, 0 = no, -1 = its pool cannot be read.  A title's page tables come from a pool of its own: exec writes the title's
 * container number into pmap+0x280 (10.60 0xa0284e, 13.60 0xa0122e), and that record's quota is param.json's cpuPageTableSize (64 MiB unless it says otherwise: 16384 pages, 0x9fc60c).  Each map
 * entry, direct memory too (0x40bf2c -> 0x314670), reserves a page there for every 2 MiB window it is the first to touch, whether a table or a large leaf ends up in it, and is refused with
 * ENOMEM when that does not fit.  A process outside a container uses domain 0's pool, whose floor this keeps. */
int ps5_ptpool_room(const void *pmap, ps5_u32 need);
/* The once-a-second gauge refresh (called by the trail carrier): the same walk without the pool's mutex, feeding last_free/min_free only.  Never refuses anything. */
void ps5_ptpool_refresh(void);

#ifdef LKL_SMP
/* Successful reserve claims cover the interval from the free-page observation to the table-page allocation, without holding a lock across it. */
int ps5_ptres_claim(ps5_u32 need);
void ps5_ptres_drop(ps5_u32 need);
void ps5_ptres_close(void);
#endif
void ps5_ptpool_stats_get(struct ps5_ptpool_stats *out);
/* A bounded, labelled free-count sample in the ring (no effect when the pool is unreadable). */
void ps5_ptpool_sample(const char *where);

#endif
