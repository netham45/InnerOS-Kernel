/*
 * ps5_cfi_route.h - CFI-valid kernel->core callback routes, installed by the BLOB from its own entry (no loader change).
 *
 * Port of ps5/iface/runtime/cfi_route.h (Ps5Loader's interface module; the sequence is console-proven there for sendsig/ksiginfo, sy_call, sv_fetch_syscall_args, ext_free, soupcall):
 * the 10.60 kernel range-checks the callee at several indirect-call sites; the target must be one of the 8-byte `jmp rel32` thunks of a jump table.  A free thunk is an entry
 * `e9 rel32 cc cc cc` whose landing is 32 bytes of int3.  Routing = rewriting that landing to `movabs rax, handler; jmp rax` and handing the kernel the THUNK address.  The landing's
 * page-table entries are made writable and NX/XOTEXT-free for the write (walk from kernel_pmap through the DMAP), then restored.  Every offset is relative to the kernel TEXT base
 * (KNOWN_FACTS 55).
 *
 * The core uses thunks DIFFERENT from the interface module's (cfi_route.h SPEC_* and the loader's own pairs), picked from ps5/iface/cfi_thunk_census.json (free AND unreferenced):
 * a route left behind by a killed module of either kind can then never collide with the other.  Routes MUST be removed before the image is overwritten (FINI).
 */
#ifndef PS5_CFI_ROUTE_H
#define PS5_CFI_ROUTE_H

#include <stdint.h>

#define PS5_ROUTE_KERNEL_PMAP_OFFSET      0x39b0ef8ULL
#define PS5_ROUTE_DMAP_PML4_SLOT_OFFSET   0x39b1194ULL
#define PS5_ROUTE_DMAP_PDPT_SLOT_OFFSET   0x39b1198ULL
#define PS5_ROUTE_PMAP_ROOT_FIELD         0x20ULL
#define PS5_ROUTE_PMAP_INVALIDATE_ALL     0x8e2ef0ULL   /* void pmap_invalidate_all(pmap_t) */
#define PS5_ROUTE_ALL_CORE_INSTRUCTION    0x8e3140ULL   /* all-core instruction sync (wbinvd + hypervisor sync), no arguments */
#define PS5_ROUTE_LANDING_BYTES           32u
#define PS5_ROUTE_PFN_MASK                0x000ffffffffff000ULL

struct ps5_cfi_route_spec {
    uint64_t table_base, table_entries;   /* the range the kernel checks */
    uint64_t thunk_offset, landing_offset;
};
/* Route ids (index into ps5_cfi_route_specs).  `table_base/entries` document the jump table the thunk belongs to. */
#ifndef PS5_ROUTE_SYSCALL
#define PS5_ROUTE_SYSCALL   0u
#endif   /* sy_call of the attached vector's slots (0x42d400): sysent table 0x2b5980 */
#ifndef PS5_ROUTE_FETCH
#define PS5_ROUTE_FETCH     1u
#endif   /* sv_fetch_syscall_args (0x42d096, 0x42d2c7): the same table, a second free thunk */
#ifndef PS5_ROUTE_TRAP
#define PS5_ROUTE_TRAP      2u
#endif   /* sv_trap (0x42c032): table 0x2bc580 */
#ifndef PS5_ROUTE_RETVAL
#define PS5_ROUTE_RETVAL    3u
#endif   /* sv_set_syscall_retval (0x42d536): table 0x2b3b30 */
#ifndef PS5_ROUTE_SENDSIG
#define PS5_ROUTE_SENDSIG   4u
#endif   /* sv_sendsig (0x5857da, 0x5867f0) / ext_free: table 0x2ae950 */
#ifndef PS5_ROUTE_DISPATCH
#define PS5_ROUTE_DISPATCH  5u   /* the Linux vector's single dispatcher entry (sy_call of its slot 0): a third sysent thunk */
#endif
#ifndef PS5_ROUTE_UPCALL
#define PS5_ROUTE_UPCALL    6u   /* socket upcall dispatcher (ps5_upcall_dispatch, ps5_ad_fdnet.c): the wake path 0x924555 calls the thunk, table 0x2b7670 (0xa5 entries) */
#endif
#ifndef PS5_ROUTE_COUNT
#define PS5_ROUTE_COUNT     7u
#endif
static const struct ps5_cfi_route_spec ps5_cfi_route_specs[PS5_ROUTE_COUNT] = {
    {0x2b5980ULL, 0x39c, 0x2b5aa8ULL, 0x407d0ULL},
    {0x2b5980ULL, 0x39c, 0x2b5b58ULL, 0x3d390ULL},
    {0x2bc580ULL, 0x686, 0x2bc5c8ULL, 0x3a020ULL},
    {0x2b3b30ULL, 0x104, 0x2b3ba0ULL, 0x1130b0ULL},
    {0x2ae950ULL, 0x41,  0x2aea38ULL, 0xec420ULL},
    {0x2b5980ULL, 0x39c, 0x2b5cf0ULL, 0x3f9c0ULL},
    /* UPCALL: soupcall table 0x2b7670. Thunk 0x2b7b18 (landing 0x12bec0, 32 x int3 between int3 padding) is census-free, has no rel32/rip reference, is not the interface module's
     * 0x2b76e8, and its only reference in the whole image is the d_read slot (data 0x1a5ea38) of the static dev-switch entry "deci5_sdk_eventlog" (docs/ps5_ad/upcall.md). */
    {0x2b7670ULL, 0xa5,  0x2b7b18ULL, 0x12bec0ULL},
};

