#!/usr/bin/env python3
"""Host test of ps5/iface/runtime/cfi_route.h on a fake kernel: the ext_free
landing uses a two-return-PC gate, with byte-zero-last publication and
byte-zero-first teardown; other routes retain their plain stub. The model
faults on unreadable leaves and writes to read-only pages."""
import os
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]

C_SOURCE = r'''
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define PS5_ROUTE_REAL 1
#include "ps5/fw/table/ps5_fw_table.h"
static uint8_t ps5_iface_fw_blob[PS5_FW_TABLE_BYTES_MAX];
#define PS5_IFACE_FW_TABLE_DECLARED 1
static inline uint64_t ps5_iface_value(enum ps5_fw_id id)
{
    return ps5_fw_table_scalar(ps5_iface_fw_blob, id);
}
#include "ps5/iface/runtime/cfi_route.h"

#define TEXT 0xffffffff82000000ULL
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
static unsigned tail_writes, activations, deactivations;
static void wr8(uint64_t va, uint8_t v) {
    *at(va, 1) = v;
    ++writes;
    if (observed_landing && va >= observed_landing && va < observed_landing + PS5_CFI_GATED_BYTES) {
        uint8_t *landing = at(observed_landing, 0);
        if (va == observed_landing) {
            if (v == 0xcc) ++deactivations;
            else { assert(tail_writes == PS5_CFI_GATED_BYTES - 1); ++activations; }
        } else if (!activations || deactivations) {
            ++tail_writes;
        }
        assert(landing[0] == 0xcc || memcmp(landing, observed_stub, PS5_CFI_GATED_BYTES) == 0);
    }
}
static void wr64(uint64_t va, uint64_t v) { memcpy(at(va, 1), &v, 8); }
static void sync_(uint64_t t) { (void)t; ++syncs; }
static const struct ps5_route_env env = {rd64, rd32, rd8, wr8, wr64, sync_};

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
    for (i = 0; i < PS5_ROUTE_SPEC_COUNT; ++i) {
        struct ps5_cfi_route_spec spec;
        assert(ps5_cfi_route_spec_get(i, &spec) == 0);
        const struct ps5_cfi_route_spec *s = &spec;
        uint8_t *th = phys + pa_of(s->thunk_offset), *ld = phys + pa_of(s->landing_offset);
        int32_t rel = (int32_t)(s->landing_offset - (s->thunk_offset + 5));
        assert(s->thunk_offset >= 0x200000 && s->landing_offset < 0x200000);   /* thunk tables above, landings below, as in the kernel */
        th[0] = 0xe9; memcpy(th + 1, &rel, 4); th[5] = th[6] = th[7] = 0xcc;
        memset(ld, 0xcc, i == PS5_ROUTE_SPEC_EXT_FREE ? PS5_CFI_GATED_BYTES : 32);
    }
    writes = syncs = 0;
    observed_landing = 0;
    tail_writes = activations = deactivations = 0;
}

int main(void) {
    const char *path = getenv("PS5_FW_GOLDEN_TABLE");
    FILE *input = path ? fopen(path, "rb") : NULL;
    unsigned i, s;
    struct ps5_route_entry walked[4];
    size_t length = input ? fread(ps5_iface_fw_blob, 1, sizeof(ps5_iface_fw_blob), input) : 0;
    if (input) fclose(input);
    assert(length && ps5_fw_table_validate(ps5_iface_fw_blob, length) == 0);
    build();
    assert(ps5_route_dmap_base(&env, TEXT) == DMAP);
    assert(ps5_route_walk(&env, TEXT, DMAP, TEXT + 0x1624d0, walked) == 3);   /* 2 MiB leaf: three levels */
    assert(ps5_route_walk(&env, TEXT, DMAP, TEXT + 0x2ae988, walked) == 4);   /* 4 KiB leaf: four levels */
    for (s = 0; s < PS5_ROUTE_SPEC_COUNT; ++s) {
        struct ps5_cfi_route_spec spec;
        assert(ps5_cfi_route_spec_get(s, &spec) == 0);
        const struct ps5_cfi_route_spec *sp = &spec;
        struct ps5_cfi_route route;
        uint64_t handler = 0x1122334455667788ULL + s;
        uint8_t *ld, *th, saved_th[8];
        uint64_t pde_before;
        build();
        ld = phys + pa_of(sp->landing_offset);
        th = phys + pa_of(sp->thunk_offset);
        pde_before = entry_at(PD_PA + 8 * ((TEXT >> 21) & 0x1ff));
        memcpy(saved_th, th, 8);
        if (s == PS5_ROUTE_SPEC_EXT_FREE) {
            observed_landing = TEXT + sp->landing_offset;
            assert(ps5_cfi_gated_bytes(observed_stub, observed_landing, handler,
                                       TEXT + ps5_iface_value(PS5_FW_PS5_CFI_RETURN_IFACE_EXT_FREE_0),
                                       TEXT + ps5_iface_value(PS5_FW_PS5_CFI_RETURN_IFACE_EXT_FREE_1)) == 0);
        }
        assert(ps5_cfi_route_install(&env, TEXT, s, handler, &route) == 0);
        assert(route.installed && route.mapping_changed && route.thunk_va == TEXT + sp->thunk_offset);
        if (s == PS5_ROUTE_SPEC_EXT_FREE) {
            assert(activations == 1 && tail_writes == PS5_CFI_GATED_BYTES - 1);
            assert(memcmp(ld, observed_stub, PS5_CFI_GATED_BYTES) == 0);
            assert(ld[40] == 0xcc && ld[14] == 0x74 && ld[26] == 0x75);
        } else {
            assert(ld[0] == 0x48 && ld[1] == 0xb8 && ld[10] == 0xff && ld[11] == 0xe0);
            for (i = 0; i < 8; ++i) assert(ld[2 + i] == (uint8_t)(handler >> (8 * i)));
            for (i = 12; i < 32; ++i) assert(ld[i] == 0xcc);
        }
        assert(memcmp(th, saved_th, 8) == 0);
        {   /* the landing's leaf is writable and no longer XO/NX while routed */
            uint64_t pde = entry_at(PD_PA + 8 * ((TEXT >> 21) & 0x1ff));
            assert((pde & PS5_PAGE_WRITABLE) && !(pde & (PS5_PAGE_XOTEXT | PS5_PAGE_NX)));
        }
        assert(syncs == 2 && writes == (s == PS5_ROUTE_SPEC_EXT_FREE ? PS5_CFI_GATED_BYTES : 32));
        assert(ps5_cfi_route_remove(&env, TEXT, &route) == 0 && !route.installed && !route.mapping_changed);
        for (i = 0; i < (s == PS5_ROUTE_SPEC_EXT_FREE ? PS5_CFI_GATED_BYTES : 32); ++i) assert(ld[i] == 0xcc);
        assert(entry_at(PD_PA + 8 * ((TEXT >> 21) & 0x1ff)) == pde_before);   /* page-table entries restored exactly (XO again) */
        assert(syncs == 4);
        if (s == PS5_ROUTE_SPEC_EXT_FREE) {
            assert(deactivations == 1);
            observed_landing = 0;
        }
        assert(ps5_cfi_route_remove(&env, TEXT, &route) == 0 && syncs == 4);   /* idempotent */
        /* not-stock thunk: refused, nothing written, mapping untouched */
        th[0] = 0xe8;
        assert(ps5_cfi_route_install(&env, TEXT, s, handler, &route) == 4 && !route.mapping_changed);
        assert(entry_at(PD_PA + 8 * ((TEXT >> 21) & 0x1ff)) == pde_before);
        th[0] = 0xe9; th[2] ^= 1;
        assert(ps5_cfi_route_install(&env, TEXT, s, handler, &route) == 5 && !route.mapping_changed);
        th[2] ^= 1;
        {   /* our own stub left behind by an earlier instance is taken over */
            struct ps5_cfi_route leftover;
            uint8_t stub[PS5_CFI_GATED_BYTES];
            if (s == PS5_ROUTE_SPEC_EXT_FREE)
                assert(ps5_cfi_gated_bytes(stub, TEXT + sp->landing_offset, 0xdeadbeefULL,
                                           TEXT + ps5_iface_value(PS5_FW_PS5_CFI_RETURN_IFACE_EXT_FREE_0),
                                           TEXT + ps5_iface_value(PS5_FW_PS5_CFI_RETURN_IFACE_EXT_FREE_1)) == 0);
            else
                ps5_route_landing_bytes(stub, 0xdeadbeefULL);
            memcpy(ld, stub, s == PS5_ROUTE_SPEC_EXT_FREE ? PS5_CFI_GATED_BYTES : 32);
            assert(ps5_cfi_route_install(&env, TEXT, s, handler, &leftover) == 0);
            assert(ps5_cfi_route_remove(&env, TEXT, &leftover) == 0);
            for (i = 0; i < (s == PS5_ROUTE_SPEC_EXT_FREE ? PS5_CFI_GATED_BYTES : 32); ++i) assert(ld[i] == 0xcc);
        }
        /* landing that is not 32 x int3: refused AFTER the mapping was opened, so the mapping must be restored */
        ld[17] = 0x90;
        assert(ps5_cfi_route_install(&env, TEXT, s, handler, &route) == 6 && !route.mapping_changed && !route.installed);
        assert(entry_at(PD_PA + 8 * ((TEXT >> 21) & 0x1ff)) == pde_before);
        assert(ld[17] == 0x90);
    }
    build();
    {   /* unmapped landing page: refuse cleanly, nothing changed */
        struct ps5_cfi_route route;
        set64(PD_PA + 8 * ((TEXT >> 21) & 0x1ff), 0);
        assert(ps5_cfi_route_install(&env, TEXT, 0, 1, &route) == 3 && writes == 0 && !route.mapping_changed);
    }
    build();
    {   /* bad DMAP slot */
        struct ps5_cfi_route route; uint32_t bad = 0x10;
        memcpy(data_area + (TEXT + PS5_ROUTE_DMAP_PML4_SLOT_OFFSET - DATA_BASE), &bad, 4);
        assert(ps5_cfi_route_install(&env, TEXT, 0, 1, &route) == 3);
    }
    return 0;
}
'''


class CfiRouteHost(unittest.TestCase):
    def test_walk_open_mapping_route_restore(self):
        with tempfile.TemporaryDirectory(prefix='ps5-cfi-route-') as tmp:
            source = Path(tmp) / 'test.c'
            binary = Path(tmp) / 'test'
            golden = Path(tmp) / 'golden.bin'
            subprocess.run([os.environ.get('PYTHON', 'python3'),
                            str(ROOT / 'tools/ps5-fw-table-gen.py'),
                            '--golden-table', str(golden)],
                           check=True, timeout=60)
            source.write_text(C_SOURCE)
            subprocess.run([os.environ.get('CC', 'cc'), '-std=c11', '-Wall', '-Wextra', '-Werror', '-I', str(ROOT),
                            str(source), '-o', str(binary)], check=True, timeout=60)
            subprocess.run([str(binary)], check=True, timeout=10,
                           env={**os.environ, 'PS5_FW_GOLDEN_TABLE': str(golden)})


if __name__ == '__main__':
    unittest.main()
