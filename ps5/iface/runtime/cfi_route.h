#ifndef PS5_IFACE_CFI_ROUTE_H
#define PS5_IFACE_CFI_ROUTE_H

/* CFI-valid kernel->module callback routes, installed by the MODULE from its own entry point (no loader change).
 *
 * The 10.60 kernel range-checks the callee at several indirect-call sites (disassembly of kernel_1060.bin, see
 * ps5/iface/session2-soupcall-wedge.md): the target must be one of the 8-byte `jmp rel32` thunks of a jump table. A free thunk
 * is an entry `e9 rel32 cc cc cc` whose target (the "landing") is 32 bytes of int3. Routing a callback = rewriting that
 * landing to `movabs rax, handler; jmp rax` and handing the kernel the THUNK address instead of the handler. After the case the
 * landing is restored to 32 x int3.
 *
 * The text pages are not writable, so the landing's page-table entries are made writable and
 * NX/XOTEXT-free exactly as the loader does for its reserved pages, then restored: the tables are walked from kernel_pmap
 * (pmap+0x20 = PML4 backing, B1_pmap.md Q7) through the DMAP, DMAP_BASE = 0xffff800000000000 | pml4_slot<<39 | pdpt_slot<<30
 * (uint32 slots at TEXT+0x39b1194 / +0x39b1198).
 * Every raw offset below is relative to the kernel TEXT base, like the survey's data offsets (KNOWN_FACTS 55). */

#include <stdint.h>
#include "../../fw/table/ps5_fw_table.h"
#ifndef PS5_IFACE_FW_TABLE_DECLARED
extern const uint8_t ps5_iface_fw_blob[];
#endif
static inline uint64_t ps5_iface_value(enum ps5_fw_id id);

#define PS5_ROUTE_KERNEL_PMAP_OFFSET      ps5_iface_value(PS5_FW_PS5_DATA_KERNEL_PMAP)
#define PS5_ROUTE_DMAP_PML4_SLOT_OFFSET   ps5_iface_value(PS5_FW_PS5_DATA_DMAP_PML4_IDX)
#define PS5_ROUTE_DMAP_PDPT_SLOT_OFFSET   ps5_iface_value(PS5_FW_PS5_DATA_DMAP_PDP_IDX)
#define PS5_ROUTE_PMAP_ROOT_FIELD         ps5_iface_value(PS5_FW_PS5_OFF_PMAP_PM_PML4)
#define PS5_ROUTE_PMAP_INVALIDATE_ALL     ps5_iface_value(PS5_FW_PS5_FUNC_PMAP_INVALIDATE_ALL)
#define PS5_ROUTE_ALL_CORE_INSTRUCTION    ps5_iface_value(PS5_FW_PS5_FUNC_ALL_CORE_INSTRUCTION)
#define PS5_ROUTE_LANDING_BYTES           32u
#define PS5_ROUTE_PFN_MASK                ps5_iface_value(PS5_FW_PS5_CONST_PFN_MASK)