/* Memory/sync access, replaceable so the walk and the byte sequence can be tested on the host. Reads and writes take kernel
 * virtual addresses (data, DMAP, and the text landing once its mapping has been made readable/writable). */
struct ps5_route_env {
    uint64_t (*rd64)(uint64_t va);
    uint32_t (*rd32)(uint64_t va);
    uint8_t  (*rd8)(uint64_t va);
    void     (*wr8)(uint64_t va, uint8_t value);
    void     (*wr64)(uint64_t va, uint64_t value);
    void     (*sync)(uint64_t text_base);           /* invalidate kernel pmap on all cores + all-core instruction sync */
};

#define PS5_PAGE_WRITABLE (1ULL << 1)
#define PS5_PAGE_HUGE     (1ULL << 7)
#define PS5_PAGE_XOTEXT   (1ULL << 58)
#define PS5_PAGE_NX       (1ULL << 63)

struct ps5_route_entry { uint64_t address, original; };
struct ps5_cfi_route {
    uint64_t thunk_va, landing_va;
    struct ps5_route_entry entries[4];               /* the page-table entries of the landing's mapping, as found */
    unsigned entry_count;
    int installed, mapping_changed;
};

static inline uint64_t ps5_route_dmap_base(const struct ps5_route_env *env, uint64_t text_base)
{
    uint32_t pml4 = env->rd32(text_base + PS5_ROUTE_DMAP_PML4_SLOT_OFFSET);
    uint32_t pdpt = env->rd32(text_base + PS5_ROUTE_DMAP_PDPT_SLOT_OFFSET);
    if (pml4 < 0x100 || pml4 > 0x1ff || pdpt > 0x1ff)
        return 0;
    return 0xffff800000000000ULL | ((uint64_t)pml4 << 39) | ((uint64_t)pdpt << 30);
}

/* Walk kernel_pmap's tables (through the DMAP) for `va`; record every entry on the way. Returns the number of levels (2-4)
 * on success, 0 on any failure. */
static inline unsigned ps5_route_walk(const struct ps5_route_env *env, uint64_t text_base, uint64_t dmap, uint64_t va,
                                      struct ps5_route_entry out[4])
{
    static const unsigned shift[4] = {39, 30, 21, 12};
    uint64_t root = env->rd64(text_base + PS5_ROUTE_KERNEL_PMAP_OFFSET + PS5_ROUTE_PMAP_ROOT_FIELD), base = root;
    unsigned level;
    if (!root || !dmap)
        return 0;
    for (level = 0; level < 4; ++level) {
        uint64_t address = base + 8 * ((va >> shift[level]) & 0x1ff), entry = env->rd64(address);
        out[level].address = address;
        out[level].original = entry;
        if (!(entry & 1))
            return 0;
        if ((level == 1 || level == 2) && (entry & PS5_PAGE_HUGE))
            return level + 1;                           /* 1 GiB / 2 MiB leaf */
        if (level == 3)
            return 4;
        base = dmap + (entry & PS5_ROUTE_PFN_MASK);
    }
    return 0;
}

