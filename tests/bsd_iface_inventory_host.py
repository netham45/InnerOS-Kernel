#!/usr/bin/env python3
"""Host-only guard for the complete FreeBSD source-interface inventory."""

import sys
import copy
import importlib.util
import json
import hashlib
import subprocess
import tempfile
import unittest
from pathlib import Path
from types import SimpleNamespace

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'tools'))
SPEC = importlib.util.spec_from_file_location('bsd_iface_inventory', ROOT / 'tools/bsd-iface-inventory.py')
MODULE = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(MODULE)


def evidence(path):
    """The ledgers of the native 11.x/14.x qualification runs: artifacts/ is not part of this repository."""
    if not (ROOT / path).is_file():
        raise unittest.SkipTest(f'qualification ledger not in this tree: {path}')
    return json.loads((ROOT / path).read_text())


class BsdInterfaceInventory(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.inventory = MODULE.build(ROOT)

    def test_tracked_outputs_match_current_source(self):
        json_path = ROOT / 'artifacts/bsd-interface-inventory.json'
        md_path = ROOT / 'docs/BSD_INTERFACE_INVENTORY.md'
        if json_path.is_file():                         # generated, not tracked (artifacts/ is ignored)
            self.assertEqual(json.loads(json_path.read_text()), self.inventory)
        catalog_path = ROOT / 'kmod/lkl_ifacetest/iface_catalog.h'
        self.assertEqual(catalog_path.read_text(), MODULE.catalog_header(self.inventory))
        names = [entry['short_name'] for entry in self.inventory['entries']]
        self.assertEqual(len(names), len(set(names)))
        self.assertEqual(md_path.read_text(), MODULE.markdown(self.inventory))

    def test_external_header_paths_are_stable_in_private_snapshots(self):
        with tempfile.TemporaryDirectory() as directory:
            base = Path(directory)
            original = base / 'workspace/source'
            snapshot = base / 'build/private/source'
            external = base / 'workspace/native/sys/param.h'
            internal = snapshot / 'core/example.h'
            for path in (external, internal):
                path.parent.mkdir(parents=True, exist_ok=True)
                path.write_text('#define EXAMPLE 1\n')
            (original / '.git').mkdir(parents=True)
            (snapshot / '.private-source.json').write_text(
                json.dumps({'original_root': str(original)}))
            self.assertEqual(MODULE.bsd_iface_extract.Source(external, original).relative,
                             '../native/sys/param.h')
            self.assertEqual(MODULE.bsd_iface_extract.Source(external, snapshot).relative,
                             '../native/sys/param.h')
            self.assertEqual(MODULE.bsd_iface_extract.Source(internal, snapshot).relative,
                             'core/example.h')
            (snapshot / '.private-source.json').unlink()
            with self.assertRaisesRegex(ValueError,
                                        'external native headers require .private-source.json'):
                MODULE.bsd_iface_extract.Source(external, snapshot)
        marker = ROOT / '.private-source.json'
        worktree = (Path(json.loads(marker.read_text())['original_root'])
                    if marker.exists() else ROOT)
        with tempfile.TemporaryDirectory(dir=worktree / 'build') as directory:
            snapshot = Path(directory) / 'source'
            external = worktree / 'vendor/freebsd-src/sys/sys/param.h'
            self.assertTrue(external.is_file())
            self.assertEqual(MODULE.bsd_iface_extract.Source(external, snapshot).relative,
                             'vendor/freebsd-src/sys/sys/param.h')

    def test_catalog_excludes_only_proved_name_collisions(self):
        entries = MODULE.runnable_entries(self.inventory)
        self.assertEqual(sorted(entry['id'] for entry in entries),
                         self.inventory['runnable_ids'])
        excluded = [entry for entry in self.inventory['entries']
                    if entry['id'] not in self.inventory['runnable_ids']]
        for entry in excluded:
            self.assertEqual(entry['dependency_class'], 'non-dependency-name-collision')
            self.assertFalse(entry['native_binding_required'])
            self.assertFalse(entry['sites'])
            for site in entry['excluded_name_joins']:
                self.assertTrue(site['rejection_reason'])
                lines = (ROOT / site['path']).read_text().splitlines()
                self.assertGreater(site['line'], 0)
                self.assertLessEqual(site['line'], len(lines))
        if excluded:
            invalid = copy.deepcopy(self.inventory)
            bad = next(entry for entry in invalid['entries']
                       if entry['id'] == excluded[0]['id'])
            bad['native_binding_required'] = True
            with self.assertRaisesRegex(ValueError, 'Unproved false-join'):
                MODULE.runnable_entries(invalid)

    def test_every_declared_table_field_has_exactly_one_entry(self):
        header = MODULE.checker_module(ROOT).parse_headers(ROOT / 'core/include')
        MODULE.audit_contract(self.inventory['entries'], header)
        removed = [entry for entry in self.inventory['entries'] if entry['id'] != 'kimports.copyin']
        with self.assertRaisesRegex(ValueError, 'kimports.copyin'):
            MODULE.audit_contract(removed, header)

    def test_new_header_import_cannot_go_uninventoried(self):
        """Mutation of the real header, not a fabricated inventory entry."""
        checker = MODULE.checker_module(ROOT)
        with tempfile.TemporaryDirectory() as directory:
            include_dir = Path(directory)
            kimports = (ROOT / 'core/include/lkl_kimports.h').read_text()
            reserve = '    lkl_u64 reserved['
            self.assertEqual(kimports.count(reserve), 1,
                             'Mutation must insert a real field into the live table')
            kimports = kimports.replace(reserve,
                '    int (*inventory_new_import)(void);\n' + reserve, 1)
            marker = '#define LKL_KIMPORTS_OPTIONAL(X)'
            kimports = kimports.replace(marker, marker + ' X(inventory_new_import)', 1)
            (include_dir / 'lkl_kimports.h').write_text(kimports)
            (include_dir / 'lkl_kabi.h').write_text((ROOT / 'core/include/lkl_kabi.h').read_text())
            changed = checker.parse_headers(include_dir)
        with self.assertRaisesRegex(ValueError, 'kimports.inventory_new_import'):
            MODULE.audit_contract(self.inventory['entries'], changed)

    def test_loader_callback_parameters_are_not_native_interfaces(self):
        ids = {entry['id'] for entry in self.inventory['entries']}
        for parameter in ('alloc', 'reclaim'):
            self.assertNotIn('loader.' + parameter, ids)
        wait = next(entry for entry in self.inventory['entries']
                    if entry['id'] == 'loader.wait')
        self.assertEqual(wait['dependency_class'], 'non-dependency-name-collision')
        self.assertFalse(wait['native_binding_required'])
        self.assertFalse(wait['sites'])
        self.assertTrue(wait['excluded_name_joins'])
        self.assertEqual({site['local_declaration']['text']
                          for site in wait['excluded_name_joins']},
                         {'int (*wait)(void *)'})
        for native_call in ('loader.pause', 'loader.vm_page_reclaim_contig',
                            'loader.vm_page_alloc_noobj_contig'):
            self.assertIn(native_call, ids)

    def test_callback_binding_exclusion_is_scoped_and_name_independent(self):
        extractor = MODULE.bsd_iface_extract
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / 'callbacks.h'
            path.write_text(
                'static inline void *ladder(void *ctx, '
                'void *(*alloc_step)(void *), int (*reclaim_step)(void *), '
                'int (*wait_step)(void *)) {\n'
                '  void *result = alloc_step(ctx);\n'
                '  if (reclaim_step(ctx)) wait_step(ctx);\n'
                '  return result;\n'
                '}\n'
                'static inline void outside(void) { alloc_step(0); }\n')
            source = extractor.Source(path, directory)
            bindings = extractor._local_bindings(source, SimpleNamespace(types={}))
            for parameter in ('alloc_step', 'reclaim_step', 'wait_step'):
                self.assertIn(parameter, bindings['ladder'])
                self.assertNotIn(parameter, bindings.get('outside', {}))
                for binding in bindings['ladder'][parameter]:
                    self.assertIn('(*' + parameter + ')',
                                  binding['declaration']['text'])

    def _assert_native_execution(self, inventory_id, execution, require_receipt=False):
        for tier in ('11.4', '14.4'):
            evidence = execution[tier]
            self.assertTrue(evidence, inventory_id)
            for proof in evidence:
                lines = (ROOT / proof['ledger']).read_text().splitlines()
                row = json.loads(lines[proof['line'] - 1])
                self.assertEqual(row['inventory_id'], inventory_id)
                self.assertEqual(row['tier'], tier)
                self.assertEqual(row['status'], 'pass')
                self.assertEqual(row['backend'], 'native')
                self.assertGreater(row['checks'], 0)
                if require_receipt:
                    self.assertTrue(row['qualified'])
                    self.assertEqual(row['failed_checks'], 0)
                    for key in ('exit_status', 'ioctl_exit_status',
                                'child_exit_status', 'child_signal',
                                'source_command_exit_status'):
                        self.assertEqual(row[key], 0)
                    self.assertFalse(row['source_timed_out'])
                    receipt = json.loads((ROOT / row['source_receipt']).read_text())
                    self.assertEqual(receipt['exit_status'], 0)
                    self.assertFalse(receipt['timed_out'])
                    source_row = json.loads(receipt['stdout'].splitlines()[
                        row['source_stdout_line'] - 1])
                    for key in ('inventory_id', 'tier', 'backend', 'status',
                                'qualified', 'checks', 'failed_checks',
                                'exit_status', 'ioctl_exit_status',
                                'child_exit_status', 'child_signal'):
                        self.assertEqual(row[key], source_row[key])

    def test_v161_join_preserves_retirements_and_original605(self):
        join = evidence('artifacts/bsd-interface-v161-join.json')
        entries = {id for row in join['entries'] for id in row['current_ids']}
        entries.update(row['id'] for row in join['new_contracts'])
        self.assertEqual(len(entries), join['current_retained_entries'])
        retired = [row for row in join['entries']
                   if row['disposition'] == 'retired_actual_use']
        self.assertEqual({row['previous_id'] for row in retired},
                         {'loader.VM_ALLOC_WAITOK', 'loader.VM_WAIT', 'loader.vm_wait'})
        for row in retired:
            self.assertTrue(row['previous_sites'])
            self.assertIn('removed from loader in v16.1', row['reason'])
            self.assertNotIn(row['previous_id'], entries)
            self.assertTrue(set(row['replacement_ids']) <= entries)
        original = join['original605']['entries']
        self.assertEqual(len(original), 605)
        self.assertEqual(len({row['original_id'] for row in original}), 605)
        for row in original:
            self.assertTrue(row['reason'])
            self.assertTrue(set(row['current_ids']) <= entries)
        for contract in join['new_contracts']:
            self._assert_native_execution(contract['id'], contract['native_execution'])

    def test_v162_join_accounts_for_every_current_and_original_contract(self):
        join = evidence('artifacts/bsd-interface-v162-join.json')
        parent_path = ROOT / join['previous_join']
        parent = json.loads(parent_path.read_text())
        self.assertEqual(join['previous_join_sha256'],
                         hashlib.sha256(parent_path.read_bytes()).hexdigest())
        self.assertEqual(join['previous_retained_entries'],
                         parent['current_retained_entries'])
        self.assertEqual(join['previous_inventory_sha256'],
                         parent['current_inventory_sha256'])
        delta = evidence('artifacts/bsd-interface-v163-checkpoint-delta.json')
        sealed = subprocess.run(
            ['git', 'show', delta['baseline_commit'] + ':artifacts/bsd-interface-inventory.json'],
            cwd=ROOT, capture_output=True, check=True).stdout
        self.assertEqual(delta['baseline_inventory_sha256'],
                         hashlib.sha256(sealed).hexdigest())
        historical = json.loads(sealed)
        entries = {entry['id']: entry for entry in historical['entries']}
        self.assertEqual(join['current_retained_entries'], len(entries))
        self.assertEqual(join['current_runnable_contracts'],
                         len(historical['runnable_ids']))
        self.assertEqual(join['current_inventory_sha256'],
                         hashlib.sha256(sealed).hexdigest())
        current = {entry['id']: entry for entry in self.inventory['entries']}
        self.assertEqual(delta['current_inventory_sha256'], hashlib.sha256(
            (ROOT / 'artifacts/bsd-interface-inventory.json').read_bytes()).hexdigest())
        added = {entry['id']: entry for entry in delta['entries']}
        self.assertEqual(set(current) - set(entries), set(added))
        self.assertFalse(set(entries) - set(current))
        for inventory_id, record in added.items():
            entry = current[inventory_id]
            sites = entry['sites'] or entry['excluded_name_joins']
            self.assertTrue(sites)
            self.assertEqual(record['source'],
                             f"{sites[0]['path']}:{sites[0]['line']}")
            for field in ('category', 'native_binding_required', 'dependency_class'):
                self.assertEqual(record[field], entry[field])
            self.assertEqual(record['tier_results'],
                             {tier: {'status': 'not_executed', 'evidence': []}
                              for tier in ('11.4', '14.4')}
                             if entry['native_binding_required'] else {})
        self.assertEqual(len(join['entries']), join['previous_retained_entries'])
        self.assertEqual(len({row['previous_id'] for row in join['entries']}),
                         join['previous_retained_entries'])
        accounted = {id for row in join['entries'] for id in row['current_ids']}
        accounted.update(row['id'] for row in join['new_contracts'])
        self.assertEqual(accounted, set(entries))
        revised = [row for row in join['entries']
                   if row['disposition'] == 'superseded_layout_assert']
        self.assertFalse([row for row in join['entries']
                          if row['disposition'] == 'retired_actual_use'])
        for row in revised:
            self.assertNotIn(row['previous_id'], entries)
            self.assertEqual(len(row['current_ids']), 1)
            current = entries[row['current_ids'][0]]
            self.assertEqual(row['previous_declaration']['path'],
                             current['declaration']['path'])
            self.assertNotEqual(row['previous_declaration']['text'],
                                current['declaration']['text'])
            self.assertTrue(row['reason'])
        original = join['original605']['entries']
        self.assertEqual(len(original), 605)
        self.assertEqual(len({row['original_id'] for row in original}), 605)
        self.assertEqual(join['original605']['dispositions'],
                         parent['original605']['dispositions'])
        for row in original:
            self.assertTrue(row['reason'])
            self.assertTrue(set(row['current_ids']) <= set(entries))
        proved_ids = set()
        for contract in join['new_contracts']:
            self._assert_native_execution(contract['id'], contract['native_execution'],
                                          require_receipt=True)
            proved_ids.add(contract['id'])
        for row in revised:
            inventory_id = row['current_ids'][0]
            self._assert_native_execution(inventory_id, row['native_execution'],
                                          require_receipt=True)
            proved_ids.add(inventory_id)
        previous_ids = {row['previous_id'] for row in join['entries']}
        self.assertEqual(proved_ids, set(entries) - previous_ids)

    def test_ps5_checker_result_is_not_misreported_as_a_real_ps5_run(self):
        self.assertFalse(self.inventory['provenance']['ps5_dump_available'])
        for entry in self.inventory['entries']:
            self.assertNotIn('passed', entry['ps5_table_check']['status'].lower(), entry['id'])
            for tier in ('11.4', '14.4'):
                self.assertIn(tier, entry['native'], entry['id'])

    def _assert_readside_native_proof(self, delta, proof, verify_receipts=True):
        """Executed results are separate from the historical source-only delta."""
        expected = {entry['id'] for entry in delta['entries']
                    if entry['source'].startswith('core/vec/vec_internal.h:')}
        self.assertTrue(expected)
        self.assertTrue(expected <= set(self.inventory['runnable_ids']))
        self.assertEqual(proof['schema_version'], 1)
        # These streamed results were compiled from the FSBASE checkpoint,
        # not from the current catalog, which later checkpoints may extend.
        # Resolve the ancestor from the archive's original checkout: a
        # detached git-archive source itself has no .git directory.
        marker = ROOT / '.private-source.json'
        source_root = (Path(json.loads(marker.read_text())['original_root'])
                       if marker.exists() else ROOT)
        ancestor = '99b86ff7b41cbf21f6f153b2f458bc0443a381ab'
        for path, digest in proof['compiled_source_sha256'].items():
            if (source_root / '.git').exists():
                result = subprocess.run(
                    ['git', '-C', str(source_root), 'show', f'{ancestor}:{path}'],
                    capture_output=True)
                self.assertEqual(result.returncode, 0,
                                 (ancestor, path, result.stderr.decode(errors='replace')))
                source_bytes = result.stdout
            else:
                # Fail closed if the source no longer matches and the
                # historical checkout is unavailable.
                source_bytes = (ROOT / path).read_bytes()
            self.assertEqual(hashlib.sha256(source_bytes).hexdigest(),
                             digest, (ancestor, path))

        tiers = {'11.0', '11.4', '14.4'}
        self.assertEqual(set(proof['stages']), tiers)
        for tier, stage in proof['stages'].items():
            receipt = stage['receipt']
            self.assertEqual(receipt['exit_status'], 0, tier)
            self.assertEqual(receipt['blob_sha256'], proof['test_blob_sha256'], tier)
            self.assertEqual(receipt['kind'], 'stage', tier)

        # The original streamed RESULT files are optional in a detached
        # checkout; the tracked ledger embeds their exact records and hashes.
        seen = set()
        for item in proof['results']:
            row = item['result']
            key = (item['inventory_id'], item['tier'])
            self.assertNotIn(key, seen)
            seen.add(key)
            self.assertIn(item['inventory_id'], expected)
            self.assertIn(item['tier'], tiers)
            self.assertEqual(row['inventory_id'], item['inventory_id'])
            self.assertEqual(row['tier'], item['tier'])
            self.assertEqual(row['firmware'], item['tier'])
            self.assertEqual(row['kind'], 'RESULT')
            self.assertEqual(row['backend'], 'native')
            self.assertEqual(row['target'], 'freebsd')
            self.assertEqual(row['build_target'], 'freebsd')
            self.assertEqual(row['status'], 'pass')
            self.assertTrue(row['qualified'])
            self.assertGreater(row['checks'], 0)
            self.assertEqual(row['failed_checks'], 0)
            for field in ('exit_status', 'cli_exit_status',
                          'ioctl_exit_status', 'child_exit_status', 'child_signal'):
                self.assertEqual(row[field], 0, (key, field))
            # Cross-check original streamed RESULT bytes whenever those receipts
            # are present; the tracked record remains valid in a clean archive.
            original = source_root / item['source_receipt']
            if verify_receipts and original.exists():
                self.assertEqual(hashlib.sha256(original.read_bytes()).hexdigest(),
                                 item['source_sha256'], key)
                self.assertEqual(json.loads(original.read_text()), row, key)
        self.assertEqual(seen, {(inventory_id, tier)
                                for inventory_id in expected for tier in tiers})

        conditional = [entry for entry in delta['entries']
                       if entry.get('tier_condition')]
        self.assertEqual(len(conditional), 1)
        guard = conditional[0]
        self.assertIn(guard['id'], expected)
        self.assertEqual(guard['tier_condition'], {
            'tier': '11.0',
            'mode': 'guarded-unavailable',
            'proof': 'artifacts/bsd-interface-v163-readside-native-proof-v2.json',
        })
        for item in proof['results']:
            row = item['result']
            if (item['inventory_id'], item['tier']) == (guard['id'], '11.0'):
                self.assertEqual(
                    row['detail'],
                    'mode=guarded-unavailable; authoritative PCB path; CR4.FSGSBASE=0')
                self.assertGreaterEqual(row['checks'], 7)
            else:
                self.assertEqual(row['detail'], '',
                                 (item['inventory_id'], item['tier']))

    def test_readside_native_proof_and_tier_conditional_guard(self):
        delta = evidence('artifacts/bsd-interface-v163-checkpoint-delta.json')
        proof = json.loads((ROOT / 'artifacts/bsd-interface-v163-readside-native-proof-v2.json').read_text())
        self._assert_readside_native_proof(delta, proof)
        # A changed claimed source digest must fail even when the current
        # generated catalog legitimately differs from the historical one.
        broken = copy.deepcopy(proof)
        source = 'kmod/lkl_ifacetest/iface_catalog.h'
        broken['compiled_source_sha256'][source] = '0' * 64
        with self.assertRaises(AssertionError):
            self._assert_readside_native_proof(delta, broken, verify_receipts=False)


        # Removing the positive CR4-off/PCB witness must fail closed.
        broken = copy.deepcopy(proof)
        guarded = next(item for item in broken['results']
                       if item['tier'] == '11.0' and
                       item['result']['detail'].startswith('mode=guarded-unavailable'))
        guarded['result']['detail'] = ''
        with self.assertRaises(AssertionError):
            self._assert_readside_native_proof(delta, broken, verify_receipts=False)
        broken = copy.deepcopy(delta)
        next(entry for entry in broken['entries']
             if entry.get('tier_condition')).pop('tier_condition')
        with self.assertRaises(AssertionError):
            self._assert_readside_native_proof(broken, proof)


    def _assert_hostops_native_proof(self, delta, proof, verify_receipts=True):
        """Pin the HostOps stock-tier calls to their actual compiled source and run."""
        return self._assert_native_stream_proof(
            delta, proof, 'artifacts/bsd-interface-v163-hostops-native-proof.json', 284,
            self._proof_ids('phase-a', 'shm', 'smp', 'b4', 'smpa', 'kq', 'b3', 'fp', 'b6', 'sl', 'b9b'), verify_receipts)

    PROOF_FILES = {'phase-a': 'wayland-bridge-phase-a', 'shm': 'wayland-bridge', 'smp': 'smp-rendezvous', 'b4': 'memfd-objects', 'smpa': 'smp-rendezvous-action', 'kq': 'kq-op', 'b3': 'gpu-layout', 'fp': 'fault-profile-ext', 'b6': 'audio-layout', 'sl': 'socket-lock', 'b9b': 'relay-imports'}

    def _proof_ids(self, *keys):
        """Delta IDs pinned by the later socket-bridge / shared-memory / smp_rendezvous proofs (nothing for a proof absent from this tree)."""
        ids = set()
        for key in keys:
            path = ROOT / f'artifacts/bsd-interface-v163-{self.PROOF_FILES[key]}-native-proof.json'
            if path.exists():
                ids |= set(json.loads(path.read_text())['inventory_ids'])
        return ids

    def _assert_native_stream_proof(self, delta, proof, proof_file, file_count, later_ids, verify_receipts):
        """Pin new stock-tier calls to their actual compiled source and run.  `later_ids` are
        the delta IDs added after this proof's baseline by a later, separately pinned proof."""
        marker = ROOT / '.private-source.json'
        source_root = (Path(json.loads(marker.read_text())['original_root'])
                       if marker.exists() else ROOT)
        baseline = subprocess.run(
            ['git', '-C', str(source_root), 'show',
             proof['baseline_source_commit'] +
             ':artifacts/bsd-interface-v163-checkpoint-delta.json'],
            capture_output=True)
        self.assertEqual(baseline.returncode, 0, baseline.stderr)
        previous = {entry['id'] for entry in json.loads(baseline.stdout)['entries']}
        current = {entry['id'] for entry in delta['entries']}
        new_ids = current - previous - later_ids
        self.assertEqual(set(proof['inventory_ids']), new_ids)
        self.assertTrue(new_ids <= set(self.inventory['runnable_ids']))
        self.assertEqual(proof['schema_version'], 1)

        # In a future checkout the sources may have changed. The first commit
        # adding this ledger pins the historical source without embedding a
        # circular commit SHA in the ledger itself.
        sources = proof['compiled_source_sha256']
        self.assertEqual(sources['kmod/lkl_ifacetest/iface_catalog.h'],
                         proof['catalog_sha256'])
        self.assertTrue(sources)
        current_sources = all(
            (ROOT / path).exists() and
            hashlib.sha256((ROOT / path).read_bytes()).hexdigest() == digest
            for path, digest in sources.items())
        if not current_sources:
            first = subprocess.run(
                ['git', '-C', str(source_root), 'log', '--diff-filter=A',
                 '--format=%H', '--', proof_file],
                capture_output=True, text=True)
            self.assertEqual(first.returncode, 0, first.stderr)
            added = first.stdout.splitlines()
            self.assertEqual(len(added), 1, added)
            for path, digest in sources.items():
                historical = subprocess.run(
                    ['git', '-C', str(source_root), 'show', added[0] + ':' + path],
                    capture_output=True)
                self.assertEqual(historical.returncode, 0, (added[0], path))
                self.assertEqual(hashlib.sha256(historical.stdout).hexdigest(),
                                 digest, (added[0], path))

        manifest = proof['compiled_source_manifest']
        self.assertEqual(manifest['file_count'], file_count)
        archive_root = source_root / proof['compiled_source_archive']
        manifest_file = source_root / manifest['path']
        if verify_receipts and manifest_file.exists():
            raw = manifest_file.read_bytes()
            self.assertEqual(hashlib.sha256(raw).hexdigest(), manifest['sha256'])
            self.assertEqual(len(raw.splitlines()), manifest['file_count'])
            if archive_root.exists():
                for path, digest in sources.items():
                    self.assertEqual(
                        hashlib.sha256((archive_root / path).read_bytes()).hexdigest(),
                        digest, path)

        tiers = {'14.4', '11.4', '11.0'}
        self.assertEqual(set(proof['tiers']), tiers)
        self.assertEqual(len(proof['results']), len(new_ids) * len(tiers))
        for tier, record in proof['tiers'].items():
            stage, build, runner = (record[key] for key in ('stage', 'build', 'runner'))
            self.assertEqual(stage['receipt']['kind'], 'stage')
            self.assertEqual(stage['receipt']['exit_status'], 0)
            self.assertEqual(stage['receipt']['blob_sha256'], proof['test_blob_sha256'])
            self.assertEqual(stage['receipt']['loader_sha256'], build['loader_sha256'])
            self.assertEqual(runner['receipt']['kind'], 'interface_run')
            self.assertEqual(runner['receipt']['target'], 'freebsd')
            self.assertEqual(runner['receipt']['firmware'], tier)
            self.assertEqual(runner['receipt']['selected'],
                             len(new_ids) + len(proof.get('also_run_inventory_ids', [])))
            self.assertEqual(runner['receipt']['failures'], 0)
            self.assertEqual(runner['receipt']['exit_status'], 0)
            for source in (stage, build, runner):
                original = source_root / source['source_receipt']
                if verify_receipts and original.exists():
                    self.assertEqual(hashlib.sha256(original.read_bytes()).hexdigest(),
                                     source['source_sha256'], original)
            if verify_receipts and (source_root / build['source_receipt']).exists():
                build_text = (source_root / build['source_receipt']).read_text()
                self.assertIn('BUILD_OK', build_text)
                for digest in (build['module_sha256'], build['loader_sha256'],
                               build['cli_sha256'], proof['catalog_sha256']):
                    self.assertIn(' = ' + digest, build_text)

        seen = set()
        for item in proof['results']:
            key = item['inventory_id'], item['tier']
            self.assertNotIn(key, seen)
            seen.add(key)
            self.assertIn(key[0], new_ids)
            self.assertIn(key[1], tiers)
            row = item['result']
            self.assertEqual(row['inventory_id'], key[0])
            self.assertEqual(row['tier'], row['firmware'])
            self.assertEqual(row['firmware'], key[1])
            self.assertEqual(row['run_id'],
                             proof['tiers'][key[1]]['runner']['receipt']['run_id'])
            for field, expected in (('kind', 'RESULT'), ('backend', 'native'),
                                    ('target', 'freebsd'), ('build_target', 'freebsd'),
                                    ('status', 'pass'), ('qualified', True),
                                    ('failed_checks', 0), ('exit_status', 0),
                                    ('cli_exit_status', 0), ('ioctl_exit_status', 0),
                                    ('child_exit_status', 0), ('child_signal', 0)):
                self.assertEqual(row[field], expected, (key, field))
            self.assertGreater(row['checks'], 0, key)
            # These 11.x interfaces must positively verify the alternative
            # selected loader path, not pass for an unavailable symbol.
            if key[0] == 'loader.vm_free_count' and key[1].startswith('11.'):
                self.assertIn("selected path is vm_cnt.v_free_count", row['detail'])
            if key[0] == 'symbol.vm_ndomains' and key[1].startswith('11.'):
                self.assertIn('11.x guard: no vm_ndomains symbol use; '
                              'single-domain pagedaemon_wakeup() path', row['detail'])
            original = source_root / item['source_receipt']
            if verify_receipts and original.exists():
                self.assertEqual(hashlib.sha256(original.read_bytes()).hexdigest(),
                                 item['source_sha256'], key)
                self.assertEqual(json.loads(original.read_text()), row, key)
        self.assertEqual(seen, {(entry, tier) for entry in new_ids for tier in tiers})

    def test_hostops_native_proof_records_eight_new_ids_on_three_stock_tiers(self):
        delta = evidence('artifacts/bsd-interface-v163-checkpoint-delta.json')
        proof = json.loads((ROOT / 'artifacts/bsd-interface-v163-hostops-native-proof.json').read_text())
        self._assert_hostops_native_proof(delta, proof)
        broken = copy.deepcopy(proof)
        broken['results'][0]['result']['status'] = 'NOT_IMPLEMENTED'
        with self.assertRaises(AssertionError):
            self._assert_hostops_native_proof(delta, broken, verify_receipts=False)
        broken = copy.deepcopy(proof)
        broken['compiled_source_sha256']['kmod/lkl_ifacetest/iface_symbol.c'] = '0' * 64
        with self.assertRaises(AssertionError):
            self._assert_hostops_native_proof(delta, broken, verify_receipts=False)
        broken = copy.deepcopy(proof)
        guarded = next(item for item in broken['results']
                       if item['inventory_id'] == 'symbol.vm_ndomains' and
                       item['tier'] == '11.0')
        guarded['result']['detail'] = ''
        with self.assertRaises(AssertionError):
            self._assert_hostops_native_proof(delta, broken, verify_receipts=False)

    def _assert_proof_is_pinned(self, proof, run, source_key):
        """A bad status, a changed pinned source digest, a missing result or a failed runner must each be rejected."""
        broken = copy.deepcopy(proof)
        broken['results'][0]['result']['status'] = 'NOT_IMPLEMENTED'
        with self.assertRaises(AssertionError):
            run(broken, False)
        broken = copy.deepcopy(proof)
        broken['compiled_source_sha256'][source_key] = '0' * 64
        with self.assertRaises(AssertionError):
            run(broken, False)
        broken = copy.deepcopy(proof)
        broken['results'].pop()
        with self.assertRaises(AssertionError):
            run(broken, False)
        broken = copy.deepcopy(proof)
        broken['tiers']['11.0']['runner']['receipt']['failures'] = 1
        with self.assertRaises(AssertionError):
            run(broken, False)

    def test_socket_bridge_layout_native_proof_records_two_ids_on_three_stock_tiers(self):
        delta = evidence('artifacts/bsd-interface-v163-checkpoint-delta.json')
        proof_file = 'artifacts/bsd-interface-v163-wayland-bridge-phase-a-native-proof.json'
        proof = json.loads((ROOT / proof_file).read_text())
        # IDs added to the delta after this proof's baseline (the shared-memory window slice) are not its own.
        run = lambda p, receipts=True: self._assert_native_stream_proof(
            delta, p, proof_file, 242, self._proof_ids('shm', 'smp', 'b4', 'smpa', 'kq', 'b3', 'fp', 'b6', 'sl', 'b9b'), receipts)
        run(proof)
        self.assertEqual({'inline.core.bridge.bridge.c.layout_assert.996fc4a33390',
                          'inline.core.bridge.bridge.c.layout_assert.c4285c8d11c0'}, set(proof['inventory_ids']))
        for item in proof['results']:
            self.assertGreaterEqual(item['result']['checks'], 3, (item['inventory_id'], item['tier']))
            self.assertEqual(item['result']['detail'], '', (item['inventory_id'], item['tier']))
        self._assert_proof_is_pinned(proof, run, 'kmod/lkl_ifacetest/iface_inline.c')

    def test_shared_memory_window_native_proof_records_thirteen_ids_on_three_stock_tiers(self):
        delta = evidence('artifacts/bsd-interface-v163-checkpoint-delta.json')
        proof_file = 'artifacts/bsd-interface-v163-wayland-bridge-native-proof.json'
        proof = json.loads((ROOT / proof_file).read_text())
        run = lambda p, receipts=True: self._assert_native_stream_proof(
            delta, p, proof_file, 238, self._proof_ids('smp', 'b4', 'smpa', 'kq', 'b3', 'fp', 'b6', 'sl', 'b9b'), receipts)
        run(proof)
        ids = set(proof['inventory_ids'])
        self.assertEqual(13, len(ids))
        # The same streamed runs also covered the two phase (a) layout IDs, whose own proof is the phase (a) file: they are
        # recorded here only as additionally selected, never counted as this proof's results.
        self.assertEqual(['inline.core.bridge.bridge.c.layout_assert.996fc4a33390',
                          'inline.core.bridge.bridge.c.layout_assert.c4285c8d11c0'], proof['also_run_inventory_ids'])
        self.assertFalse(ids & set(proof['also_run_inventory_ids']))
        # The five optional imports and their loader providers are among them, each with a real case on every tier.
        self.assertLessEqual({'kimports.shm_map', 'kimports.shm_unmap', 'kimports.pmap_kextract', 'kimports.m_get2',
                              'kimports.shm_file_info'}, ids)
        for item in proof['results']:
            row = item['result']
            if item['inventory_id'].startswith('kimports.'):
                # Not a bound-pointer check: dozens of independent observations per import and tier.
                self.assertGreaterEqual(row['checks'], 20, (item['inventory_id'], item['tier']))
            self.assertEqual(row['detail'], '', (item['inventory_id'], item['tier']))
        self._assert_proof_is_pinned(proof, run, 'kmod/lkl_loader/lkl_tables.c')

    def test_smp_rendezvous_native_proof_records_three_ids_on_three_stock_tiers(self):
        delta = evidence('artifacts/bsd-interface-v163-checkpoint-delta.json')
        proof_file = 'artifacts/bsd-interface-v163-smp-rendezvous-native-proof.json'
        proof = json.loads((ROOT / proof_file).read_text())
        run = lambda p, receipts=True: self._assert_native_stream_proof(
            delta, p, proof_file, 246, self._proof_ids('b4', 'smpa', 'kq', 'b3', 'fp', 'b6', 'sl', 'b9b'), receipts)
        run(proof)
        self.assertEqual({'kimports.smp_rendezvous', 'loader.smp_rendezvous', 'hook.kimports.smp_rendezvous.setup'},
                         set(proof['inventory_ids']))
        for item in proof['results']:
            # Per-CPU, per-phase observations, never a bound-pointer check.
            self.assertGreaterEqual(item['result']['checks'], 12, (item['inventory_id'], item['tier']))
            self.assertEqual(item['result']['detail'], '', (item['inventory_id'], item['tier']))
        self._assert_proof_is_pinned(proof, run, 'kmod/lkl_loader/lkl_tables.c')

    def _assert_b4_details(self, proof):
        for item in proof['results']:
            row = item['result']
            self.assertGreaterEqual(row['checks'], 30, (item['inventory_id'], item['tier']))
            # The tier-selected thunk path is positively proven in the RESULT detail (11.x guard: no kern_shm_open2; 14.x: kern_shm_open2).
            if item['inventory_id'] in ('kimports.shm_create', 'loader.kern_shm_open', 'loader.kern_shm_open2', 'loader.SHM_ANON', 'loader.O_RDWR'):
                if item['tier'].startswith('11.'):
                    self.assertIn('11.x guard: no kern_shm_open2 symbol', row['detail'], (item['inventory_id'], item['tier']))
                else:
                    self.assertIn('shm_create = kern_shm_open2(SHM_ANON, O_RDWR)', row['detail'], (item['inventory_id'], item['tier']))
            else:
                self.assertEqual(row['detail'], '', (item['inventory_id'], item['tier']))

    def test_memfd_object_native_proof_records_seven_ids_on_three_stock_tiers(self):
        delta = evidence('artifacts/bsd-interface-v163-checkpoint-delta.json')
        proof_file = 'artifacts/bsd-interface-v163-memfd-objects-native-proof.json'
        proof = json.loads((ROOT / proof_file).read_text())
        run = lambda p, receipts=True: self._assert_native_stream_proof(delta, p, proof_file, 246, self._proof_ids('smpa', 'kq', 'b3', 'fp', 'b6', 'sl', 'b9b'), receipts)
        run(proof)
        self.assertEqual({'kimports.shm_create', 'kimports.kern_ftruncate', 'loader.kern_ftruncate', 'loader.kern_shm_open', 'loader.kern_shm_open2',
                          'loader.SHM_ANON', 'loader.O_RDWR'}, set(proof['inventory_ids']))
        # The same runs also executed the changed phase (b) shm_map case (offset windows); recorded as additionally selected, never as this proof's results.
        self.assertEqual(['kimports.shm_map', 'loader.shm_map'], proof['also_run_inventory_ids'])
        self._assert_b4_details(proof)
        self._assert_proof_is_pinned(proof, run, 'kmod/lkl_loader/lkl_tables.c')
        broken = copy.deepcopy(proof)
        guarded = next(item for item in broken['results'] if item['inventory_id'] == 'loader.kern_shm_open2' and item['tier'] == '11.0')
        guarded['result']['detail'] = ''
        with self.assertRaises(AssertionError):
            self._assert_b4_details(broken)
    def test_smp_rendezvous_action_hook_native_proof_on_three_stock_tiers(self):
        delta = evidence('artifacts/bsd-interface-v163-checkpoint-delta.json')
        proof_file = 'artifacts/bsd-interface-v163-smp-rendezvous-action-native-proof.json'
        proof = json.loads((ROOT / proof_file).read_text())
        run = lambda p, receipts=True: self._assert_native_stream_proof(delta, p, proof_file, 246, self._proof_ids('kq', 'b3', 'fp', 'b6', 'sl', 'b9b'), receipts)
        run(proof)
        self.assertEqual(['hook.kimports.smp_rendezvous.action'], proof['inventory_ids'])
        for item in proof['results']:
            self.assertGreaterEqual(item['result']['checks'], 12, (item['inventory_id'], item['tier']))
            self.assertEqual(item['result']['detail'], '', (item['inventory_id'], item['tier']))
        # The proof pins the core call site that makes the action a hook: the strict guard sees the same source the VM ran against.
        self.assertIn('core/proc/proc_xstate.c', proof['compiled_source_sha256'])
        self._assert_proof_is_pinned(proof, run, 'core/proc/proc_xstate.c')

    def test_kq_op_native_proof_records_twenty_eight_ids_on_three_stock_tiers(self):
        delta = evidence('artifacts/bsd-interface-v163-checkpoint-delta.json')
        proof_file = 'artifacts/bsd-interface-v163-kq-op-native-proof.json'
        proof = json.loads((ROOT / proof_file).read_text())
        run = lambda p, receipts=True: self._assert_native_stream_proof(delta, p, proof_file, 246, self._proof_ids('b3', 'fp', 'b6', 'sl', 'b9b'), receipts)
        run(proof)
        ids = set(proof['inventory_ids'])
        self.assertEqual(28, len(ids))
        self.assertIn('kimports.kq_op', ids)
        for item in proof['results']:
            row = item['result']
            # Real kqueue events on real pipes / sockets, clock-measured timeouts, a second thread: dozens of independent observations per ID and tier.
            self.assertGreaterEqual(row['checks'], 90, (item['inventory_id'], item['tier']))
            self.assertEqual(row['detail'], '', (item['inventory_id'], item['tier']))
        self._assert_proof_is_pinned(proof, run, 'kmod/lkl_loader/lkl_tables.c')

    def test_gpu_layout_native_proof_records_three_ids_on_three_stock_tiers(self):
        delta = evidence('artifacts/bsd-interface-v163-checkpoint-delta.json')
        proof_file = 'artifacts/bsd-interface-v163-gpu-layout-native-proof.json'
        proof = json.loads((ROOT / proof_file).read_text())
        run = lambda p, receipts=True: self._assert_native_stream_proof(delta, p, proof_file, 253, self._proof_ids('fp', 'b6', 'sl', 'b9b'), receipts)
        run(proof)
        self.assertEqual({'inline.core.dev.dev_gpu_vtest.c.layout_assert.c4285c8d11c0', 'inline.core.dev.dev_gpu_vtest.c.layout_assert.996fc4a33390',
                          'inline.core.dev.dev_gpu.h.layout_assert.6af1c6ead2d4'}, set(proof['inventory_ids']))
        for item in proof['results']:
            row = item['result']
            # The virtio-gpu wire structure case compares 27 native layout values with the specification table.
            self.assertGreaterEqual(row['checks'], 3 if 'vtest' in item['inventory_id'] else 27, (item['inventory_id'], item['tier']))
            self.assertEqual(row['detail'], '', (item['inventory_id'], item['tier']))
        # The proof pins the asserting sources and the layout probe the VM ran.
        for path in ('core/dev/dev_gpu.h', 'core/dev/dev_gpu_vtest.c', 'kmod/lkl_ifacetest/iface_gpu_layout.c'):
            self.assertIn(path, proof['compiled_source_sha256'])
        self._assert_proof_is_pinned(proof, run, 'kmod/lkl_ifacetest/iface_gpu_layout.c')

    def test_fault_profile_ext_mirror_native_proof_on_three_stock_tiers(self):
        delta = evidence('artifacts/bsd-interface-v163-checkpoint-delta.json')
        proof_file = 'artifacts/bsd-interface-v163-fault-profile-ext-native-proof.json'
        proof = json.loads((ROOT / proof_file).read_text())
        run = lambda p, receipts=True: self._assert_native_stream_proof(delta, p, proof_file, 253, self._proof_ids('b6', 'sl', 'b9b'), receipts)
        run(proof)
        self.assertEqual(['inline.core.entry.snap_kernel_internal.h.layout_assert.b37216b8ad58'], proof['inventory_ids'])
        for item in proof['results']:
            self.assertGreaterEqual(item['result']['checks'], 12, (item['inventory_id'], item['tier']))
            self.assertEqual(item['result']['detail'], '', (item['inventory_id'], item['tier']))
        # The proof pins the asserting header and the case the VM ran; the sealed 36-word assertion is still catalogued with its own case.
        for path in ('core/entry/snap_kernel_internal.h', 'kmod/lkl_ifacetest/iface_entry_layouts.c'):
            self.assertIn(path, proof['compiled_source_sha256'])
        self.assertIn('inline.core.entry.snap_kernel_internal.h.layout_assert.79d986cd584c', self.inventory['runnable_ids'])
        self._assert_proof_is_pinned(proof, run, 'core/entry/snap_kernel_internal.h')

    def test_audio_layout_native_proof_records_three_ids_on_three_stock_tiers(self):
        delta = evidence('artifacts/bsd-interface-v163-checkpoint-delta.json')
        proof_file = 'artifacts/bsd-interface-v163-audio-layout-native-proof.json'
        proof = json.loads((ROOT / proof_file).read_text())
        run = lambda p, receipts=True: self._assert_native_stream_proof(delta, p, proof_file, 257, self._proof_ids('sl', 'b9b'), receipts)
        run(proof)
        self.assertEqual({'inline.core.dev.dev_snd_pa.c.layout_assert.c4285c8d11c0', 'inline.core.dev.dev_snd_pa.c.layout_assert.996fc4a33390',
                          'inline.core.dev.dev_snd.h.layout_assert.d723f4ecc0e0'}, set(proof['inventory_ids']))
        for item in proof['results']:
            row = item['result']
            # The virtio-snd wire case compares 26 native layout values with the specification table.
            self.assertGreaterEqual(row['checks'], 3 if '_pa.c' in item['inventory_id'] else 26, (item['inventory_id'], item['tier']))
            self.assertEqual(row['detail'], '', (item['inventory_id'], item['tier']))
        for path in ('core/dev/dev_snd.h', 'core/dev/dev_snd_pa.c', 'kmod/lkl_ifacetest/iface_snd_layout.c'):
            self.assertIn(path, proof['compiled_source_sha256'])
        self._assert_proof_is_pinned(proof, run, 'kmod/lkl_ifacetest/iface_snd_layout.c')

    def test_socket_lock_thunks_native_proof_records_sixteen_ids_on_three_stock_tiers(self):
        delta = evidence('artifacts/bsd-interface-v163-checkpoint-delta.json')
        proof_file = 'artifacts/bsd-interface-v163-socket-lock-native-proof.json'
        proof = json.loads((ROOT / proof_file).read_text())
        run = lambda p, receipts=True: self._assert_native_stream_proof(delta, p, proof_file, 259, self._proof_ids('b9b'), receipts)
        run(proof)
        self.assertEqual(16, len(proof['inventory_ids']))
        for item in proof['results']:
            row = item['result']
            self.assertEqual(row['detail'], '', (item['inventory_id'], item['tier']))
            self.assertGreaterEqual(row['checks'], 20, (item['inventory_id'], item['tier']))
        # The thunks the proof is about replaced the raw BINDs of soupcall_set / soupcall_clear.
        tables = (ROOT / 'kmod/lkl_loader/lkl_tables.c').read_text()
        self.assertIn('i->soupcall_set = native_soupcall_set;', tables)
        self.assertIn('i->soupcall_clear = native_soupcall_clear;', tables)
        self.assertNotIn('BIND(soupcall_set', tables)
        for path in ('kmod/lkl_loader/lkl_tables.c', 'kmod/lkl_ifacetest/iface_imports_b.c', 'kmod/lkl_ifacetest/iface_loader.c'):
            self.assertIn(path, proof['compiled_source_sha256'])
        self._assert_proof_is_pinned(proof, run, 'kmod/lkl_ifacetest/iface_imports_b.c')

    def test_macro_expansion_ceiling_scales_with_the_source_and_still_aborts_runaways(self):
        extract = MODULE.bsd_iface_extract
        defs = {}

        def define(name, text):
            defs[name] = [(['x'], extract.tokens(text), 0, 0)]
        define('F0', 'x x x x x x x x')
        for n in range(1, 7):
            define('F%d' % n, ' '.join(['F%d(x)' % (n - 1)] * 8))
        # A large source (~4000 tokens) whose lock-macro-like calls expand to ~45000 tokens: more than the old fixed 32768 ceiling, far below 16x its size.
        big = extract.tokens(' '.join(['b'] * 4000) + ' ' + ' '.join(['F3(a)'] * 10))
        self.assertGreater(len(extract._expand(big, defs)), 32768)
        # A tiny source whose expansion explodes (8^6 tokens) is still an error, not a truncated inventory.
        with self.assertRaisesRegex(ValueError, 'macro expansion exceeds'):
            extract._expand(extract.tokens('F6(a)'), defs)
        # And a large source is bounded too: 16x its own size.
        with self.assertRaisesRegex(ValueError, 'macro expansion exceeds'):
            extract._expand(extract.tokens(' '.join(['b'] * 4000) + ' F6(a)'), defs)

    def test_relay_imports_native_proof_records_six_ids_on_three_stock_tiers(self):
        delta = evidence('artifacts/bsd-interface-v163-checkpoint-delta.json')
        proof_file = 'artifacts/bsd-interface-v163-relay-imports-native-proof.json'
        proof = json.loads((ROOT / proof_file).read_text())
        run = lambda p, receipts=True: self._assert_native_stream_proof(delta, p, proof_file, 259, set(), receipts)
        run(proof)
        self.assertEqual({'kimports.kern_socketpair', 'kimports.kern_writev', 'kimports.kern_readv', 'loader.kern_socketpair', 'loader.kern_writev', 'loader.kern_readv'},
                         set(proof['inventory_ids']))
        for item in proof['results']:
            row = item['result']
            # Each case makes real kernel calls on real pipes and sockets and checks them through FIONREAD, fget and the proc's signal queues.
            self.assertGreaterEqual(row['checks'], 25, (item['inventory_id'], item['tier']))
            self.assertEqual(row['detail'], '', (item['inventory_id'], item['tier']))
        for path in ('core/include/lkl_kimports.h', 'kmod/lkl_loader/lkl_tables.c', 'kmod/lkl_ifacetest/iface_imports_a.c'):
            self.assertIn(path, proof['compiled_source_sha256'])
        # The header contract the proof is about: version 5, the three OPTIONAL RAW fields after kq_op, 4 reserved words.
        header = (ROOT / 'core/include/lkl_kimports.h').read_text()
        self.assertIn('#define LKL_KIMPORTS_VERSION   5u', header)
        self.assertRegex(header, r'X\(kq_op\) X\(kern_socketpair\) X\(kern_writev\) X\(kern_readv\)')
        self.assertIn('lkl_u64 reserved[4];', header)
        self._assert_proof_is_pinned(proof, run, 'kmod/lkl_ifacetest/iface_imports_a.c')


if __name__ == '__main__':
    unittest.main()
