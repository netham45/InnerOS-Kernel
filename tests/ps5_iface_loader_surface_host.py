#!/usr/bin/env python3
# Offline loader_surface classification and fail-sensitive C invariant checks.
import copy
import importlib.util
import json
import re
from pathlib import Path
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
FAMILY = 'loader_surface'
FUNCTIONS = ['ps5_loader_surface_identity', 'ps5_data_find_proc']
C_MAIN = 'static int kernel_object(uintptr_t value) { return value != 0; }\n__FUNCTION__\nstatic void check_chain(void) {\n    struct iface_checks checks = {0, 0};\n    struct { uintptr_t next, previous; } a = {0}, b = {0};\n    uintptr_t head = (uintptr_t)&a;\n    a.previous = (uintptr_t)&head;\n    a.next = (uintptr_t)&b;\n    b.previous = (uintptr_t)&a;\n    assert(ps5_data_find_proc(&checks, (uintptr_t)&head, (uintptr_t)&b, 0));\n    assert(checks.failed == 0);\n    checks = (struct iface_checks){0, 0};\n    b.previous = 0;\n    assert(!ps5_data_find_proc(&checks, (uintptr_t)&head, (uintptr_t)&b, 0));\n    assert(checks.failed > 0);\n    b.previous = (uintptr_t)&a;\n    checks = (struct iface_checks){0, 0};\n    assert(!ps5_data_find_proc(&checks, (uintptr_t)&head, (uintptr_t)&head, 0));\n    assert(checks.failed > 0);\n}\nint main(void) {\n    check_chain();\n    uint64_t owner = 0;\n    assert((ps5_loader_surface_identity((uintptr_t)&owner,&owner)>>32) == 1);\n    assert((ps5_loader_surface_identity((uintptr_t)&owner+8,&owner)>>32) == 2);\n    return 0;\n}'


class FamilyHostTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.document = json.loads((ROOT / 'ps5/iface/cases' / (FAMILY + '.json')).read_text())
        table = json.loads((ROOT / 'ps5/iface/ps5_bindings.json').read_text())
        cls.records = {entry['id']: entry for entry in table['records']}
        cls.records.update({'helpers.' + name: dict(value, id='helpers.' + name)
                            for name, value in table['helpers'].items()})
        split = json.loads((ROOT / 'tests/fixtures/ps5-family-split-1.json').read_text())
        cls.assigned = split['families'][FAMILY]['ids']
        spec = importlib.util.spec_from_file_location('catalog', ROOT / 'tools/lkl-ifacetest/ps5_catalog.py')
        cls.catalog = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(cls.catalog)

    def declarations(self, document, records=None):
        with tempfile.TemporaryDirectory(prefix='ps5-family-') as tmp:
            (Path(tmp) / (FAMILY + '.json')).write_text(json.dumps(document))
            return self.catalog._family_cases(Path(tmp), records or self.records, list(self.records))

    def test_assignment_and_safety(self):
        self.assertEqual([case['id'] for case in self.document['cases']], self.assigned)
        declared = self.declarations(self.document)
        source = (ROOT / 'ps5/iface/families' / (FAMILY + '.h')).read_text()
        for case in self.document['cases']:
            record = self.records[case['id']]
            self.assertEqual(case['kind'], record['kind'])
            self.assertEqual(case['binding']['id'], case['id'])
            for key in ('address', 'address_space', 'function', 'prototype', 'offset', 'value'):
                if record.get(key) is not None:
                    self.assertEqual(case['binding'][key], record[key])
            for key in ('native_fixture', 'invariant', 'setup', 'cleanup'):
                self.assertTrue(case[key].strip(), (case['id'], key))
            self.assertTrue((ROOT / case['native_fixture'].split(':', 1)[0]).is_file())
            if record.get('exec_forbidden'):
                self.assertEqual(case['execution'], 'NOT_IMPLEMENTED')
                self.assertEqual(declared[case['id']]['kind'], 'family_forbidden')
            elif case['execution'] == 'NOT_IMPLEMENTED':
                self.assertEqual(declared[case['id']]['kind'], 'family_ni')
                dependencies = case.get('prerequisite_ids', [])
                self.assertTrue(dependencies or case['reason'] == 'private-vector fork lifetime unproven')
                for prerequisite in dependencies:
                    self.assertEqual(self.records[prerequisite]['status'], 'unproven')
                    self.assertIn(prerequisite, case['reason'])
            elif case['execution'] == 'static_only':
                self.assertEqual(declared[case['id']]['kind'], 'family_static')
                self.assertTrue(case['static_proof'])
                self.assertIn(case['macro'] + '_INDEX', source)
            else:
                self.assertEqual(declared[case['id']]['kind'], 'family')
                self.assertEqual(case['kernel_callbacks'], [])
                self.assertIn(case['runtime_owner'], ('SELF', 'THREAD'))
                self.assertIn(case['macro'] + '_INDEX', source)
                for supporting in case.get('supporting_bindings', []):
                    self.assertEqual(self.records[supporting]['status'], 'proven')

    def test_wrong_binding_and_forbidden_call_rejected(self):
        changed = copy.deepcopy(self.document)
        case = next(c for c in changed['cases'] if any(c['binding'].get(k) is not None
                    for k in ('address', 'offset', 'value')))
        key = next(k for k in ('address', 'offset', 'value') if case['binding'].get(k) is not None)
        original = case['binding'][key]
        case['binding'][key] = hex(int(original, 16) + 8) if isinstance(original, str) else original + 8
        with self.assertRaisesRegex(ValueError, 'differs from typed'):
            self.declarations(changed)
        changed = copy.deepcopy(self.document)
        case = next((c for c in changed['cases'] if c['execution'] in ('call', 'live_object')),
                    changed['cases'][0])
        case['execution'] = 'call' if case['binding'].get('address') else 'live_object'
        case['macro'] = 'PS5_CASE_HOST_FORBIDDEN'
        records = copy.deepcopy(self.records)
        records[case['id']]['exec_forbidden'] = True
        with self.assertRaisesRegex(ValueError, 'execution-forbidden'):
            self.declarations(changed, records)

    def test_unproven_support_and_callbacks_rejected(self):
        eligible = [c for c in self.document['cases'] if c['execution'] in ('call', 'live_object')]
        if not eligible:
            self.assertEqual(FAMILY, 'static_forbidden')
            return
        selected = next(c for c in eligible if c.get('supporting_bindings'))
        records = copy.deepcopy(self.records)
        records[selected['supporting_bindings'][0]]['status'] = 'unproven'
        with self.assertRaisesRegex(ValueError, 'unproven'):
            self.declarations(self.document, records)
        changed = copy.deepcopy(self.document)
        selected = next(c for c in changed['cases'] if c['id'] == selected['id'])
        selected['kernel_callbacks'] = ['module_handler']
        with self.assertRaisesRegex(ValueError, 'callback execution must run in the final phase'):
            self.declarations(changed)

    def test_independent_c_invariant_rejects_bad_observation(self):
        source = (ROOT / 'ps5/iface/families' / (FAMILY + '.h')).read_text()
        source += (ROOT / 'ps5/iface/families/data_symbols.h').read_text()
        functions = []
        for name in FUNCTIONS:
            hit = re.search(r'\b' + name + r'\s*\([^;]*?\)\s*\{', source)
            self.assertIsNotNone(hit, name)
            start = source.rfind('static ', 0, hit.start())
            opening = source.index('{', hit.start())
            end = opening + 1
            depth = 1
            while depth:
                depth += (source[end] == '{') - (source[end] == '}')
                end += 1
            functions.append(source[start:end])
        prefix = '''#include <assert.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#define IFACE_WORD(s,c,f) (((uint64_t)(s)<<32)|((uint64_t)(c)<<16)|(f))
#define IFACE_STATUS_PASS 1u
#define IFACE_STATUS_FAIL 2u
#define IFACE_STATUS_NOT_IMPLEMENTED 3u
struct iface_checks { unsigned count, failed; };
static void iface_observe(void *td, uint64_t value) __attribute__((unused)); static void iface_observe(void *td, uint64_t value) { (void)td; (void)value; } static int iface_check(struct iface_checks *x, int ok, const char *msg) { (void)msg; x->count++; x->failed += !ok; return ok; }
static uint64_t result_from_checks(struct iface_checks x) { return IFACE_WORD(x.failed ? 2 : 1, x.count, x.failed); }
#include "kmod/lkl_ifacetest/iface_shared_cases.h"
'''
        code = prefix + C_MAIN.replace('__FUNCTION__', '\n'.join(functions))
        with tempfile.TemporaryDirectory(prefix='ps5-c-invariant-') as tmp:
            cpath = Path(tmp) / 'case.c'
            executable = Path(tmp) / 'case'
            cpath.write_text(code)
            subprocess.run(['cc', '-std=c11', '-Wall', '-Wextra', '-Werror',
                            '-I', str(ROOT), str(cpath), '-o', str(executable)], check=True)
            subprocess.run([str(executable)], check=True)

    def test_production_static_assert_rejects_bad_value(self):
        # Compile the actual production header, not a copied expression.
        macros = {}
        typed = self.records
        def emit(name, value):
            value = int(value, 0) if isinstance(value, str) else value
            previous = macros.setdefault(name, value)
            self.assertEqual(previous, value, name)
        for path in sorted((ROOT / 'ps5/iface/cases').glob('*.json')):
            for case in json.loads(path.read_text())['cases']:
                if case['execution'] not in ('call', 'live_object', 'static_only') or case['binding'].get('exec_forbidden'):
                    continue
                record = typed[case['id']]
                stem = case['macro']
                emit(stem + '_INDEX', record['runnable_index'])
                if record.get('address'):
                    emit(stem + '_' + record['address_space'].upper() + '_OFFSET', record['address'])
                for suffix, field in (('FIELD_OFFSET', 'offset'), ('VALUE', 'value')):
                    if record.get(field) is not None:
                        emit(stem + '_' + suffix, record[field])
                for ident in case.get('supporting_bindings', []):
                    support = typed[ident]
                    stem = 'PS5_BINDING_' + re.sub('[^A-Z0-9]+', '_', ident.upper()).strip('_')
                    if support.get('address'):
                        emit(stem + '_' + support['address_space'].upper() + '_OFFSET', support['address'])
                    for suffix, field in (('FIELD_OFFSET', 'offset'), ('VALUE', 'value')):
                        if support.get(field) is not None:
                            emit(stem + '_' + suffix, support[field])
        target, invalid, diagnostic = {
            'layout_constants_sizes': ('PS5_CASE_DATA_KABI_SIZE_SYSCALL_ARGS_VALUE', 2,
                                       'kabi.size.syscall_args compile-local operand'),
            'inline_semantics': ('PS5_CASE_DATA_INLINE_CORE_ENTRY_BLOB_HEADER_C_LAYOUT_ASSERT_1310CDFF5EB8_INDEX', -1,
                                 'compile-local case index'),
            'loader_surface': ('PS5_CASE_DATA_LOADER_CTLFLAG_MPSAFE_VALUE', 0,
                               'loader.CTLFLAG_MPSAFE compile-local operand'),
        }[FAMILY]
        self.assertIn(target, macros)
        prefix = '#include <assert.h>\n#include <stddef.h>\n#include <stdint.h>\n#include <stdlib.h>\n#include <string.h>\n#include <stdbool.h>\n#define IFACE_STATUS_PASS 1u\n#define IFACE_STATUS_FAIL 2u\n#define IFACE_STATUS_NOT_IMPLEMENTED 3u\n#define IFACE_STATUS_CALLBACK_TIMEOUT 4u\n#define IFACE_WORD(s,c,f) (((uint64_t)(s)<<32)|((uint64_t)(c)<<16)|(f))\nstruct iface_checks { unsigned count, failed; };\nstatic void iface_observe(void *td, uint64_t value) __attribute__((unused)); static void iface_observe(void *td, uint64_t value) { (void)td; (void)value; } static int iface_check(struct iface_checks *x, int ok, const char *msg) { (void)msg; x->count++; x->failed += !ok; return ok; }\nstatic uint64_t result_from_checks(struct iface_checks x) { return IFACE_WORD(x.failed ? 2 : 1, x.count, x.failed); }\nstatic int kernel_object(uintptr_t p) { return p != 0 && (p >> 48) == 0xffff; }\n#include "kmod/lkl_ifacetest/iface_shared_cases.h"\n'
        def compile_header(definitions):
            lines = [f'#define {key} {value}' for key, value in sorted(definitions.items())]
            code = prefix + '\n'.join(lines) + '\n#include "ps5/iface/families/' + FAMILY + '.h"\n'
            with tempfile.TemporaryDirectory(prefix='ps5-static-proof-') as tmp:
                path = Path(tmp) / 'header.c'
                path.write_text(code)
                return subprocess.run(['cc', '-std=gnu11', '-w', '-fsyntax-only',
                                       '-I', str(ROOT), '-I', str(ROOT / 'core/include'),
                                       str(path)], text=True, capture_output=True)
        good = compile_header(macros)
        self.assertEqual(good.returncode, 0, good.stderr)
        macros[target] = invalid
        bad = compile_header(macros)
        self.assertNotEqual(bad.returncode, 0)
        self.assertIn(diagnostic, bad.stderr)


if __name__ == '__main__':
    unittest.main(verbosity=2)
