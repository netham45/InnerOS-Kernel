/* ps5_cfi_fake.h - the fake kernel of the CFI route host tests: DMAP slots, kernel_pmap, 4-level page tables (an execute-only 2 MiB leaf for the landings, readable 4 KiB leaves for the thunk tables); faults (assert) on
 * any read of a leaf the model marks unreadable or write to a read-only page.  Shared by tests/ps5_cfi_host.c and tests/ps5_shim_host.c (ROUTE stage). */
#ifndef PS5_CFI_FAKE_H
#define PS5_CFI_FAKE_H
#include <assert.h>
#include <stdint.h>
#include <string.h>
#include "ps5_cfi.h"
#include "ps5_cfi_route.h"

static uint64_t TEXT = 0xffffffff82000000ULL;      /* settable: cfi_fake_build(text) */
#define PML4_SLOT 0x1e0u
#define PDPT_SLOT 0x003u
#define DMAP (0xffff800000000000ULL | ((uint64_t)PML4_SLOT << 39) | ((uint64_t)PDPT_SLOT << 30))
#define DATA_BASE (TEXT + 0x39b0000ULL)
#define PML4_PA 0x100000ULL
#define PDPT_PA 0x101000ULL
#define PD_PA   0x102000ULL
#define PT_PA   0x103000ULL

static uint8_t phys[16u << 20];
static uint8_t data_area[0x80000];

static uint64_t entry_at(uint64_t pa) { uint64_t v; memcpy(&v, phys + pa, 8); return v; }
static void set64(uint64_t pa, uint64_t v) { memcpy(phys + pa, &v, 8); }
/* fake MMU for the text range: translate through the tables; XO or non-present pages fault on read, read-only pages on write */
static uint8_t *text_at(uint64_t va, int write) {
    uint64_t pd = entry_at(PDPT_PA + 8 * ((va >> 30) & 0x1ff));
    uint64_t pde, leaf, pa;
    assert(pd & 1);
    pde = entry_at(PD_PA + 8 * ((va >> 21) & 0x1ff));
    assert(pde & 1);
    if (pde & PS5_PAGE_HUGE) {
        leaf = pde;
        pa = (leaf & 0x000fffffffe00000ULL) | (va & 0x1fffffULL);
    } else {
        leaf = entry_at(PT_PA + 8 * ((va >> 12) & 0x1ff));
        assert(leaf & 1);
        pa = (leaf & PS5_ROUTE_PFN_MASK) | (va & 0xfffULL);
    }
    assert(!(leaf & PS5_PAGE_XOTEXT));              /* test discipline: the model keeps these leaves unreadable so that the sequence never depends on reading them (not a statement about the console) */
    if (write) assert(leaf & PS5_PAGE_WRITABLE);
    return phys + pa;
}
static uint8_t *at(uint64_t va, int write) {
    if (va >= DMAP && va < DMAP + sizeof(phys)) return phys + (va - DMAP);
    if (va >= DATA_BASE && va < DATA_BASE + sizeof(data_area)) return data_area + (va - DATA_BASE);
    return text_at(va, write);
}
static uint64_t rd64(uint64_t va) { uint64_t v; memcpy(&v, at(va, 0), 8); return v; }
static uint32_t rd32(uint64_t va) { uint32_t v; memcpy(&v, at(va, 0), 4); return v; }
static uint8_t rd8(uint64_t va) { return *at(va, 0); }
static unsigned writes, syncs;
static uint64_t observed_landing;
static uint8_t observed_stub[PS5_CFI_GATED_BYTES];
static unsigned observed_tail, observed_activation, observed_deactivation;
/* A stub another core still uses: after every write the code at live_entry leads whole to the old (0x11..) or the new (0x22..) handler. */
static uint64_t live_landing;
static unsigned live_entry, live_seen;
static uint64_t pa_of(uint64_t offset);
static void live_check(void) {
    const uint8_t *ld;
    uint64_t handler;
    unsigned pc = live_entry;
    if (!live_landing) return;
    ld = phys + pa_of(live_landing - TEXT);
    if (ld[pc] == 0xeb) pc += 2 + ld[pc + 1];
    assert(ld[pc] == 0x48 && ld[pc + 1] == 0xb8 && ld[pc + 10] == 0xff && ld[pc + 11] == 0xe0);
    memcpy(&handler, ld + pc + 2, 8);
    assert(handler == 0x1111111111111111ULL || handler == 0x2222222222222222ULL);
    ++live_seen;
}
static void wr8(uint64_t va, uint8_t v) {
    *at(va, 1) = v;
    ++writes;
    live_check();
    if (observed_landing && va >= observed_landing && va < observed_landing + PS5_CFI_GATED_BYTES) {
        uint8_t *landing = at(observed_landing, 0);
        if (va == observed_landing) {
            if (v == 0xcc) {
                assert(landing[0] == 0xcc);
                ++observed_deactivation;
            } else {
                assert(observed_tail == PS5_CFI_GATED_BYTES - 1);
                ++observed_activation;
            }
        } else if (!observed_activation || observed_deactivation) {
            ++observed_tail;
        }
        assert(landing[0] == 0xcc || memcmp(landing, observed_stub, PS5_CFI_GATED_BYTES) == 0);
    }
}
static void wr64(uint64_t va, uint64_t v) {
    if (live_landing && va >= live_landing && va < live_landing + PS5_CFI_GATED_BYTES) assert((va & 63) <= 56);      /* one cache line: never seen half written */
    memcpy(at(va, 1), &v, 8);
    live_check();
}
static void sync_(uint64_t t) { (void)t; ++syncs; }
static const struct ps5_route_env env = {rd64, rd32, rd8, wr8, wr64, sync_};
static struct ps5_bases bases = { 0xffffffff82000000ULL, 0xffffffff82000000ULL };
/* Re-base the fake kernel on `text` (the shim harness uses its own fake text base). */
__attribute__((unused)) static void cfi_fake_rebase(uint64_t text) { TEXT = text; bases.text = bases.data = text; }

