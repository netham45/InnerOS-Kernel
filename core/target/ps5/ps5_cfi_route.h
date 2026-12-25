/*
 * ps5_cfi_route.h - CFI-valid kernel->core callback routes, installed by the BLOB from its own entry (no loader change).
 *
 * Port of ps5/iface/runtime/cfi_route.h (the mapping/sync sequence is console-proven).
 * The kernel range-checks callbacks against eight-byte `e9 rel32 cc cc cc` thunks.
 * The core rewrites a verified int3 landing and hands the kernel the unchanged thunk.
 * Non-sendsig routes retain the original 12-byte movabs/jmp stub and unreferenced
 * thunks. Sendsig always uses a two-return-PC gate, including on 10.60; its 64-byte
 * landing admits only the two guarded sv_sendsig dispatcher calls and traps others.
 * The page-table mapping and synchronization follow the loader's existing sequence.
 * All firmware offsets are relative to the kernel TEXT base (KNOWN_FACTS 55).
 * The core and interface thunks differ on 10.60, but on 13.60 they borrow the one
 * sendsig-class thunk in separate module lifetimes, never while both installed.
 */
#ifndef PS5_CFI_ROUTE_H
#define PS5_CFI_ROUTE_H

#include <stdint.h>
#include "ps5_fw.h"
#include "../../../ps5/fw/table/cfi_gated_landing.h"

