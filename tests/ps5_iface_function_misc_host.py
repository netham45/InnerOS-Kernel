#!/usr/bin/env python3
# Offline function_misc classification and fail-sensitive C invariant checks.
import copy
import importlib.util
import json
import re
from pathlib import Path
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
FAMILY = 'function_misc'
FUNCTIONS = ['ps5_misc_compare', 'ps5_misc_rights_state', 'ps5_misc_clone_extension_valid', 'ps5_misc_clone_location']
C_MAIN = 'typedef struct cap_rights { uint64_t cr_rights[2]; } cap_rights_t;\ntypedef int (*ps5_misc_compare_fn)(const void *, const void *, size_t);\n__FUNCTION__\nstatic int wrong_cmp(const void *a, const void *b, size_t n) { (void)a; (void)b; (void)n; return 0; }\nint main(void) {\n    cap_rights_t rights = {{0x0200000000000003ULL,0x0400000000000000ULL}};\n    assert((ps5_misc_compare(memcmp)>>32) == 1);\n    assert((ps5_misc_compare(wrong_cmp)>>32) == 2);\n    assert((ps5_misc_rights_state(&rights,&rights,1)>>32) == 1);\n    assert(rights.cr_rights[0] == 0x0200000000000001ULL);\n    rights.cr_rights[0] = 0;\n    assert((ps5_misc_rights_state(&rights,&rights,0)>>32) == 2);\n    return 0;\n}'