/* first 2 MiB of text: one XO 2 MiB leaf at phys 0x400000 (landings); next 2 MiB: readable 4 KiB leaves from phys 0x800000 (thunks) */
static uint64_t pa_of(uint64_t off) { return off < 0x200000 ? 0x400000 + off : 0x800000 + (off - 0x200000); }
#define HUGE_LEAF (0x400000ULL | PS5_PAGE_HUGE | 1 | PS5_PAGE_XOTEXT | PS5_PAGE_NX)

static void build(void) {
    uint32_t s1 = PML4_SLOT, s2 = PDPT_SLOT;
    uint64_t root = DMAP + PML4_PA, t = TEXT;
    unsigned i;
    memset(phys, 0, sizeof(phys));
    memset(data_area, 0, sizeof(data_area));
    memcpy(data_area + (TEXT + PS5_ROUTE_DMAP_PML4_SLOT_OFFSET - DATA_BASE), &s1, 4);
    memcpy(data_area + (TEXT + PS5_ROUTE_DMAP_PDPT_SLOT_OFFSET - DATA_BASE), &s2, 4);
    memcpy(data_area + (TEXT + PS5_ROUTE_KERNEL_PMAP_OFFSET + PS5_ROUTE_PMAP_ROOT_FIELD - DATA_BASE), &root, 8);
    set64(PML4_PA + 8 * ((t >> 39) & 0x1ff), PDPT_PA | 1);
    set64(PDPT_PA + 8 * ((t >> 30) & 0x1ff), PD_PA | 1);
    set64(PD_PA + 8 * ((t >> 21) & 0x1ff), HUGE_LEAF);
    set64(PD_PA + 8 * (((t >> 21) & 0x1ff) + 1), PT_PA | 1);
    for (i = 0; i < 512; ++i) set64(PT_PA + 8 * i, (0x800000ULL + 0x1000ULL * i) | 1 | PS5_PAGE_NX);
    for (i = 0; i < sizeof(ps5_cfi_route_specs) / sizeof(ps5_cfi_route_specs[0]); ++i) {
        const struct ps5_cfi_route_spec *s = &ps5_cfi_route_specs[i];
        uint8_t *th = phys + pa_of(s->thunk_offset), *ld = phys + pa_of(s->landing_offset);
        int32_t rel = (int32_t)(s->landing_offset - (s->thunk_offset + 5));
        assert(s->thunk_offset >= 0x200000 && s->landing_offset < 0x200000);   /* thunk tables above, landings below, as in the kernel */
        th[0] = 0xe9; memcpy(th + 1, &rel, 4); th[5] = th[6] = th[7] = 0xcc;
        memset(ld, 0xcc, i == PS5_ROUTE_SENDSIG ? PS5_CFI_GATED_BYTES : 32);
    }
    writes = syncs = 0;
}



#endif
