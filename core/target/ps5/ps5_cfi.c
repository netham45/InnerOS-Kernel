/*
 * ps5_cfi.c - see ps5_cfi.h.  Position independent, no libc; the only state is the per-id route records (bss).
 */
#include "ps5_cfi.h"
#include "ps5_cfi_route.h"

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

int ps5_cfi_verify_landing(const struct ps5_bases *b, unsigned id, ps5_u64 handler, int routed)
{
    const struct ps5_cfi_route_spec *sp;
    uint8_t want[PS5_ROUTE_LANDING_BYTES];
    unsigned i;
    int32_t rel;

    if (id >= PS5_ROUTE_COUNT)
        return 1;
    sp = &ps5_cfi_route_specs[id];
    if (!!(routed_mask & (1u << id)) != !!routed)
        return 2;
    if (routed) {
        /* the landing's mapping is open (writable, readable) while the route is installed */
        ps5_route_landing_bytes(want, handler);
        for (i = 0; i < PS5_ROUTE_LANDING_BYTES; i++)
            if (env->rd8(b->text + sp->landing_offset + i) != want[i])
                return 3;
        return 0;
    }
    /* Removed: the landing page is not read here after the removal (the removal itself verified the 32 int3 before restoring the mapping).
     * What can be read is the thunk: it was never written and must still be `e9 rel32 cc cc cc`. */
    rel = (int32_t)(sp->landing_offset - (sp->thunk_offset + 5));
    if (env->rd8(b->text + sp->thunk_offset) != 0xe9)
        return 4;
    for (i = 0; i < 4; i++)
        if (env->rd8(b->text + sp->thunk_offset + 1 + i) != (uint8_t)((uint32_t)rel >> (8 * i)))
            return 5;
    for (i = 5; i < 8; i++)
        if (env->rd8(b->text + sp->thunk_offset + i) != 0xcc)
            return 6;
    return 0;
}