GOLDEN_SHIM = '''#include <stdio.h>
#include "ps5/fw/table/ps5_fw_table.h"
#define PS5_IFACE_FW_TABLE_DECLARED
static uint8_t ps5_iface_fw_blob[PS5_FW_TABLE_BYTES_MAX];
static uint64_t ps5_iface_value(enum ps5_fw_id id)
{ return ps5_fw_table_scalar(ps5_iface_fw_blob, id); }
#define PS5_IFACE_CLONE_FW_VALUE ps5_iface_value
static void bind_golden(int argc, char **argv)
{
    assert(argc >= 2);
    FILE *f = fopen(argv[1], "rb");
    assert(f);
    size_t size = fread(ps5_iface_fw_blob, 1, sizeof(ps5_iface_fw_blob), f);
    assert(!ferror(f) && fgetc(f) == EOF);
    fclose(f);
    assert(ps5_fw_table_validate(ps5_iface_fw_blob, size) == 0);
    if (argc == 3 && argv[2][0] == 'x') {
        enum ps5_fw_id id = PS5_FW_HELPERS_PRIVATE_VECTOR_ORIGINAL_SET;
        uint8_t *row = ps5_iface_fw_blob + PS5_FW_TABLE_HEADER_BYTES + 8u * (unsigned)id;
        ps5_fw_put64(row, ps5_fw_le64(row) + 8);
    }
}
'''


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
                if case.get('phase') == 'callback':
                    self.assertTrue(case['kernel_callbacks'])
                    self.assertGreater(case['callback_rank'], 0)
                    self.assertGreater(case['callback_timeout_ms'], 0)
                    self.assertLessEqual(case['callback_timeout_ms'], 30000)
                    self.assertIn('kimports.pause_sbt', case['supporting_bindings'])
                    included = ''.join(
                        (ROOT / 'ps5/iface/families' / name).read_text()
                        for name in ('function_time.h', 'function_proc_thread.h'))
                    for handler in case['kernel_callbacks']:
                        self.assertRegex(source + included, r'\b' + handler + r'\s*\(')
                else:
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
        selected = next(c for c in eligible
                        if c.get('supporting_bindings') and c.get('phase') != 'callback')
        records = copy.deepcopy(self.records)
        records[selected['supporting_bindings'][0]]['status'] = 'unproven'
        with self.assertRaisesRegex(ValueError, 'unproven'):
            self.declarations(self.document, records)
        changed = copy.deepcopy(self.document)
        selected = next(c for c in changed['cases'] if c['id'] == selected['id'])
        selected['kernel_callbacks'] = ['module_handler']
        with self.assertRaisesRegex(ValueError, 'callback execution must run in the final phase'):
            self.declarations(changed)

    def test_callback_order_and_timeout_admission(self):
        callbacks = [c for c in self.document['cases'] if c.get('phase') == 'callback']
        self.assertGreaterEqual(len(callbacks), 4)
        changed = copy.deepcopy(self.document)
        selected = next(c for c in changed['cases'] if c['id'] == callbacks[0]['id'])
        selected['phase'] = 'standard'
        with self.assertRaisesRegex(ValueError, 'final phase'):
            self.declarations(changed)
        changed = copy.deepcopy(self.document)
        selected = next(c for c in changed['cases'] if c['id'] == callbacks[0]['id'])
        selected['callback_timeout_ms'] = 0
        with self.assertRaisesRegex(ValueError, 'incomplete final-phase'):
            self.declarations(changed)

    def test_independent_c_invariant_rejects_bad_observation(self):
        source = (ROOT / 'ps5/iface/families' / (FAMILY + '.h')).read_text()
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
        prefix += (GOLDEN_SHIM +
            '#include "ps5/iface/runtime_witness.h"\n'
            '#include "ps5/iface/runtime/clone_extension.h"\n'
            '#define PS5_BINDING_HELPERS_PRIVATE_VECTOR_CALLBACK_OWNER_FIELD_OFFSET ps5_iface_value(PS5_FW_HELPERS_PRIVATE_VECTOR_CALLBACK_OWNER)\n'
            '#define PS5_BINDING_HELPERS_PRIVATE_VECTOR_CALLBACK_ACTIVE_FIELD_OFFSET ps5_iface_value(PS5_FW_HELPERS_PRIVATE_VECTOR_CALLBACK_ACTIVE)\n'
            '#define PS5_BINDING_HELPERS_IFACE_CLONE_OWNER_MAGIC_OFFSET_FIELD_OFFSET ps5_iface_value(PS5_FW_HELPERS_IFACE_CLONE_OWNER_MAGIC_OFFSET)\n'
            '#define PS5_BINDING_HELPERS_IFACE_CLONE_OWNER_MAGIC_VALUE ps5_iface_value(PS5_FW_HELPERS_IFACE_CLONE_OWNER_MAGIC)\n'
            '#define PS5_BINDING_KABI_SIZE_SYSENT_VALUE ps5_iface_value(PS5_FW_KABI_SIZE_SYSENT)\n'
            '#define PS5_CASE_DATA_HOOK_SYSENT_SY_CALL_FIELD_OFFSET ps5_iface_value(PS5_FW_KABI_OFFSET_SYSENT_SY_CALL)\n'
            '#define PS5_CASE_DATA_HOOK_SYSENTVEC_SV_TRAP_FIELD_OFFSET ps5_iface_value(PS5_FW_KABI_OFFSET_SYSENTVEC_SV_TRAP)\n')
        code = prefix + C_MAIN.replace('__FUNCTION__', '\n'.join(functions)).replace(
            'int main(void) {', '''int main(int argc, char **argv) {
                bind_golden(argc, argv);
                struct iface_runtime_callback_v2 clone = {
                    .clone_vector = 0xffff800000010000ULL,
                    .clone_table = 0xffff800000020000ULL,
                    .vector_bytes = 512,
                    .table_bytes = 65536
                };
                uint64_t extension[1024] = {0};
                assert(!ps5_misc_clone_extension_valid((uintptr_t)extension,
                    sizeof(extension)));
                *(uint64_t *)((uint8_t *)extension + IFACE_CLONE_EXTENSION_OFFSET) =
                    IFACE_CLONE_EXTENSION_MAGIC;
                assert(ps5_misc_clone_extension_valid((uintptr_t)extension,
                    sizeof(extension)));
                assert(!ps5_misc_clone_extension_valid((uintptr_t)extension,
                    IFACE_CLONE_ACTIVE_OFFSET));
                ((uint8_t *)extension)[IFACE_CLONE_EXTENSION_OFFSET] ^= 1;
                assert(!ps5_misc_clone_extension_valid((uintptr_t)extension,
                    sizeof(extension)));
                uintptr_t slot = 0;
                assert(ps5_misc_clone_location(1, &clone, clone.clone_vector,
                    clone.clone_table, PS5_CASE_DATA_HOOK_SYSENT_SY_CALL_FIELD_OFFSET,
                    &slot));
                assert(slot == clone.clone_table +
                    504u * PS5_BINDING_KABI_SIZE_SYSENT_VALUE +
                    PS5_CASE_DATA_HOOK_SYSENT_SY_CALL_FIELD_OFFSET);
                assert(!ps5_misc_clone_location(1, &clone,
                    clone.clone_vector + 4096, clone.clone_table,
                    PS5_CASE_DATA_HOOK_SYSENT_SY_CALL_FIELD_OFFSET, &slot));
                clone.table_bytes = 504u * PS5_BINDING_KABI_SIZE_SYSENT_VALUE;
                assert(!ps5_misc_clone_location(1, &clone, clone.clone_vector,
                    clone.clone_table, PS5_CASE_DATA_HOOK_SYSENT_SY_CALL_FIELD_OFFSET,
                    &slot));
                clone.vector_bytes = PS5_CASE_DATA_HOOK_SYSENTVEC_SV_TRAP_FIELD_OFFSET;
                assert(!ps5_misc_clone_location(4, &clone, clone.clone_vector,
                    clone.clone_table, PS5_CASE_DATA_HOOK_SYSENTVEC_SV_TRAP_FIELD_OFFSET,
                    &slot));''')
        with tempfile.TemporaryDirectory(prefix='ps5-c-invariant-') as tmp:
            cpath = Path(tmp) / 'case.c'
            executable = Path(tmp) / 'case'
            cpath.write_text(code)
            subprocess.run(['cc', '-std=c11', '-Wall', '-Wextra', '-Werror',
                            '-I', str(ROOT), str(cpath), '-o', str(executable)], check=True)
            golden = Path(tmp) / 'golden.bin'
            subprocess.run(['python3', str(ROOT / 'tools/ps5-fw-table-gen.py'),
                            '--golden-table', str(golden)], check=True)
            subprocess.run([str(executable), str(golden)], check=True)


    def test_invalid_owner_chains_all_four_saved_handlers(self):
        source = (ROOT / 'ps5/iface/families/function_misc.h').read_text()
        functions = []
        for name in ('ps5_misc_clone_extension', 'ps5_misc_clone_vector',
                     'ps5_misc_clone_owner_for', 'ps5_misc_clone_snapshot_offset',
                     'ps5_misc_clone_begin', 'ps5_misc_clone_syscall',
                     'ps5_misc_clone_fetch', 'ps5_misc_clone_set',
                     'ps5_misc_clone_trap'):
            match = re.search(r'\b' + name + r'\s*\([^;]*?\)\s*\{', source)
            self.assertIsNotNone(match, name)
            start = source.rfind('static ', 0, match.start())
            end = source.index('{', match.start()) + 1
            depth = 1
            while depth:
                depth += (source[end] == '{') - (source[end] == '}')
                end += 1
            functions.append(source[start:end])
        definitions = {}
        for ident in ('helpers.private_vector_callback_owner',
                      'helpers.private_vector_callback_active',
                      'helpers.iface_clone_owner_magic_offset',
                      'helpers.private_vector_original_syscall',
                      'helpers.private_vector_original_fetch',
                      'helpers.private_vector_original_set',
                      'helpers.private_vector_original_trap',
                      'kabi.offset.thread.td_proc',
                      'kabi.offset.proc.p_sysent'):
            definitions['PS5_BINDING_' + ident.upper().replace('.', '_') +
                        '_FIELD_OFFSET'] = 'PS5_FW_' + ident.upper().replace('.', '_')
        definitions['PS5_BINDING_HELPERS_IFACE_CLONE_OWNER_MAGIC_VALUE'] = (
            'PS5_FW_HELPERS_IFACE_CLONE_OWNER_MAGIC')
        definitions['PS5_BINDING_KIMPORTS_PAUSE_SBT_TEXT_OFFSET'] = (
            'PS5_FW_KIMPORTS_PAUSE_SBT')
        macros = '\n'.join(f'#define {key} ps5_iface_value({value})'
                           for key, value in definitions.items())
        owner = source[source.index('struct ps5_misc_clone_owner {'):
                       source.index('};', source.index('struct ps5_misc_clone_owner {')) + 2]
        dispatch = source[source.index('struct ps5_misc_clone_dispatch {'):
                          source.index('};', source.index('struct ps5_misc_clone_dispatch {')) + 2]
        code = ('#include <assert.h>\n#include <stdint.h>\n#include <stddef.h>\n'
                '#include <stdlib.h>\n' + GOLDEN_SHIM + macros +
                '\n#include "ps5/iface/runtime/callback_wait.h"\n#include "ps5/iface/runtime/cfi_route.h"\n'
                'struct thread { unsigned char bytes[16]; };\n'
                'struct syscall_args { unsigned char bytes[8]; };\n'
                'static int kernel_object(uintptr_t p) { return p != 0; }\n'
                + owner + '\n' + dispatch + '\n'
                + '\n'.join(functions) +
                '''
static int set_seen;
static int native_syscall(struct thread *td, void *args)
{ (void)td; (void)args; return 701; }
static int native_fetch(struct thread *td, struct syscall_args *args)
{ (void)td; (void)args; return 702; }
static void native_set(struct thread *td, int error)
{ (void)td; set_seen = error; }
static int native_trap(struct thread *td)
{ (void)td; return 703; }
int main(int argc, char **argv)
{
    bind_golden(argc, argv);
    assert(ps5_iface_value(PS5_FW_HELPERS_PRIVATE_VECTOR_ORIGINAL_SET) ==
        IFACE_CLONE_EXTENSION_OFFSET +
        offsetof(struct iface_clone_extension_v1, set_original));
    struct thread td = {0};
    unsigned char proc[4096] = {0};
    unsigned char *vector = aligned_alloc(4096, 4096);
    struct iface_clone_extension_v1 *extension;
    struct ps5_misc_clone_owner wrong = {0};
    struct syscall_args args = {{0}};
    assert(vector);
    *(uintptr_t *)(td.bytes +
        PS5_BINDING_KABI_OFFSET_THREAD_TD_PROC_FIELD_OFFSET) =
        (uintptr_t)proc;
    *(uintptr_t *)(proc +
        PS5_BINDING_KABI_OFFSET_PROC_P_SYSENT_FIELD_OFFSET) =
        (uintptr_t)vector;
    extension = (void *)(vector + IFACE_CLONE_EXTENSION_OFFSET);
    extension->magic = IFACE_CLONE_EXTENSION_MAGIC;
    extension->syscall_original = (uintptr_t)native_syscall;
    extension->fetch_original = (uintptr_t)native_fetch;
    extension->set_original = (uintptr_t)native_set;
    extension->trap_original = (uintptr_t)native_trap;
    extension->owner = 0;
    assert(ps5_misc_clone_syscall(&td, NULL) == 701);
    assert(ps5_misc_clone_fetch(&td, &args) == 702);
    ps5_misc_clone_set(&td, 17);
    assert(set_seen == 17);
    assert(ps5_misc_clone_trap(&td) == 703);
    assert(extension->active == 0);
    wrong.vector = (uintptr_t)vector;
    wrong.kind = 4;
    wrong.original = (uintptr_t)native_trap;
    extension->owner = (uintptr_t)&wrong;
    assert(ps5_misc_clone_syscall(&td, NULL) == 701);
    assert(ps5_misc_clone_fetch(&td, &args) == 702);
    ps5_misc_clone_set(&td, 33);
    assert(set_seen == 33 && extension->active == 0);
    wrong.kind = 1;
    assert(ps5_misc_clone_trap(&td) == 703 && extension->active == 0);
    extension->trap_original = 0;
    assert(ps5_misc_clone_trap(&td) == 1 && extension->active == 0);
    *(uintptr_t *)(proc +
        PS5_BINDING_KABI_OFFSET_PROC_P_SYSENT_FIELD_OFFSET) =
        (uintptr_t)vector + 0x850;
    assert(ps5_misc_clone_vector(&td) == 0);
    free(vector);
    return 0;
}
''')
        with tempfile.TemporaryDirectory(prefix='ps5-clone-fallback-') as tmp:
            cpath = Path(tmp) / 'fallback.c'
            executable = Path(tmp) / 'fallback'
            cpath.write_text(code)
            subprocess.run(['cc', '-std=c11', '-Wall', '-Wextra', '-Werror',
                            '-I', str(ROOT), str(cpath), '-o', str(executable)], check=True)
            golden = Path(tmp) / 'golden.bin'
            subprocess.run(['python3', str(ROOT / 'tools/ps5-fw-table-gen.py'),
                            '--golden-table', str(golden)], check=True)
            subprocess.run([str(executable), str(golden)], check=True)
            rejected = subprocess.run([str(executable), str(golden), 'x'],
                                      capture_output=True, text=True)
            self.assertNotEqual(rejected.returncode, 0)
            self.assertIn('ps5_iface_value(PS5_FW_HELPERS_PRIVATE_VECTOR_ORIGINAL_SET)',
                          rejected.stderr)

if __name__ == '__main__':
    unittest.main(verbosity=2)
