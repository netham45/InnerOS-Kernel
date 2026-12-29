/*
 * ps5_pasid.c - see ps5_pasid.h.  Position independent, no libc, no relocated static initialiser.
 */
#include "ps5_pasid.h"
#include "ps5_risk.h"
#include "lkl_keep.h"

typedef ps5_u64 __attribute__((may_alias)) pasid_u64a;
typedef ps5_u32 __attribute__((may_alias)) pasid_u32a;

static struct ps5_pasid_raw raw;

void ps5_pasid_bind_raw(const struct ps5_pasid_raw *r)
{
    raw = *r;
}

void ps5_pasid_bind(const struct ps5_bases *b)
{
    raw.text = b->text;
    raw.unbind = (void (*)(unsigned))(unsigned long)PS5_PASID_UNBIND_TEXT(b);
}

int lkl_target_pasid_free(void)
{
    ps5_u64 state, off = PS5_PASID_BITMAP_OFF, words = PS5_PASID_WORDS, used = 0, i, v;

    if (raw.text == 0 || words == 0 || words > 8)
        return -1;
    state = *(volatile pasid_u64a *)(unsigned long)(raw.text + PS5_PASID_STATE_GLOBAL);    /* the pointer to the allocator state (0x33ed8f0 on 10.60) */
    if (!PS5_KPTR_OK(state))
        return -1;
    for (i = 0; i < words; i++) {
        v = *(volatile pasid_u64a *)(unsigned long)(state + off + i * 8);
        for (; v; v &= v - 1)
            used++;
    }
    return (int)(words * 64 - used);
}

unsigned lkl_target_vmspace_pasid_drop(void *vmspace)
{
    volatile pasid_u32a *field;
    volatile ps5_u64 *risk;
    unsigned pasid;

    if (vmspace == 0 || raw.unbind == 0)
        return 0;
    field = (volatile pasid_u32a *)((char *)vmspace + PS5_PASID_VM_PMAP + PS5_PASID_PMAP_FIELD);
    pasid = __atomic_exchange_n(field, 0u, __ATOMIC_ACQ_REL);          /* taken, not read: pmap_release must find 0 and never unbind it a second time (that would free a bit another vmspace owns) */
    if (pasid == 0)
        return 0;
    risk = ps5_risk_begin(PS5_RISK_PASID);
    raw.unbind(pasid);
    ps5_risk_end(risk);
    return pasid;
}
