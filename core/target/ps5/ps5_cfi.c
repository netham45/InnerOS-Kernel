/*
 * ps5_cfi.c - see ps5_cfi.h.  Position independent, no libc; the only state is the per-id route records (bss).
 */
#include "ps5_cfi.h"
#include "ps5_cfi_route.h"
#include "ps5_fw.h"

struct ps5_cfi_route_spec ps5_cfi_route_specs[PS5_ROUTE_COUNT];

void ps5_cfi_bind_specs(void)
{
    static const enum ps5_fw_id ids[PS5_ROUTE_COUNT] = {
        PS5_FW_PS5_CFI_ROUTE_CORE_SYSCALL, PS5_FW_PS5_CFI_ROUTE_CORE_FETCH,
        PS5_FW_PS5_CFI_ROUTE_CORE_TRAP, PS5_FW_PS5_CFI_ROUTE_CORE_RETVAL,
        PS5_FW_PS5_CFI_ROUTE_CORE_SENDSIG, PS5_FW_PS5_CFI_ROUTE_CORE_DISPATCH,
        PS5_FW_PS5_CFI_ROUTE_CORE_UPCALL,
    };
    for (unsigned i = 0; i < PS5_ROUTE_COUNT; ++i)
        ps5_fw_route(ids[i], &ps5_cfi_route_specs[i]);
}

static struct ps5_cfi_route routes[PS5_ROUTE_COUNT];
static unsigned routed_mask;
static unsigned char order[PS5_ROUTE_COUNT];     /* install order: routes that share a page-table entry must be removed newest first (each remembers the entries as it found them) */
static unsigned norder;
static const struct ps5_route_env *env = &ps5_route_kernel_env;

void ps5_cfi_set_env(const struct ps5_route_env *e)
{
    env = e ? e : &ps5_route_kernel_env;
}

unsigned ps5_cfi_routed(void)
{
    return routed_mask;
}

ps5_u64 ps5_cfi_thunk(unsigned id)
{
    return id < PS5_ROUTE_COUNT && (routed_mask & (1u << id)) ? routes[id].thunk_va : 0;
}

int ps5_cfi_route(const struct ps5_bases *b, unsigned id, ps5_u64 handler)
{
    int rc;

    if (id >= PS5_ROUTE_COUNT || !handler)
        return 1;
    if (routed_mask & (1u << id))
        return 10;                  /* already routed: removing it out of order would restore a page-table entry that a later route still needs open */
    rc = ps5_cfi_route_install(env, b->text, id, handler, &routes[id]);
    if (rc == 0) {
        routed_mask |= 1u << id;
        order[norder++] = (unsigned char)id;
    }
    return rc;
}

unsigned ps5_cfi_remove_all(const struct ps5_bases *b)
{
    unsigned failed = 0;

    while (norder > 0) {
        const unsigned id = order[norder - 1];

        if (ps5_cfi_route_remove(env, b->text, &routes[id])) {
            failed++;               /* stays routed and on the stack: a retry may succeed, nothing older may be restored under it */
            break;
        }
        routed_mask &= ~(1u << id);
        norder--;
    }
    return failed ? norder : 0;
}

unsigned ps5_cfi_remove_own(const struct ps5_bases *b, ps5_u64 image, ps5_u64 size)
{
    for (; norder > 0; norder--) {
        const unsigned id = order[norder - 1], at = id == PS5_ROUTE_SENDSIG ? 30u : 2u;     /* the movabs operand of the stub (ps5_cfi_gated_bytes, ps5_route_landing_bytes) */
        struct ps5_cfi_route *r = &routes[id];
        ps5_u64 handler = 0;
        unsigned i;

        for (i = 0; i < 8; i++)
            handler |= (ps5_u64)env->rd8(r->landing_va + at + i) << (8 * i);
        r->mapping_changed = 0;
        if (handler - image < size && ps5_cfi_route_remove(env, b->text, r))
            return norder;
        r->installed = 0;
        routed_mask &= ~(1u << id);
    }
    return 0;
}

int ps5_cfi_verify_landing(const struct ps5_bases *b, unsigned id, ps5_u64 handler, int routed)
{
    const struct ps5_cfi_route_spec *sp;
    uint8_t want[PS5_CFI_GATED_BYTES];
    unsigned i;
    ps5_u32 length;
    const ps5_u8 *stock;

    if (id >= PS5_ROUTE_COUNT)
        return 1;
    sp = &ps5_cfi_route_specs[id];
    if (!!(routed_mask & (1u << id)) != !!routed)
        return 2;
    if (routed) {
        unsigned bytes = id == PS5_ROUTE_SENDSIG ? PS5_CFI_GATED_BYTES : PS5_ROUTE_LANDING_BYTES;
        /* the landing's mapping is open (writable, readable) while the route is installed */
        if (id == PS5_ROUTE_SENDSIG) {
            if (ps5_cfi_gated_bytes(want, b->text + sp->landing_offset, handler,
                                    b->text + ps5_fw(PS5_FW_PS5_CFI_RETURN_CORE_SENDSIG_0),
                                    b->text + ps5_fw(PS5_FW_PS5_CFI_RETURN_CORE_SENDSIG_1)))
                return 3;
        } else {
            ps5_route_landing_bytes(want, handler);
        }
        for (i = 0; i < bytes; i++)
            if (env->rd8(b->text + sp->landing_offset + i) != want[i])
                return 3;
        return 0;
    }
    /* Removed: the landing mapping is execute-only; verify the stock thunk. */
    stock = ps5_fw_bytes(ps5_cfi_thunk_bytes_id(id), &length);
    for (i = 0; i < length; ++i)
        if (env->rd8(b->text + sp->thunk_offset + i) != stock[i])
            return i < 5 ? 5 : 6;
    return 0;
}