/* One free thunk per jump table (all unreferenced by any rip-relative/call reference in kernel_1060.bin). */
struct ps5_cfi_route_spec {
    uint64_t table_base, table_entries;   /* the range the kernel checks */
    uint64_t thunk_offset, landing_offset;
};
#define PS5_ROUTE_SPEC_EXT_FREE  0u   /* mbuf ext_free (0x468164) and sv_sendsig (0x5857da, 0x5867f0): table 0x2ae950, 0x41 entries */
#define PS5_ROUTE_SPEC_SOUPCALL  1u   /* socket upcall (0x924555): table 0x2b7670, 0xa5 entries */
#define PS5_ROUTE_SPEC_SYSENT    2u   /* syscall sy_call (0x42d400), thread_create initialize: table 0x2b5980, 0x39c entries */
#define PS5_ROUTE_SPEC_SV_TRAP   3u
#define PS5_ROUTE_SPEC_SV_RETVAL 4u   /* sv_set_syscall_retval (0x42d536): table 0x2b3b30, 0x104 entries; sv_fetch_syscall_args (0x42d096, 0x42d2c7) uses the sysent table */   /* sv_trap (0x42c032): table 0x2bc580, 0x686 entries */
#define PS5_ROUTE_SPEC_COUNT 5u
static inline int ps5_cfi_route_spec_get(unsigned index, struct ps5_cfi_route_spec *out)
{
    static const enum ps5_fw_id route_ids[PS5_ROUTE_SPEC_COUNT] = {
        PS5_FW_PS5_CFI_ROUTE_IFACE_EXT_FREE, PS5_FW_PS5_CFI_ROUTE_IFACE_SOUPCALL,
        PS5_FW_PS5_CFI_ROUTE_IFACE_SYSENT, PS5_FW_PS5_CFI_ROUTE_IFACE_SV_TRAP,
        PS5_FW_PS5_CFI_ROUTE_IFACE_SV_RETVAL
    };
    struct ps5_fw_route route;
    if (index >= PS5_ROUTE_SPEC_COUNT ||
        ps5_fw_table_route(ps5_iface_fw_blob, route_ids[index], &route))
        return -1;
    *out = (struct ps5_cfi_route_spec){
        route.table, route.entries, route.thunk, route.landing
    };
    return 0;
}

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

#define PS5_PAGE_WRITABLE ps5_iface_value(PS5_FW_PS5_CONST_PAGE_WRITABLE)
#define PS5_PAGE_HUGE     ps5_iface_value(PS5_FW_PS5_CONST_PAGE_HUGE)
#define PS5_PAGE_XOTEXT   ps5_iface_value(PS5_FW_PS5_CONST_PAGE_XOTEXT)
#define PS5_PAGE_NX       ps5_iface_value(PS5_FW_PS5_CONST_PAGE_NX)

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

#ifdef PS5_ROUTE_REAL
/* Same sequence the loader uses for its reserved pages: make every level of the landing's mapping writable and clear NX/XOTEXT,
 * synchronize, then read/write the landing by its virtual address. Verify the stock thunk (e9 rel32 -> landing, three int3) and
 * the stock landing (32 x int3) FIRST; on any mismatch nothing is changed. Returns 0 and `route->thunk_va` is what the kernel is
 * given as the callback. Every failure restores the mapping. */
static inline int ps5_cfi_route_install(const struct ps5_route_env *env, uint64_t text_base, unsigned spec_index,
                                        uint64_t handler, struct ps5_cfi_route *route)
{
    struct ps5_cfi_route_spec route_spec;
    const struct ps5_cfi_route_spec *spec = &route_spec;
    uint64_t dmap, thunk, landing;
    uint8_t want[PS5_ROUTE_LANDING_BYTES];
    int32_t rel;
    unsigned i, levels;
    if (!route)
        return 1;
    route->installed = route->mapping_changed = 0;
    route->entry_count = 0;
    if (!handler || ps5_cfi_route_spec_get(spec_index, &route_spec))
        return 1;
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

#else
/* Host builds (no kernel text to rewrite): the identity route, so fixtures see handler == thunk. */
static inline int ps5_cfi_route_install(const struct ps5_route_env *env, uint64_t text_base, unsigned spec_index,
                                        uint64_t handler, struct ps5_cfi_route *route)
{
    (void)env; (void)text_base; (void)spec_index;
    if (!route || !handler)
        return 1;
    route->thunk_va = handler;
    route->installed = 1;
    return 0;
}
static inline int ps5_cfi_route_remove(const struct ps5_route_env *env, uint64_t text_base, struct ps5_cfi_route *route)
{
    (void)env; (void)text_base;
    if (route)
        route->installed = 0;
    return 0;
}
#endif

/* The real kernel environment (module code runs in the kernel): direct loads/stores through the DMAP alias, and the sync the loader
 * itself uses after text writes (pmap_invalidate_all(kernel_pmap) and the all-core instruction synchronization). */
#ifdef PS5_ROUTE_KERNEL_ENV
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

