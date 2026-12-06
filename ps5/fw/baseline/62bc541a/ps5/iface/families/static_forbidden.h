/* See cases/static_forbidden.json for exact per-ID non-execution reasons.
 * No surveyed pointer, layout constant, or forbidden address is executed. */
#ifndef PS5_IFACE_FAMILY_STATIC_FORBIDDEN_H
#define PS5_IFACE_FAMILY_STATIC_FORBIDDEN_H
static uint64_t
ps5_iface_static_forbidden(unsigned index, void *td, const uint64_t uap[6])
{
    (void)index; (void)td; (void)uap;
    return IFACE_WORD(IFACE_STATUS_NOT_IMPLEMENTED, 0, 1);
}
#endif