/* The landing bytes the route writes: movabs rax, handler; jmp rax; int3 padding. */
static inline void ps5_route_landing_bytes(uint8_t out[PS5_ROUTE_LANDING_BYTES], uint64_t handler)
{
    unsigned i;
    for (i = 0; i < PS5_ROUTE_LANDING_BYTES; ++i)
        out[i] = 0xcc;
    out[0] = 0x48; out[1] = 0xb8;                       /* movabs rax, handler */
    for (i = 0; i < 8; ++i)
        out[2 + i] = (uint8_t)(handler >> (8 * i));
    out[10] = 0xff; out[11] = 0xe0;                     /* jmp rax */
}

static inline void ps5_route_restore_mapping(const struct ps5_route_env *env, uint64_t text_base, struct ps5_cfi_route *route)
{
    unsigned i;
    if (!route->mapping_changed)
        return;
    for (i = route->entry_count; i > 0; --i)
        env->wr64(route->entries[i - 1].address, route->entries[i - 1].original);
    route->mapping_changed = 0;
    env->sync(text_base);
}

#if 1   /* the blob always routes for real (the host test replaces the environment, not the sequence) */
/* Same sequence the loader uses for its reserved pages: make every level of the landing's mapping writable and clear NX/XOTEXT,
 * synchronize, then read/write the landing by its virtual address. Verify the stock thunk (e9 rel32 -> landing, three int3) and
 * the stock landing (32 x int3) FIRST; on any mismatch nothing is changed. Returns 0 and `route->thunk_va` is what the kernel is
 * given as the callback. Every failure restores the mapping. */
static inline int ps5_cfi_route_install(const struct ps5_route_env *env, uint64_t text_base, unsigned spec_index,
                                        uint64_t handler, struct ps5_cfi_route *route)
{
    const struct ps5_cfi_route_spec *spec;
    uint64_t dmap, thunk, landing;
    uint8_t want[PS5_ROUTE_LANDING_BYTES];
    int32_t rel;
    unsigned i, levels;
    if (!route)
        return 1;
    route->installed = route->mapping_changed = 0;
    route->entry_count = 0;
    if (spec_index >= sizeof(ps5_cfi_route_specs) / sizeof(ps5_cfi_route_specs[0]) || !handler)
        return 1;
    spec = &ps5_cfi_route_specs[spec_index];
    if ((spec->thunk_offset - spec->table_base) % 8 || (spec->thunk_offset - spec->table_base) / 8 >= spec->table_entries)
        return 2;
    thunk = text_base + spec->thunk_offset;
    landing = text_base + spec->landing_offset;
    dmap = ps5_route_dmap_base(env, text_base);
    levels = ps5_route_walk(env, text_base, dmap, landing, route->entries);
    if (!levels)
        return 3;
    route->entry_count = levels;
    /* the jump-table thunks live in readable text (the loader reads its own pairs' thunks the same way) */
    rel = (int32_t)(spec->landing_offset - (spec->thunk_offset + 5));
    if (env->rd8(thunk) != 0xe9 || env->rd8(thunk + 5) != 0xcc || env->rd8(thunk + 6) != 0xcc || env->rd8(thunk + 7) != 0xcc)
        return 4;
    for (i = 0; i < 4; ++i)
        if (env->rd8(thunk + 1 + i) != (uint8_t)((uint32_t)rel >> (8 * i)))
            return 5;
    for (i = 0; i < levels; ++i)
        env->wr64(route->entries[i].address,
                  (route->entries[i].original | PS5_PAGE_WRITABLE) & ~(PS5_PAGE_NX | PS5_PAGE_XOTEXT));
    route->mapping_changed = 1;
    {
        uint64_t seen = env->rd64(route->entries[levels - 1].address);
        if (!(seen & PS5_PAGE_WRITABLE) || (seen & (PS5_PAGE_NX | PS5_PAGE_XOTEXT))) {
            ps5_route_restore_mapping(env, text_base, route);
            return 8;
        }
    }
    env->sync(text_base);
    {   /* stock padding, or OUR OWN stub left by an earlier module instance (a timed-out case keeps its route and the landing
         * outlives the module image): movabs rax, imm64; jmp rax; then int3. Anything else is refused. */
        const int own = env->rd8(landing) == 0x48 && env->rd8(landing + 1) == 0xb8 && env->rd8(landing + 10) == 0xff &&
                        env->rd8(landing + 11) == 0xe0;
        for (i = own ? 12 : 0; i < PS5_ROUTE_LANDING_BYTES; ++i)
            if (env->rd8(landing + i) != 0xcc) {
                ps5_route_restore_mapping(env, text_base, route);
                return 6;                                /* neither stock padding nor our stub: refuse */
            }
    }
    ps5_route_landing_bytes(want, handler);
    for (i = 0; i < PS5_ROUTE_LANDING_BYTES; ++i)
        env->wr8(landing + i, want[i]);
    for (i = 0; i < PS5_ROUTE_LANDING_BYTES; ++i)
        if (env->rd8(landing + i) != want[i]) {
            for (i = 0; i < PS5_ROUTE_LANDING_BYTES; ++i)
                env->wr8(landing + i, 0xcc);
            ps5_route_restore_mapping(env, text_base, route);
            return 7;
        }
    env->sync(text_base);
    route->thunk_va = thunk;
    route->landing_va = landing;
    route->installed = 1;
    return 0;
}

