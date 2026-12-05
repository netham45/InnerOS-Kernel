#!/usr/bin/env python3
"""Host-only layout_sync contract and real C adapter tests; no PS5 execution."""
import copy
import importlib.util
import json
import os
import re
from pathlib import Path
import subprocess
import tempfile
import unittest
from ps5_iface_fw_fixture import golden_preamble

ROOT = Path(__file__).resolve().parents[1]
FAMILY = 'layout_sync'
C_SOURCE = '#include <assert.h>\n#include <stddef.h>\n#include <stdint.h>\n#define IFACE_MAGIC 0x4946410000000000ULL\n#define IFACE_STATUS_PASS 1u\n#define IFACE_STATUS_FAIL 2u\n#define IFACE_STATUS_NOT_IMPLEMENTED 3u\n#define IFACE_WORD(s,c,f) (IFACE_MAGIC | ((uint64_t)(s)<<32) | ((uint64_t)(c)<<16) | (f))\nstruct iface_checks { unsigned count, failed; };\nstatic void iface_observe(void *td, uint64_t value) __attribute__((unused)); static void iface_observe(void *td, uint64_t value) { (void)td; (void)value; } static int iface_check(struct iface_checks *c, int valid, const char *why) {\n    (void)why; ++c->count; c->failed += !valid; return valid;\n}\nstatic uint64_t result_from_checks(struct iface_checks c) {\n    return IFACE_WORD(c.failed ? IFACE_STATUS_FAIL : IFACE_STATUS_PASS,c.count,c.failed);\n}\n#include "kmod/lkl_ifacetest/iface_shared_cases.h"\nstatic void passed(uint64_t r) { assert(((r>>32)&0xffu)==IFACE_STATUS_PASS && (r & 0xffffu)==0 && ((r>>16)&0xffffu)>0); }\nstatic void failed(uint64_t r) { assert(((r>>32)&0xffu)==IFACE_STATUS_FAIL && (r & 0xffffu)>0 && ((r>>16)&0xffffu)>0); }\n\n#include "ps5/iface/families/layout_sync.h"\nstatic _Alignas(8) uint64_t owner_storage;\nstatic uintptr_t owner;\nstatic unsigned live;\nstatic struct ps5_layout_sync_mutex *base(volatile uintptr_t *w) {\n    return (struct ps5_layout_sync_mutex *)((uint8_t *)(uintptr_t)w-24);\n}\nstatic void init(volatile uintptr_t *w,const char *n,const char *t,int o) {\n    struct ps5_layout_sync_mutex *m=base(w); (void)t; assert(o==0);\n    m->name=n;m->flags=0x10000;*w=4;++live;\n}\nstatic void lock(volatile uintptr_t *w,int o,const char *f,int l) {\n    (void)o;(void)f;(void)l;assert(*w==4);*w=owner;\n}\nstatic void unlock(volatile uintptr_t *w,int o,const char *f,int l) {\n    (void)o;(void)f;(void)l;assert(*w==owner);*w=4;\n}\nstatic void destroy(volatile uintptr_t *w) {\n    assert(*w==4);base(w)->flags=0;*w=6;--live;\n}\nstatic void bad_init(volatile uintptr_t *w,const char *n,const char *t,int o) {\n    (void)n;(void)t;(void)o;*w=0;\n}\nint main(void) {\n    struct ps5_layout_sync_ops ops={init,lock,unlock,destroy};\n    owner=(uintptr_t)&owner_storage;\n    passed(ps5_layout_sync_case(&ops,owner,0,0)); assert(!live);\n    passed(ps5_layout_sync_case(&ops,owner,24,1)); assert(!live);\n    failed(ps5_layout_sync_case(&ops,owner,8,0)); assert(!live);\n    failed(ps5_layout_sync_case(&ops,owner,0,1)); assert(!live);\n    failed(ps5_layout_sync_case(&ops,owner,25,1)); assert(!live);\n    ops.init=bad_init; failed(ps5_layout_sync_case(&ops,owner,24,1)); assert(!live);\n    ops.init=init;\n    failed(ps5_layout_sync_case(&ops,owner+8,24,1)); assert(!live);\n__DISPATCH_ASSERTIONS__\n    assert(ps5_iface_layout_sync(99999,NULL,NULL)==IFACE_WORD(IFACE_STATUS_NOT_IMPLEMENTED,0,1));\n    return 0;\n}\n'

class FamilyHostTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.document = json.loads((ROOT / f'ps5/iface/cases/{FAMILY}.json').read_text())
        spec = importlib.util.spec_from_file_location('family_ps5_catalog', ROOT / 'tools/lkl-ifacetest/ps5_catalog.py')
        cls.catalog = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(cls.catalog)
        cls.typed = cls.catalog._typed_cases(ROOT / 'ps5/iface/ps5_bindings.json',
            cls.catalog.ID.findall((ROOT / 'kmod/lkl_ifacetest/iface_catalog.h').read_text()))

    def validate(self, document, typed):
        with tempfile.TemporaryDirectory(prefix=f'ps5-{FAMILY}-manifest-') as temporary:
            path = Path(temporary) / f'{FAMILY}.json'
            path.write_text(json.dumps(document))
            return self.catalog._family_cases(Path(temporary), typed,
                [r['id'] for r in typed.values() if r.get('runnable_index') is not None])

    def test_manifest_and_negative_bindings(self):
        assignment = json.loads((ROOT / 'tests/fixtures/ps5-family-split-1.json').read_text())['families'][FAMILY]['ids']
        cases = self.document['cases']
        self.assertEqual(sorted(assignment), sorted(c['id'] for c in cases))
        self.assertEqual(len(assignment), len(cases))
        self.assertEqual(self.document['firmware'], '10.60')
        self.assertEqual(len(self.validate(self.document, self.typed)), len(cases))
        for case in cases:
            proof = self.typed[case['id']]
            for support in case.get('supporting_bindings', []):
                self.assertEqual(self.typed[support]['status'], 'proven')
                self.assertFalse(self.typed[support].get('exec_forbidden'))
            for prerequisite in case.get('prerequisite_ids', []):
                required = self.typed[prerequisite]
                expected = 'unproven' if case['execution'] == 'NOT_IMPLEMENTED' else 'proven'
                self.assertEqual(required['status'], expected)
                if expected == 'unproven':
                    self.assertIn(prerequisite, case['reason'])
            self.assertEqual(case['kind'], proof['kind'])
            for key in ('address', 'address_space', 'function', 'prototype', 'offset', 'value'):
                if proof.get(key) is not None:
                    self.assertEqual(case['binding'].get(key), proof[key])
            self.assertTrue(case['native_fixture'].startswith('kmod/lkl_ifacetest/'))
            if case['execution'] == 'NOT_IMPLEMENTED':
                self.assertTrue(case.get('reason'))
            else:
                self.assertEqual(proof['status'], 'proven')
                self.assertFalse(proof.get('exec_forbidden'))
                self.assertEqual(case.get('kernel_callbacks'), [])
                self.assertEqual(case.get('runtime_owner'), 'SELF')
        chosen = next((c for c in cases if c['execution'] == 'call'), cases[0])
        broken = copy.deepcopy(self.document)
        target = next(c for c in broken['cases'] if c['id'] == chosen['id'])
        key = 'address' if 'address' in target['binding'] else 'offset'
        target['binding'][key] = '0xdeadbeef' if key == 'address' else 12345
        with self.assertRaises(ValueError):
            self.validate(broken, self.typed)
        forbidden = copy.deepcopy(self.typed)
        forbidden[chosen['id']]['exec_forbidden'] = True
        executable = copy.deepcopy(self.document)
        target = next(c for c in executable['cases'] if c['id'] == chosen['id'])
        target['execution'] = 'call' if forbidden[chosen['id']].get('address_space') == 'text' else 'live_object'
        target['macro'] = 'PS5_CASE_FORBIDDEN_HOST_NEGATIVE'
        with self.assertRaises(ValueError):
            self.validate(executable, forbidden)

    def test_compiled_adapter_success_failure_and_ni(self):
        definitions = []
        assertions = []
        for case in self.document['cases']:
            proof = self.typed[case['id']]
            if case['execution'] in ('call', 'live_object'):
                macro = case['macro']
                definitions.append(f"#define {macro}_INDEX {proof['runnable_index']}u")
                if proof.get('address_space') == 'text':
                    definitions.append(f"#define {macro}_TEXT_OFFSET {proof['address']}u")
                if proof.get('offset') is not None:
                    definitions.append(f"#define {macro}_FIELD_OFFSET {proof['offset']}u")
                expected = 'IFACE_WORD(IFACE_STATUS_FAIL,1,1)'
            else:
                expected = 'IFACE_WORD(IFACE_STATUS_NOT_IMPLEMENTED,0,1)'
            assertions.append(f"    assert(ps5_iface_{FAMILY}({proof['runnable_index']}u,NULL,NULL)=={expected});")
        if FAMILY == 'function_sync':
            vm = json.loads((ROOT / 'ps5/iface/cases/function_vm.json').read_text())
            for case in vm['cases']:
                if case['execution'] not in ('call', 'live_object'):
                    continue
                proof = self.typed[case['id']]
                macro = case['macro']
                definitions.append(f"#define {macro}_INDEX {proof['runnable_index']}u")
                if proof.get('address_space') == 'text':
                    definitions.append(f"#define {macro}_TEXT_OFFSET {proof['address']}u")
                if proof.get('address_space') == 'data':
                    definitions.append(f"#define {macro}_DATA_OFFSET {proof['address']}u")
                if proof.get('offset') is not None:
                    definitions.append(f"#define {macro}_FIELD_OFFSET {proof['offset']}u")
        documents = [self.document]
        if FAMILY == 'function_sync':
            documents.append(vm)
        dependencies = {req for doc in documents for case in doc['cases']
                        if case['execution'] in ('call', 'live_object')
                        for req in case.get('supporting_bindings', [])}
        for ident in sorted(dependencies):
            proof = self.typed[ident]
            stem = re.sub(r'[^A-Za-z0-9]+', '_', ident).strip('_').upper()
            prefix = f'PS5_BINDING_{stem}'
            if proof.get('address') and proof.get('address_space') in ('text', 'data'):
                definitions.append(f"#define {prefix}_{proof['address_space'].upper()}_OFFSET {proof['address']}u")
            elif isinstance(proof.get('offset'), int):
                definitions.append(f"#define {prefix}_FIELD_OFFSET {proof['offset']}u")
            elif isinstance(proof.get('value'), int):
                definitions.append(f"#define {prefix}_VALUE {proof['value']}u")
        source = golden_preamble() + '\n'.join(definitions) + '\n' + C_SOURCE.replace('__DISPATCH_ASSERTIONS__', '\n'.join(assertions))
        with tempfile.TemporaryDirectory(prefix=f'ps5-{FAMILY}-host-') as temporary:
            path = Path(temporary) / 'test.c'
            binary = Path(temporary) / 'test'
            path.write_text(source)
            subprocess.run([os.environ.get('CC', 'cc'), '-std=c11', '-Wall', '-Wextra', '-Werror',
                '-I', str(ROOT), str(path), '-o', str(binary)], check=True, timeout=30)
            subprocess.run([str(binary)], check=True, timeout=5)

if __name__ == '__main__':
    unittest.main(verbosity=2)
