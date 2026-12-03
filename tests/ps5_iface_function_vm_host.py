#!/usr/bin/env python3
"""Offline function_vm contract checks; never connects to or claims a PS5 run."""
import copy
import importlib.util
import json
import re
from pathlib import Path
import subprocess
import tempfile
import unittest
from ps5_iface_fw_fixture import golden_preamble

ROOT = Path(__file__).resolve().parents[1]
FAMILY = 'function_vm'


class FamilyHostTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.document = json.loads((ROOT / f'ps5/iface/cases/{FAMILY}.json').read_text())
        table = json.loads((ROOT / 'ps5/iface/ps5_bindings.json').read_text())
        cls.records = {r['id']: r for r in table['records']}
        cls.records.update({'helpers.' + name: dict(record, id='helpers.' + name, runnable_index=None)
                            for name, record in table['helpers'].items()})
        cls.ids = json.loads((ROOT / 'tests/fixtures/ps5-family-split-1.json').read_text())['families'][FAMILY]['ids']
        spec = importlib.util.spec_from_file_location(
            'family_catalog', ROOT / 'tools/lkl-ifacetest/ps5_catalog.py')
        cls.catalog = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(cls.catalog)

    def declarations(self, document, records=None):
        with tempfile.TemporaryDirectory(prefix=f'ps5-{FAMILY}-manifest-') as tmp:
            (Path(tmp) / f'{FAMILY}.json').write_text(json.dumps(document))
            return self.catalog._family_cases(Path(tmp), records or self.records,
                                              list(self.records))

    def test_exact_assignment_and_ownership(self):
        cases = self.document['cases']
        self.assertEqual(self.document['family'], FAMILY)
        self.assertEqual(self.document['firmware'], '10.60')
        self.assertEqual([c['id'] for c in cases], self.ids)
        self.assertEqual(len({c['id'] for c in cases}), len(self.ids))
        declarations = self.declarations(self.document)
        for case in cases:
            record = self.records[case['id']]
            self.assertEqual(case['kind'], record['kind'])
            self.assertEqual(record['status'], 'proven')
            for key in ('address', 'address_space', 'function', 'prototype', 'offset', 'value'):
                if record.get(key) is not None:
                    self.assertEqual(case['binding'][key], record[key])
            for key in ('native_fixture', 'invariant', 'setup', 'cleanup'):
                self.assertTrue(case[key].strip())
            self.assertTrue((ROOT / case['native_fixture'].split(':', 1)[0]).is_file())
            if case['execution'] == 'NOT_IMPLEMENTED':
                self.assertTrue(case['reason'].strip())
                self.assertTrue(case['prerequisite_ids'])
                for prerequisite in case['prerequisite_ids']:
                    self.assertEqual(self.records[prerequisite]['status'], 'unproven')
                    self.assertIn(prerequisite, case['reason'])
                self.assertEqual(declarations[case['id']]['kind'], 'family_ni')
            else:
                self.assertIn(case['execution'], ('call', 'live_object'))
                self.assertIsNotNone(declarations[case['id']])
                self.assertEqual(case['kernel_callbacks'], [])
                self.assertEqual(case['runtime_owner'], 'SELF')
                for support in case.get('supporting_bindings', []):
                    self.assertEqual(self.records[support]['status'], 'proven')

    def test_bad_binding_rejected(self):
        changed = copy.deepcopy(self.document)
        case = changed['cases'][0]
        key = 'address' if case['binding'].get('address') else 'offset'
        original = case['binding'][key]
        case['binding'][key] = hex(int(original, 16) + 16) if key == 'address' else original + 8
        with self.assertRaisesRegex(ValueError, 'differs from typed'):
            self.declarations(changed)

    def test_exec_forbidden_rejected(self):
        changed = copy.deepcopy(self.document)
        case = next((c for c in changed['cases'] if c['execution'] == 'call'), changed['cases'][0])
        case['execution'] = 'call' if case['binding'].get('address') else 'live_object'
        case['macro'] = 'PS5_CASE_HOST_FORBIDDEN_PROBE'
        records = copy.deepcopy(self.records)
        records[case['id']]['exec_forbidden'] = True
        with self.assertRaisesRegex(ValueError, 'execution-forbidden'):
            self.declarations(changed, records)

    def test_unproven_support_rejected(self):
        case = next(c for c in self.document['cases']
                    if c['execution'] in ('call', 'live_object') and c.get('supporting_bindings'))
        records = copy.deepcopy(self.records)
        records[case['supporting_bindings'][0]]['status'] = 'unproven'
        with self.assertRaisesRegex(ValueError, 'unproven or execution-forbidden supporting dependency'):
            self.declarations(self.document, records)

    def test_module_callback_rejected(self):
        changed = copy.deepcopy(self.document)
        case = next(c for c in changed['cases'] if c['execution'] in ('call', 'live_object'))
        case['kernel_callbacks'] = ['module_handler']
        with self.assertRaisesRegex(ValueError, 'final phase'):
            self.declarations(changed)

    def test_family_c_body(self):
        source = r"""
#define _GNU_SOURCE 1
#include <assert.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <asm/prctl.h>
#include <sys/syscall.h>
#include <unistd.h>
#define IFACE_STATUS_PASS 1u
#define IFACE_STATUS_FAIL 2u
#define IFACE_STATUS_NOT_IMPLEMENTED 3u
#define IFACE_WORD(s,c,f) (((uint64_t)(s)<<32)|((uint64_t)(c)<<16)|(f))
struct iface_checks { unsigned count, failed; };
static void iface_observe(void *td, uint64_t value) __attribute__((unused)); static void iface_observe(void *td, uint64_t value) { (void)td; (void)value; } static int iface_check(struct iface_checks *ctx, int valid, const char *message)
{
    (void)message;
    ++ctx->count;
    ctx->failed += !valid;
    return valid;
}
static uint64_t result_from_checks(struct iface_checks ctx)
{
    return IFACE_WORD(ctx.failed ? IFACE_STATUS_FAIL : IFACE_STATUS_PASS,
                      ctx.count, ctx.failed);
}
#include "kmod/lkl_ifacetest/iface_shared_cases.h"
__CASE_MACROS__
#include "ps5/iface/families/function_vm.h"

static unsigned lookup_count, reserve_count, mapping_count, retire_count;
static struct vm_page *expected_page;
static struct vmspace *released_vm;
static uint64_t last_pa;
static struct vm_page *host_phys_to_page(uint64_t pa)
{
    ++lookup_count;
    last_pa = pa;
    return expected_page;
}
static uint64_t host_reserve(uint64_t size)
{
    (void)size;
    ++reserve_count;
    return 0;
}
static void host_qenter(uint64_t va, struct vm_page **pages, int count)
{
    (void)va; (void)pages; (void)count;
    ++mapping_count;
}
static void host_page_lock(volatile uintptr_t *stripe, int flags, const char *name, int line)
{
    uintptr_t owner;
    (void)flags; (void)name; (void)line;
    __asm__ volatile("movq %%gs:0, %0" : "=r"(owner));
    *stripe = owner;
}
static void host_page_unlock(volatile uintptr_t *stripe, int flags, const char *name, int line)
{
    (void)flags; (void)name; (void)line;
    *stripe = 0;
}
static int host_page_unwire(struct vm_page *page, uint8_t queue)
{
    assert(page == expected_page && queue == 0xff);
    *(volatile uint32_t *)((uint8_t *)page +
        PS5_BINDING_LOADER_VM_PAGE_WIRED_FIELD_OFFSET) = 0;
    return 1;
}
static void host_page_free(struct vm_page *page)
{
    assert(page == expected_page);
    ++retire_count;
}
static void host_vm_release(struct vmspace *held)
{
    released_vm = held;
}

int main(void)
{
    struct iface_checks checks = {0, 0};
    uint8_t *owned = calloc(1, PS5_VM_PAGE_SIZE);
    uint64_t pte[4];
    assert(owned != NULL);
    ps5_vm_pattern(&checks, owned, PS5_VM_PAGE_SIZE, 1);
    assert(checks.count == 2 && checks.failed == 0);
    checks.count = checks.failed = 0;
    ps5_vm_pattern(&checks, owned, PS5_VM_PAGE_SIZE, 1);
    assert(checks.count == 2 && checks.failed == 1);
    free(owned);
    for (unsigned n = 0; n < 4; ++n) pte[n] = 0x8000u + n * 0x1000u + 3;
    assert(ps5_vm_pte_group(pte, 0x8000, 1));
    pte[2] ^= 0x1000;
    assert(!ps5_vm_pte_group(pte, 0x8000, 1));
    pte[2] ^= 0x1000;
    for (unsigned n = 0; n < 4; ++n) pte[n] &= ~2ULL;
    assert(ps5_vm_pte_group(pte, 0x8000, 2));
    assert(!ps5_vm_pte_group(pte, 0x8000, 1));
    for (unsigned n = 0; n < 4; ++n) pte[n] = 0;
    assert(ps5_vm_pte_group(pte, 0x8000, 0));
    pte[3] = 1;
    assert(!ps5_vm_pte_group(pte, 0x8000, 0));
    assert(ps5_vm_pte_address(0xffff800000004000ULL, 0) == NULL);
    assert(ps5_vm_pte_address(0xffff800000004000ULL, 0x100) != NULL);
    (void)ps5_iface_function_vm;
    struct ps5_vm_api api = {0};
    uint64_t descriptor[16] = {0}, observed_pa = 0;
    volatile uintptr_t stripe = 0;
    uintptr_t fake_gs[1] = {0xffff800000004000ULL};
    struct vmspace *vm = (struct vmspace *)(uintptr_t)0xffff800000008000ULL;
    struct vmspace *other = (struct vmspace *)(uintptr_t)0xffff80000000c000ULL;
    assert(syscall(SYS_arch_prctl, ARCH_SET_GS, fake_gs) == 0);
    expected_page = (struct vm_page *)descriptor;
    api.phys_to_page = host_phys_to_page;
    api.reserve = host_reserve;
    api.qenter = host_qenter;
    api.lock = host_page_lock;
    api.unlock = host_page_unlock;
    api.unwire = host_page_unwire;
    api.page_free = host_page_free;
    descriptor[PS5_BINDING_KABI_OFFSET_VM_PAGE_PHYS_ADDR_FIELD_OFFSET / 8] = 0x8000;
    *(uint32_t *)((uint8_t *)descriptor +
        PS5_BINDING_LOADER_VM_PAGE_WIRED_FIELD_OFFSET) = 1;
    descriptor[7] = 0x8001;
    checks = (struct iface_checks){0, 0};
    assert(!ps5_vm_page_preflight(&checks, &api, expected_page, 7 * 8,
        &stripe, PS5_BINDING_LOADER_VM_PAGE_WIRED_FIELD_OFFSET, &observed_pa));
    assert(checks.failed == 1 && lookup_count == 0 && reserve_count == 0 &&
           mapping_count == 0 && retire_count == 1 && stripe == 0);
    descriptor[7] = 0xc000; /* Aligned but not the descriptor's owned PA. */
    *(uint32_t *)((uint8_t *)descriptor +
        PS5_BINDING_LOADER_VM_PAGE_WIRED_FIELD_OFFSET) = 1;
    checks = (struct iface_checks){0, 0};
    assert(!ps5_vm_page_preflight(&checks, &api, expected_page, 7 * 8,
        &stripe, PS5_BINDING_LOADER_VM_PAGE_WIRED_FIELD_OFFSET, &observed_pa));
    assert(checks.failed == 1 && lookup_count == 0 && reserve_count == 0 &&
           mapping_count == 0 && retire_count == 2 && stripe == 0);
    *(uint32_t *)((uint8_t *)descriptor +
        PS5_BINDING_LOADER_VM_PAGE_WIRED_FIELD_OFFSET) = 1;
    checks = (struct iface_checks){0, 0};
    assert(ps5_vm_page_preflight(&checks, &api, expected_page,
        PS5_BINDING_KABI_OFFSET_VM_PAGE_PHYS_ADDR_FIELD_OFFSET, &stripe,
        PS5_BINDING_LOADER_VM_PAGE_WIRED_FIELD_OFFSET, &observed_pa));
    assert(checks.failed == 0 && lookup_count == 1 && last_pa == 0x8000);
    ps5_vm_retire_page(&checks, &api, expected_page, &stripe,
                       PS5_BINDING_LOADER_VM_PAGE_WIRED_FIELD_OFFSET);
    assert(checks.failed == 0 && retire_count == 3 && stripe == 0);
    *(uint32_t *)((uint8_t *)descriptor +
        PS5_BINDING_LOADER_VM_PAGE_WIRED_FIELD_OFFSET) = 1;
    checks = (struct iface_checks){0, 0};
    ps5_vm_retire_page(&checks, &api, expected_page, &stripe, 7 * 8);
    assert(checks.failed > 0 && retire_count == 4 && stripe == 0);
    /* Emulate the kernel allocator's req ZERO bit writing PG_ZERO to +0x62;
     * a wrong in-bounds survey cannot overwrite the adjacent descriptor. */
    *(uint16_t *)((uint8_t *)descriptor +
        PS5_BINDING_HELPERS_VM_PAGE_ALLOCATOR_ZERO_FLAGS_FIELD_FIELD_OFFSET) = 8;
    uint64_t flags_before = descriptor[12];
    checks = (struct iface_checks){0, 0};
    assert(!ps5_vm_allocated_zero_flag(&checks, expected_page,
        PS5_CASE_DATA_INLINE_STRUCT_VM_PAGE_FLAGS_FIELD_OFFSET, 8));
    assert(checks.failed == 1 && descriptor[12] == flags_before &&
           reserve_count == 0 && mapping_count == 0);
    *(uint32_t *)((uint8_t *)descriptor +
        PS5_BINDING_LOADER_VM_PAGE_WIRED_FIELD_OFFSET) = 1;
    ps5_vm_retire_page(&checks, &api, expected_page, &stripe,
                       PS5_BINDING_LOADER_VM_PAGE_WIRED_FIELD_OFFSET);
    assert(retire_count == 5 && stripe == 0 && descriptor[12] == flags_before);
    checks = (struct iface_checks){0, 0};
    assert(ps5_vm_allocated_zero_flag(&checks, expected_page,
        PS5_BINDING_HELPERS_VM_PAGE_ALLOCATOR_ZERO_FLAGS_FIELD_FIELD_OFFSET, 8));
    assert(checks.failed == 0 && descriptor[12] == flags_before);
    ps5_vm_clear_zero_flag(&api, expected_page, &stripe, 8);
    assert((descriptor[12] & (8ULL << 16)) == 0 && stripe == 0);
    checks = (struct iface_checks){0, 0};
    assert(!ps5_vm_release_reference(&checks, vm, other, host_vm_release));
    assert(checks.failed == 1 && released_vm == other);
    released_vm = NULL;
    checks = (struct iface_checks){0, 0};
    assert(ps5_vm_release_reference(&checks, vm, vm, host_vm_release));
    assert(checks.failed == 0 && released_vm == vm);
    uint64_t impossible_uap[6] = {0, 0xffff800000000000ULL, 0,
                                   0xffff800000000000ULL, 0, 0};
    checks = (struct iface_checks){0, 0};
    assert(ps5_vm_operands_valid(&checks, TEST_PAGE_SIZE, TEST_PG_ZERO,
                                 TEST_ALLOC_ZERO, TEST_ALLOC_WIRED));
    assert(checks.count == 1 && checks.failed == 0);
    assert(ps5_vm_page_operands(impossible_uap, TEST_PAGE_SIZE + 0x1000,
        TEST_PG_ZERO, TEST_ALLOC_ZERO, TEST_ALLOC_WIRED) ==
        IFACE_WORD(IFACE_STATUS_FAIL, 1, 1));
    assert(ps5_vm_page_operands(impossible_uap, TEST_PAGE_SIZE,
        TEST_PG_ZERO << 1, TEST_ALLOC_ZERO, TEST_ALLOC_WIRED) ==
        IFACE_WORD(IFACE_STATUS_FAIL, 1, 1));
    assert(ps5_vm_page_operands(impossible_uap, TEST_PAGE_SIZE,
        TEST_PG_ZERO, TEST_ALLOC_ZERO << 1, TEST_ALLOC_WIRED) ==
        IFACE_WORD(IFACE_STATUS_FAIL, 1, 1));
    assert(ps5_vm_page_operands(impossible_uap, TEST_PAGE_SIZE,
        TEST_PG_ZERO, TEST_ALLOC_ZERO, TEST_ALLOC_WIRED << 1) ==
        IFACE_WORD(IFACE_STATUS_FAIL, 1, 1));
    /* Any wrong operand reaching allocation at that fake canonical address
     * would crash this host fixture instead of returning an ordinary FAIL. */
__CASE_ASSERTIONS__
    return 0;
}
"""
        with tempfile.TemporaryDirectory(prefix=f'ps5-{FAMILY}-c-') as tmp:
            path = Path(tmp) / 'family.c'
            executable = Path(tmp) / 'family-host'
            macros, supports = [], set()
            for related in ('function_mem', 'function_vm', 'layout_vm'):
                for case in json.loads((ROOT / f'ps5/iface/cases/{related}.json').read_text())['cases']:
                    if case['execution'] not in ('call', 'live_object'):
                        continue
                    macro = case['macro']
                    record = self.records[case['id']]
                    macros.append(f"#define {macro}_INDEX {record['runnable_index']}u")
                    if record['address']:
                        macros.append(f"#define {macro}_{record['address_space'].upper()}_OFFSET {record['address']}u")
                    if record['offset'] is not None:
                        macros.append(f"#define {macro}_FIELD_OFFSET {record['offset']}u")
                    supports.update(case.get('supporting_bindings', []))
            for ident in sorted(supports):
                record = self.records[ident]
                macro = 'PS5_BINDING_' + re.sub('[^A-Z0-9]', '_', ident.upper())
                if record.get('address'):
                    macros.append(f"#define {macro}_{record['address_space'].upper()}_OFFSET {record['address']}u")
                if record.get('offset') is not None:
                    macros.append(f"#define {macro}_FIELD_OFFSET {record['offset']}u")
                if record.get('value') is not None:
                    macros.append(f"#define {macro}_VALUE {record['value']}u")
            # Model a wrong typed inline.flags survey independently from the
            # disassembled allocator writer helper; only the former moves.
            bad_flags = self.records['inline.struct.vm_page.flags']['offset'] - 2
            macros.append(f'#define PS5_CASE_DATA_INLINE_STRUCT_VM_PAGE_FLAGS_FIELD_OFFSET {bad_flags}u')
            for ident, stem in [('loader.PAGE_SIZE', 'PAGE_SIZE'),
                                ('loader.PG_ZERO', 'PG_ZERO'),
                                ('loader.VM_ALLOC_ZERO', 'ALLOC_ZERO'),
                                ('loader.VM_ALLOC_WIRED', 'ALLOC_WIRED')]:
                macros.append(f'#define TEST_{stem} {self.records[ident]["value"]}u')
            assertions = []
            for case in self.document['cases']:
                index = self.records[case['id']]['runnable_index']
                status = 'NOT_IMPLEMENTED' if case['execution'] == 'NOT_IMPLEMENTED' else 'FAIL'
                count = 0 if status == 'NOT_IMPLEMENTED' else 1
                assertions.append(f'    assert(ps5_iface_{FAMILY}({index}u, NULL, NULL) == IFACE_WORD(IFACE_STATUS_{status}, {count}, 1));')
            assertions.append(f'    assert(ps5_iface_{FAMILY}(~0u, NULL, NULL) == IFACE_WORD(IFACE_STATUS_NOT_IMPLEMENTED, 0, 1));')
            source = source.replace('__CASE_MACROS__', '\n'.join(macros))
            source = source.replace('__CASE_ASSERTIONS__', '\n'.join(assertions))
            path.write_text(golden_preamble() + source)
            subprocess.run(['cc', '-std=c11', '-Wall', '-Wextra', '-Werror',
                            '-I', str(ROOT), str(path), '-o', str(executable)], check=True)
            subprocess.run([str(executable)], check=True)


if __name__ == '__main__':
    unittest.main(verbosity=2)
