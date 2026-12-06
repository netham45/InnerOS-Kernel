#!/usr/bin/env python3
"""Host gates for the first-run reduced PS5 interface catalog (ps5/iface/run1-exclusions.json). No console contact."""
import copy
import json
from pathlib import Path
import re
import shutil
import sys
import unittest

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'tools/lkl-ifacetest'))
sys.path.insert(0, str(ROOT / 'ps5'))
import ps5_run1_catalog as run1  # noqa: E402
import loader_blob  # noqa: E402

RULES = json.loads((ROOT / 'ps5/iface/run1-exclusions.json').read_text())
WORK = ROOT / 'build/fw-cutover-iface-host'


class Run1Catalog(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        try:
            from ps5_catalog import generate
            cls.full = generate()
        except FileNotFoundError as error:
            raise unittest.SkipTest(f'survey inputs not installed on this host: {error}')
        cls.reduced, cls.excluded = run1.reduce_catalog(cls.full, RULES)

    def test_ordering_and_e27_survive_and_indices_are_unchanged(self):
        self.assertEqual([c['index'] for c in self.reduced['cases']], list(range(len(self.full['cases']))))
        self.assertEqual([c['inventory_id'] for c in self.reduced['cases']],
                         [c['inventory_id'] for c in self.full['cases']])
        self.assertEqual(self.reduced['cases'][-1]['inventory_id'], 'ps5.user_exception_delivery.e27')

    def test_nothing_in_a_banned_class_still_executes(self):
        for case in self.reduced['cases']:
            binding = case['binding']
            if not run1.executes(binding):
                continue
            self.assertNotEqual(binding.get('phase'), 'callback', case['inventory_id'])
            self.assertIn(binding.get('runtime_owner'), (None, 'SELF'), case['inventory_id'])
            self.assertFalse(run1.FORBIDDEN_WITNESSES & set(binding.get('witnesses') or ()), case['inventory_id'])
            self.assertNotIn(binding.get('family'), ('function_vm', 'layout_vm', 'function_proc_thread'),
                             case['inventory_id'])
            self.assertNotEqual(binding['kind'], 'user_exception')

    def test_exclusion_counts_are_the_documented_ones(self):
        counts = {}
        for _index, _ident, category in self.excluded:
            counts[category] = counts.get(category, 0) + 1
        self.assertEqual(counts, {'callback_phase': 50, 'memory_mapping': 36, 'process_enumeration': 9,
                                  'user_copy_gate': 6, 'user_exception_e27': 1, 'bindings_credential_refcount': 87,
                                  'bindings_fork_exec_signal': 52, 'bindings_locking_sleep': 47,
                                  'bindings_memory_mapping': 6, 'bindings_vfs_fd': 11, 'bindings_user_copy': 4})
        executing = [c for c in self.reduced['cases'] if run1.executes(c['binding'])]
        self.assertEqual(len(executing), 55)      # 35 family cases + 20 live layout / time / random reads
        self.assertEqual(sorted({c['binding']['family'] for c in executing if c['binding']['kind'] == 'family'}),
                         ['function_mem', 'layout_constants_sizes', 'layout_entry', 'layout_trapframe'])
        self.assertEqual(sum(run1.executes(c['binding']) for c in self.full['cases']) - len(self.excluded),
                         sum(run1.executes(c['binding']) for c in self.reduced['cases']))

    def test_every_executing_case_is_clean_on_every_binding_it_can_reach(self):
        """The 2026-11-19 wedge (case 129, nameidata.ni_vp) was a VFS case the old audit missed: judge ALL bindings."""
        for case in self.reduced['cases']:
            if run1.executes(case['binding']):
                self.assertEqual(run1.risky_classes(case, RULES), {}, case['inventory_id'])

    def test_the_wedged_case_and_its_siblings_are_excluded_as_vfs(self):
        by_id = {c['inventory_id']: c for c in self.reduced['cases']}
        for ident in ('inline.struct.nameidata.ni_vp', 'inline.struct.vnode.v_type'):
            binding = by_id[ident]['binding']
            self.assertEqual(binding['kind'], 'family_forbidden', ident)
            self.assertIn('bindings_vfs_fd', binding['run_exclusion']['binding_classes'], ident)

    def test_a_banned_supporting_binding_alone_excludes_an_otherwise_benign_case(self):
        full = copy.deepcopy(self.full)
        benign = next(c for c in full['cases'] if c['binding'] and c['binding']['kind'] == 'family' and
                      c['binding']['family'] == 'layout_entry')
        self.assertEqual(run1.risky_classes(benign, RULES), {})
        benign['binding']['supporting_bindings'] = dict(benign['binding'].get('supporting_bindings') or {},
                                                        **{'helpers.allproc_try_slock': {}})
        hits = run1.risky_classes(benign, RULES)
        self.assertIn('bindings_process_enumeration', hits)
        reduced, excluded = run1.reduce_catalog(full, RULES)
        self.assertIn(benign['inventory_id'], {ident for _i, ident, _c in excluded})

    def test_audit_refuses_a_reduced_catalog_that_restores_a_banned_case(self):
        tampered = copy.deepcopy(self.reduced)
        original = next(c for c in self.full['cases'] if c['inventory_id'] == 'inline.struct.nameidata.ni_vp')
        next(c for c in tampered['cases'] if c['inventory_id'] == original['inventory_id'])['binding'] = \
            copy.deepcopy(original['binding'])
        with self.assertRaisesRegex(ValueError, 'banned binding classes'):
            run1.audit(tampered, RULES)

    def test_every_excluded_case_is_host_only_and_keeps_its_original_binding(self):
        by_id = {c['inventory_id']: c for c in self.full['cases']}
        for index, ident, _category in self.excluded:
            binding = self.reduced['cases'][index]['binding']
            self.assertEqual(binding['kind'], 'family_forbidden', ident)
            self.assertEqual(binding['run_exclusion']['original_binding'], by_id[ident]['binding'], ident)
            self.assertTrue(binding['run_exclusion']['reason'], ident)

    def test_audit_refuses_a_rule_set_that_forgets_a_banned_class(self):
        weakened = copy.deepcopy(RULES)
        weakened['rules'] = [r for r in weakened['rules'] if r['category'] != 'callback_phase']
        weakened['binding_classes'] = []          # the classes alone would also catch the callback cases
        with self.assertRaisesRegex(ValueError, 'still executes'):
            run1.reduce_catalog(self.full, weakened)

    def test_unknown_excluded_id_is_refused(self):
        bad = copy.deepcopy(RULES)
        bad['rules'][3]['match']['ids'].append('no.such.id')
        with self.assertRaisesRegex(ValueError, 'not in the catalog'):
            run1.reduce_catalog(self.full, bad)

    def test_module_built_from_the_reduced_catalog_never_dispatches_an_excluded_case(self):
        import build_iface_module as builder
        out = WORK / 'run1-module'
        if out.exists():
            shutil.rmtree(out)
        WORK.mkdir(parents=True, exist_ok=True)
        catalog = WORK / 'run1-catalog.json'
        catalog.write_text(json.dumps(self.reduced, sort_keys=True))
        blob = builder.build(out, catalog, 64 * 1024 * 1024)
        self.assertEqual(loader_blob.validate(blob.read_bytes())[0], 0)
        build = json.loads((out / 'build.json').read_text())
        marker, table_offset, capacity = builder.FW_DESCRIPTOR.unpack_from(
            blob.read_bytes(), 208)
        self.assertEqual(marker, b'PS5FWS1\0')
        self.assertEqual((table_offset, capacity),
                         (build['fw_table_offset'], build['fw_table_capacity']))
        self.assertEqual(table_offset % 4096, 0)
        self.assertGreater(capacity, 0)
        self.assertFalse(any(name.startswith(('-DPS5_BINDING_', '-DPS5_IFACE_RETVAL0_OFFSET='))
                             for name in build['compile_definitions']))
        self.assertEqual(build['run_excluded_case_count'], len(self.excluded))
        generated = (out / 'ps5_iface_families.generated.h').read_text()
        dispatched = {token for line in generated.splitlines() if line.startswith('    if (index ==')
                      for token in re.findall(r'PS5_CASE_[A-Z0-9_]+_INDEX', line)}
        defined = {d[2:].split('=')[0] for d in build['compile_definitions'] if d.startswith('-DPS5_CASE_')}
        for index, ident, _category in self.excluded:
            original = self.full['cases'][index]['binding']
            if original['kind'] != 'family':
                continue
            macro = original['macro'] + '_INDEX'
            self.assertIn(macro, defined, ident)            # compiled (family headers need the macro) ...
            self.assertNotIn(macro, dispatched, ident)      # ... but never dispatched
        kept = [c for c in self.reduced['cases'] if c['binding'] and c['binding']['kind'] == 'family']
        for case in kept:
            self.assertIn(case['binding']['macro'] + '_INDEX', dispatched, case['inventory_id'])
        # the same real module object answers the trivial FINI op (loader patch 60) and nothing else on op 3
        import os
        import subprocess
        golden = WORK / 'golden.bin'
        subprocess.run([sys.executable, str(ROOT / 'tools/ps5-fw-table-gen.py'),
                        '--golden-table', str(golden)],
                       check=True, capture_output=True, text=True)
        binary = WORK / 'iface_fini_host'
        subprocess.run(['cc', '-std=c11', '-Wall', '-Werror', '-o', str(binary),
                        str(ROOT / 'tests/ps5_iface_fini_host.c'),
                        str(out / 'iface-module.o')],
                       check=True, capture_output=True, text=True)
        done = subprocess.run([str(binary)], capture_output=True, text=True,
                              env={**os.environ, 'PS5_FW_GOLDEN_TABLE': str(golden)})
        self.assertEqual((done.returncode, done.stdout.strip()), (0, 'iface-fini-host: PASS'),
                         done.stderr)


class WideningBatches(unittest.TestCase):
    ALLOW = ['bindings_locking_sleep', 'bindings_credential_refcount', 'process_enumeration', 'bindings_process_enumeration',
             'bindings_user_copy', 'user_copy_gate', 'bindings_network', 'bindings_vfs_fd', 'bindings_fork_exec_signal',
             'bindings_shm_jit', 'memory_mapping', 'bindings_memory_mapping']

    @classmethod
    def setUpClass(cls):
        try:
            from ps5_catalog import generate
            cls.full = generate()
        except FileNotFoundError as error:
            raise unittest.SkipTest(f'survey inputs not installed on this host: {error}')

    def test_batches_are_disjoint_sized_ordered_and_audited(self):
        seen = set()
        for batch in range(3):
            catalog, excluded, candidates = run1.widen_catalog(self.full, RULES, self.ALLOW, batch, 10)
            running = [c['index'] for c in catalog['cases'] if run1.executes(c['binding'])]
            self.assertLessEqual(len(running), 10)
            self.assertFalse(seen & set(running))
            seen |= set(running)
            self.assertEqual(catalog['cases'][-1]['inventory_id'], 'ps5.user_exception_delivery.e27')
        self.assertTrue(candidates)

    def test_callback_phase_runs_only_when_explicitly_allowed_and_e27_never(self):
        catalog, _excluded, _c = run1.widen_catalog(self.full, RULES, self.ALLOW, 0, 1000)
        for case in catalog['cases']:
            if run1.executes(case['binding']):
                self.assertNotEqual(case['binding'].get('phase'), 'callback')
                self.assertNotEqual(case['binding']['kind'], 'user_exception')
        catalog, _excluded, _c = run1.widen_catalog(self.full, RULES, self.ALLOW + ['callback_phase'], 0, 1000)
        phases = [c['binding'].get('phase') for c in catalog['cases'] if run1.executes(c['binding'])]
        self.assertIn('callback', phases)
        self.assertFalse([c for c in catalog['cases'] if run1.executes(c['binding']) and c['binding']['kind'] == 'user_exception'])

    def test_base_cases_are_skipped_unless_asked(self):
        base = {c['index'] for c in self.full['cases'] if run1.executes(c['binding']) and
                not run1.case_categories(c, RULES)}
        catalog, _e, _c = run1.widen_catalog(self.full, RULES, self.ALLOW, 0, 1000)
        self.assertFalse(base & {c['index'] for c in catalog['cases'] if run1.executes(c['binding'])})


if __name__ == '__main__':
    unittest.main()