/* Restore the stock padding and the original page-table entries; safe to call when not installed. Non-zero = the landing could
 * not be verified restored (it is then left routed and the mapping untouched). */
static inline int ps5_cfi_route_remove(const struct ps5_route_env *env, uint64_t text_base, struct ps5_cfi_route *route)
{
    unsigned i;
    if (!route || !route->installed)
        return 0;
    for (i = 0; i < PS5_ROUTE_LANDING_BYTES; ++i)
        env->wr8(route->landing_va + i, 0xcc);
    for (i = 0; i < PS5_ROUTE_LANDING_BYTES; ++i)
        if (env->rd8(route->landing_va + i) != 0xcc)
            return 1;
    env->sync(text_base);
    route->installed = 0;
    ps5_route_restore_mapping(env, text_base, route);
    return 0;
}

#endif

/* The real kernel environment (module code runs in the kernel): direct loads/stores through the DMAP alias, and the sync the loader
 * itself uses after text writes (pmap_invalidate_all(kernel_pmap) and the all-core instruction synchronization). */
#if 1
static inline uint64_t ps5_route_k_rd64(uint64_t a) { return *(volatile uint64_t *)(uintptr_t)a; }
static inline uint32_t ps5_route_k_rd32(uint64_t a) { return *(volatile uint32_t *)(uintptr_t)a; }
static inline uint8_t ps5_route_k_rd8(uint64_t a) { return *(volatile uint8_t *)(uintptr_t)a; }
static inline void ps5_route_k_wr8(uint64_t a, uint8_t v) { *(volatile uint8_t *)(uintptr_t)a = v; }
static inline void ps5_route_k_wr64(uint64_t a, uint64_t v) { *(volatile uint64_t *)(uintptr_t)a = v; }
static inline void ps5_route_k_sync(uint64_t text)
{
    ((void (*)(void *))(uintptr_t)(text + PS5_ROUTE_PMAP_INVALIDATE_ALL))((void *)(uintptr_t)(text + PS5_ROUTE_KERNEL_PMAP_OFFSET));
    ((void (*)(void))(uintptr_t)(text + PS5_ROUTE_ALL_CORE_INSTRUCTION))();
}
static const struct ps5_route_env ps5_route_kernel_env = {
    ps5_route_k_rd64, ps5_route_k_rd32, ps5_route_k_rd8, ps5_route_k_wr8, ps5_route_k_wr64, ps5_route_k_sync
};
#endif

#endif