#define PS5_ROUTE_KERNEL_PMAP_OFFSET      ps5_fw(PS5_FW_PS5_DATA_KERNEL_PMAP)
#define PS5_ROUTE_DMAP_PML4_SLOT_OFFSET   ps5_fw(PS5_FW_PS5_DATA_DMAP_PML4_IDX)
#define PS5_ROUTE_DMAP_PDPT_SLOT_OFFSET   ps5_fw(PS5_FW_PS5_DATA_DMAP_PDP_IDX)
#define PS5_ROUTE_PMAP_ROOT_FIELD         ps5_fw(PS5_FW_PS5_OFF_PMAP_PM_PML4)
#define PS5_ROUTE_PMAP_INVALIDATE_ALL     ps5_fw(PS5_FW_PS5_FUNC_PMAP_INVALIDATE_ALL)
#define PS5_ROUTE_ALL_CORE_INSTRUCTION    ps5_fw(PS5_FW_PS5_FUNC_ALL_CORE_INSTRUCTION)
#define PS5_ROUTE_LANDING_BYTES           32u
#define PS5_ROUTE_PFN_MASK                ps5_fw(PS5_FW_PS5_CONST_PFN_MASK)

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
extern struct ps5_cfi_route_spec ps5_cfi_route_specs[PS5_ROUTE_COUNT];
void ps5_cfi_bind_specs(void);
static inline enum ps5_fw_id ps5_cfi_thunk_bytes_id(unsigned index)
{
    static const enum ps5_fw_id ids[PS5_ROUTE_COUNT] = {
        PS5_FW_PS5_BYTES_CFI_THUNK_SYSCALL, PS5_FW_PS5_BYTES_CFI_THUNK_FETCH,
        PS5_FW_PS5_BYTES_CFI_THUNK_TRAP, PS5_FW_PS5_BYTES_CFI_THUNK_RETVAL,
        PS5_FW_PS5_BYTES_CFI_THUNK_SENDSIG, PS5_FW_PS5_BYTES_CFI_THUNK_DISPATCH,
        PS5_FW_PS5_BYTES_CFI_THUNK_UPCALL,
    };
    return ids[index];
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

#define PS5_PAGE_WRITABLE ps5_fw(PS5_FW_PS5_CONST_PAGE_WRITABLE)
#define PS5_PAGE_HUGE     ps5_fw(PS5_FW_PS5_CONST_PAGE_HUGE)
#define PS5_PAGE_XOTEXT   ps5_fw(PS5_FW_PS5_CONST_PAGE_XOTEXT)
#define PS5_PAGE_NX       ps5_fw(PS5_FW_PS5_CONST_PAGE_NX)

struct ps5_route_entry { uint64_t address, original; };
struct ps5_cfi_route {
    uint64_t thunk_va, landing_va;
    struct ps5_route_entry entries[4];               /* the page-table entries of the landing's mapping, as found */
    unsigned entry_count, landing_bytes;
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
    ps5_u32 stock_len;
    const ps5_u8 *stock = ps5_fw_bytes(PS5_FW_PS5_BYTES_CFI_LANDING_STOCK, &stock_len);
    for (i = 0; i < PS5_ROUTE_LANDING_BYTES; ++i)
        out[i] = stock[i];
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

/* Give a stub in use another handler (its 8 bytes at landing + at).  Inside one cache line one store does it.  The gate's address
 * can lie across two (10.60: landing 0xec420): its movabs then first becomes a jump over it, to the same code with the new address in
 * the unused bytes 44-55, and comes back when the address is whole.  landing is 16-byte aligned, so each switch is one aligned store. */
static inline void ps5_route_swap_handler(const struct ps5_route_env *env, uint64_t text_base, uint64_t landing, unsigned at, uint64_t handler)
{
    static const uint8_t code[4] = {0x48, 0xb8, 0xff, 0xe0};               /* movabs rax, ..; jmp rax */
    uint64_t word;
    unsigned i;
    if (((landing + at) & 63) <= 56) {
        env->wr64(landing + at, handler);
        return;
    }
    for (i = 0; i < 12; ++i)
        env->wr8(landing + 44 + i, i < 2 ? code[i] : i < 10 ? (uint8_t)(handler >> (8 * (i - 2))) : code[i - 8]);
    env->sync(text_base);
    word = env->rd64(landing + 24);
    env->wr64(landing + 24, (word & ~0xffff00000000ULL) | 0x0eeb00000000ULL);      /* bytes 28-29: jmp to 44 */
    env->sync(text_base);
    for (i = 0; i < 8; ++i)
        env->wr8(landing + 30 + i, (uint8_t)(handler >> (8 * i)));
    env->sync(text_base);
    word = env->rd64(landing + 24);
    env->wr64(landing + 24, (word & ~0xffff00000000ULL) | 0xb84800000000ULL);      /* movabs again */
    env->sync(text_base);
    for (i = 0; i < 12; ++i)
        env->wr8(landing + 44 + i, 0xcc);
}

#if 1   /* the blob always routes for real (the host test replaces the environment, not the sequence) */
/* Open the landing mapping using the loader's permission/synchronization sequence.
 * Verify the thunk and all 32/64 stock int3 bytes (or our exact prior stub)
 * before touching text. */
static inline int ps5_cfi_route_install(const struct ps5_route_env *env, uint64_t text_base, unsigned spec_index,
                                        uint64_t handler, struct ps5_cfi_route *route)
{
    const struct ps5_cfi_route_spec *spec;
    uint64_t dmap, thunk, landing;
    uint8_t want[PS5_CFI_GATED_BYTES], current[PS5_CFI_GATED_BYTES];
    const ps5_u8 *stock_thunk, *stock_landing;
    ps5_u32 thunk_len, landing_len;
    unsigned i, levels, bytes;
    int gated = spec_index == PS5_ROUTE_SENDSIG, own = 0;
    const unsigned handler_at = gated ? 30 : 2;
    if (!route)
        return 1;
    route->installed = route->mapping_changed = 0;
    route->entry_count = 0;
    if (spec_index >= sizeof(ps5_cfi_route_specs) / sizeof(ps5_cfi_route_specs[0]) || !handler)
        return 1;
    spec = &ps5_cfi_route_specs[spec_index];
    bytes = gated ? PS5_CFI_GATED_BYTES : PS5_ROUTE_LANDING_BYTES;
    if (gated && ps5_cfi_gated_bytes(want, text_base + spec->landing_offset, handler,
                                     text_base + ps5_fw(PS5_FW_PS5_CFI_RETURN_CORE_SENDSIG_0),
                                     text_base + ps5_fw(PS5_FW_PS5_CFI_RETURN_CORE_SENDSIG_1)))
        return 2;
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
    stock_thunk = ps5_fw_bytes(ps5_cfi_thunk_bytes_id(spec_index), &thunk_len);
    for (i = 0; i < thunk_len; ++i)
        if (env->rd8(thunk + i) != stock_thunk[i])
            return (i == 0 || i >= 5) ? 4 : 5;
    stock_landing = ps5_fw_bytes(PS5_FW_PS5_BYTES_CFI_LANDING_STOCK, &landing_len);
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
    /* Verify the entire borrowed landing, including the extra int3 padding
     * needed by the two-site gate. Do not accept an unknown previous writer. */
    if (landing_len != PS5_ROUTE_LANDING_BYTES) {
        ps5_route_restore_mapping(env, text_base, route);
        return 6;
    }
    for (i = 0; i < bytes; ++i)
        current[i] = env->rd8(landing + i);
    if (gated) {
        own = ps5_cfi_gated_own(current, want);
    } else {
        own = current[0] == 0x48 && current[1] == 0xb8 &&
              current[10] == 0xff && current[11] == 0xe0;
        if (own)
            for (i = 12; i < bytes; ++i)
                if (current[i] != stock_landing[i]) own = 0;
    }
    if (!own)
        for (i = 0; i < bytes; ++i)
            if (current[i] != (i < landing_len ? stock_landing[i] : 0xcc)) {
                ps5_route_restore_mapping(env, text_base, route);
                return 6;
            }
    if (!gated)
        ps5_route_landing_bytes(want, handler);
    /* An own stub may belong to a core that was left running beside this one, whose processes still come through it: it must be
     * whole at every moment.  Only the handler address differs, so replace just that. */
    if (own) {
        ps5_route_swap_handler(env, text_base, landing, handler_at, handler);
    } else {
        for (i = 1; i < bytes; ++i)
            env->wr8(landing + i, want[i]);
    }
    for (i = 1; i < bytes; ++i)
        if (env->rd8(landing + i) != want[i])
            break;
    if (i != bytes) {
        env->wr8(landing, 0xcc);
        for (i = 1; i < bytes; ++i)
            env->wr8(landing + i, i < landing_len ? stock_landing[i] : 0xcc);
        ps5_route_restore_mapping(env, text_base, route);
        return 7;
    }
    env->wr8(landing, want[0]);
    if (env->rd8(landing) != want[0]) {
        env->wr8(landing, 0xcc);
        for (i = 1; i < bytes; ++i)
            env->wr8(landing + i, i < landing_len ? stock_landing[i] : 0xcc);
        ps5_route_restore_mapping(env, text_base, route);
        return 7;
    }
    env->sync(text_base);
    route->thunk_va = thunk;
    route->landing_va = landing;
    route->installed = 1;
    route->landing_bytes = bytes;
    return 0;
}

/* Restore the stock padding and the original page-table entries; safe to call when not installed. Non-zero = the landing could
 * not be verified restored (it is then left routed and the mapping untouched). */
static inline int ps5_cfi_route_remove(const struct ps5_route_env *env, uint64_t text_base, struct ps5_cfi_route *route)
{
    unsigned i;
    if (!route || !route->installed)
        return 0;
    {
        ps5_u32 len;
        const ps5_u8 *stock = ps5_fw_bytes(PS5_FW_PS5_BYTES_CFI_LANDING_STOCK, &len);
        env->wr8(route->landing_va, 0xcc);
        for (i = 1; i < route->landing_bytes; ++i)
            env->wr8(route->landing_va + i, i < len ? stock[i] : 0xcc);
        for (i = 0; i < route->landing_bytes; ++i)
            if (env->rd8(route->landing_va + i) != (i < len ? stock[i] : 0xcc))
                return 1;
    }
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
/* xchg is locked: a handler address in the middle of a stub is never seen half written */
static inline void ps5_route_k_wr64(uint64_t a, uint64_t v) { __asm__ __volatile__("xchgq %0, %1" : "+r"(v), "+m"(*(volatile uint64_t *)(uintptr_t)a)); }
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

