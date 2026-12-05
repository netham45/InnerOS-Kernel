#!/usr/bin/env python3
"""Offline layout_vm contract checks; never connects to or claims a PS5 run."""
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
FAMILY = 'layout_vm'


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
#include <assert.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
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
#include "ps5/iface/families/layout_vm.h"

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

    uintptr_t *layout = calloc(1, 0x400);
    assert(layout != NULL);
    *(uintptr_t *)((uint8_t *)layout + 0x1d8) = (uintptr_t)((uint8_t *)layout + 0x2e8);
    assert(ps5_vm_pmap_backpointer((const uint8_t *)layout, 0, 0x2e8, 0x1d8));
    assert(!ps5_vm_pmap_backpointer((const uint8_t *)layout, 8, 0x2e8, 0x1d8));
    *(uintptr_t *)((uint8_t *)layout + 0x1d8) += 8;
    assert(!ps5_vm_pmap_backpointer((const uint8_t *)layout, 0, 0x2e8, 0x1d8));
    free(layout);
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
