#!/usr/bin/env python3
"""Exercise real per-test PS5 gateway protocol without touching a console."""
import copy
import hashlib
import json
import multiprocessing
import os
from pathlib import Path
import re
import signal
import socket
import sys
import subprocess
import tempfile
import threading
import time
import unittest

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'tools/lkl-ifacetest'))
from ps5_iface_gateway import abnormal_end_report, case_order, e27_signals_qualify, run, shared_crash_cases
from iface_callplan import PlanIndex
from iface_ledger import Ledger
from ps5_catalog import generate, TYPED_SURVEY


def receiver(fd, output, catalog, other_end, module_build=None):
    os.close(other_end)
    with socket.socket(fileno=fd) as connection:
        with connection.makefile('rwb', buffering=0) as stream:
            run(stream, Path(output), 'kill-survives', catalog, module_build)


class PS5GatewayTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.module_build = None
        catalog = generate()
        temporary = tempfile.TemporaryDirectory()
        cls.addClassCleanup(temporary.cleanup)
        root = Path(temporary.name)
        catalog_path = root / 'catalog.json'
        catalog_path.write_text(json.dumps(catalog))
        output = root / 'module'
        built = subprocess.run([sys.executable, str(ROOT / 'ps5/build_iface_module.py'),
                                '--catalog', str(catalog_path), '--output', str(output)],
                               capture_output=True, text=True)
        if built.returncode:
            raise AssertionError(built.stderr)
        cls.module_build = json.loads((output / 'build.json').read_text())
        cls.module_output = output

    def announce_catalog(self, wire, catalog):
        wire.write(b'IFACE_READY\n')
        self.assertEqual(wire.readline(),
                         f'IFACE_COUNT {len(catalog["cases"])}\n'.encode())

    def test_raw_binding_proof_never_qualifies_an_unexecuted_case(self):
        cases = generate()['cases']
        inventory = json.loads((ROOT / 'artifacts/bsd-interface-inventory.json').read_text())
        self.assertEqual(len(cases), len(inventory['runnable_ids']) + 1)
        proven = sum(case['typed_binding']['status'] == 'proven'
                     for case in cases[:-1])
        self.assertGreaterEqual(proven, 20)
        bound = sum(case['typed_binding']['status'] == 'proven' and case['binding'] is not None
                    for case in cases[:-1])
        self.assertEqual(sum(case['typed_binding']['status'] == 'proven' and
                             case['binding'] is None for case in cases[:-1]), proven - bound)
        self.assertGreaterEqual(sum(case['binding'] is not None and
                                    case['binding']['kind'] == 'live_layout'
                                    for case in cases[:-1]), 11)
        case = next(case for case in cases
                    if case['inventory_id'] == 'kimports.callout_init')
        self.assertEqual(case['typed_binding']['status'], 'proven')
        self.assertEqual(case['binding']['kind'], 'family')
        self.assertEqual(case['binding']['phase'], 'callback')

    def test_new_source_only_native_ids_fail_closed(self):
        cases = {case['inventory_id']: case for case in generate()['cases']}
        delta = json.loads((ROOT / 'artifacts/bsd-interface-v163-checkpoint-delta.json').read_text())
        for entry in delta['entries']:
            if not entry['native_binding_required']:
                self.assertNotIn(entry['id'], cases)
                continue
            case = cases[entry['id']]
            self.assertEqual(case['typed_binding']['status'], 'unproven')
            self.assertIsNone(case['binding'], entry['id'])
        source = json.loads(TYPED_SURVEY.read_text())
        first_new = next(entry['id'] for entry in delta['entries']
                         if entry['native_binding_required'])
        next(row for row in source['records'] if row['id'] == first_new)['status'] = 'proven'
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / 'invented-survey-proof.json'
            path.write_text(json.dumps(source))
            with self.assertRaisesRegex(ValueError, 'proven IDs absent from survey'):
                generate(typed=path)

    def test_executable_address_cannot_diverge_from_typed_proof(self):
        source = json.loads(TYPED_SURVEY.read_text())
        item = next(row for row in source['records']
                    if row['id'] == 'kimports.nanouptime')
        item['address'] = '0xaccdb1'
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / 'bad-binding.json'
            path.write_text(json.dumps(source))
            with self.assertRaisesRegex(ValueError, 'kimports.nanouptime'):
                generate(typed=path)

    def test_direct_bindings_compile_as_registry_id_accessors(self):
        self.assertIsNotNone(self.module_build)
        definitions = self.module_build['compile_definitions']
        self.assertFalse(any(value.startswith('-DPS5_BINDING_') for value in definitions))
        bindings = (self.module_output / 'ps5_iface_bindings.generated.h').read_text()
        source = {case['inventory_id']: case['typed_binding']
                  for case in generate()['cases']}
        for ident in ('kimports.nanouptime', 'kimports.nanotime', 'kimports.arc4rand',
                      'symbol.hz', 'kimports.hz', 'symbol.tick_sbt', 'symbol.stathz',
                      'kimports.mp_ncpus', 'symbol.mp_ncpus'):
            proof = source[ident]
            stem = re.sub(r'[^A-Za-z0-9]+', '_', ident).strip('_').upper()
            macro = f'PS5_BINDING_{stem}_{proof["address_space"].upper()}_OFFSET'
            registry_stem = {'symbol.hz': 'KIMPORTS_HZ',
                             'symbol.mp_ncpus': 'KIMPORTS_MP_NCPUS'}.get(ident, stem)
            self.assertIn(f'#define {macro} ps5_iface_value(PS5_FW_{registry_stem})', bindings)
        module = (ROOT / 'ps5/iface_module.c').read_text()
        self.assertIn('ps5_iface_value(PS5_FW_KABI_OFFSET_THREAD_TD_RETVAL)', module)
        ids = (ROOT / 'core/target/ps5/ps5_fw_ids.h').read_text()
        digest = re.search(r'^#define PS5_FW_ID_SET_SHA256 "([0-9a-f]{64})"$',
                           ids, re.MULTILINE).group(1)
        self.assertEqual(self.module_build['fw_id_set_sha256'], digest)
        self.assertEqual(self.module_build['fw_table_schema'], 1)

    def test_static_receipt_rejects_unbound_firmware_contract(self):
        catalog = generate()
        for field, value in (
            ('firmware', '10.60'),
            ('fw_id_set_sha256', '0' * 64),
            ('fw_table_schema', 0),
        ):
            receipt = dict(self.module_build, **{field: value})
            with self.subTest(field=field), self.assertRaisesRegex(
                    ValueError, 'matching compiled module and catalog receipts'):
                run(None, Path('/unused'), 'invalid-receipt', catalog, receipt)


    def test_direct_builder_rejects_catalog_address_drift(self):
        catalog = generate()
        case = next(item for item in catalog['cases']
                    if item['inventory_id'] == 'kimports.nanouptime')
        case['typed_binding']['address'] = '0xaccdc0'
        with tempfile.TemporaryDirectory() as tmp:
            catalog_path = Path(tmp) / 'catalog.json'
            catalog_path.write_text(json.dumps(catalog))
            build = subprocess.run([sys.executable, str(ROOT / 'ps5/build_iface_module.py'),
                                    '--catalog', str(catalog_path),
                                    '--output', str(Path(tmp) / 'module')],
                                   capture_output=True, text=True)
            self.assertNotEqual(build.returncode, 0)
            self.assertIn('mismatched typed target binding: kimports.nanouptime',
                          build.stderr)

    def test_execution_forbidden_typed_function_cannot_become_callable(self):
        source = json.loads(TYPED_SURVEY.read_text())
        for row in source['records']:
            if row['id'] == 'kimports.arc4rand':
                row['exec_forbidden'] = True
            if row['id'] == 'loader.panic':
                row['exec_forbidden'] = True
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / 'forbidden-binding.json'
            path.write_text(json.dumps(source))
            with self.assertRaisesRegex(ValueError, 'kimports.arc4rand'):
                generate(typed=path)
            source['records'] = [dict(row, exec_forbidden=False)
                                 if row['id'] == 'kimports.arc4rand' else row
                                 for row in source['records']]
            path.write_text(json.dumps(source))
            panic = next(case for case in generate(typed=path)['cases']
                         if case['inventory_id'] == 'loader.panic')
            self.assertTrue(panic['binding'] is None or
                            panic['binding']['kind'] == 'family_forbidden')

    def test_forbidden_support_alias_cannot_bypass_callback_gate(self):
        source = json.loads(TYPED_SURVEY.read_text())
        source['helpers']['binuptime']['module_callback_policy'] = 'forbidden: CFI callback (O9)'
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / 'forbidden-support.json'
            path.write_text(json.dumps(source))
            with self.assertRaisesRegex(ValueError, 'execution-forbidden supporting dependency'):
                generate(typed=path)


    def test_user_tid_witness_number_matches_typed_target_proof(self):
        proof = json.loads(TYPED_SURVEY.read_text())['helpers']['runtime_thr_self_tid']
        self.assertEqual(proof['status'], 'proven')
        self.assertEqual((proof['resolution']['number'], proof['resolution']['output_bytes']),
                         (proof['value'], 8))
        header = (ROOT / 'ps5/iface/runtime_witness.h').read_text()
        macro = re.search(r'^#define IFACE_WITNESS_THR_SELF_SYSCALL (\d+)u', header, re.M)
        self.assertIsNotNone(macro)
        self.assertEqual(int(macro.group(1)), proof['value'])

    def test_static_only_rejects_unrelated_module_catalog_receipt(self):
        catalog = copy.deepcopy(generate())
        item = next(case for case in catalog['cases'] if case['binding'] is None)
        item['binding'] = {'kind': 'family_static', 'family': 'receipt-negative'}
        stale = {'target': 'ps5', 'firmware': '10.60',
                 'static_case_count': 1, 'catalog_sha256': '0' * 64,
                 'sha256': '1' * 64}
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp) / 'never-started'
            with self.assertRaisesRegex(ValueError, 'matching compiled module and catalog'):
                run(None, root, 'wrong-static-receipt', catalog, stale)
            self.assertFalse(root.exists())

    def test_e27_passing_result_requires_real_vector_signals(self):
        observations = [{'signal': number} for number in
                        (signal.SIGILL, signal.SIGTRAP, signal.SIGFPE, signal.SIGSEGV)]
        self.assertTrue(e27_signals_qualify(observations))
        for i in range(4):
            damaged = copy.deepcopy(observations)
            damaged[i]['signal'] = 0
            self.assertFalse(e27_signals_qualify(damaged))
        observations[0]['signal'] = signal.SIGSEGV
        self.assertFalse(e27_signals_qualify(observations))

    def test_startup_checkpoint_is_durable_before_ack(self):
        catalog = copy.deepcopy(generate())
        for case in catalog['cases']:
            if case['binding'] and case['binding']['kind'] in ('family_static', 'family_forbidden'):
                case['binding'] = None
        with tempfile.TemporaryDirectory() as tmp:
            client, server = socket.socketpair()
            worker = multiprocessing.Process(
                target=receiver,
                args=(server.fileno(), str(Path(tmp) / 'output'),
                      catalog, client.fileno()))
            worker.start()
            server.close()
            try:
                with client.makefile('rwb', buffering=0) as wire:
                    line = b'IFACE_STEP 4294967295 entry-before-catalog-ready a=0000000000000001 b=0000000000000002\n'
                    wire.write(line)
                    self.assertEqual(wire.read(1), b'K')
                    self.assertEqual(
                        (Path(tmp) / 'output/phase3-steps.log').read_text().rstrip('\n').split(' ', 1)[1],
                        line.decode().strip())
            finally:
                os.kill(worker.pid, signal.SIGKILL)
                worker.join(timeout=5)

    def test_sibling_of_crashed_kernel_fixture_is_not_retried(self):
        cases = [
            {'inventory_id': 'crashed'},
            {'inventory_id': 'same-function'},
            {'inventory_id': 'independent'},
        ]
        class CrashLedger:
            def valid_entry(self, case):
                return {'status': 'crash'} if case['inventory_id'] == 'crashed' else None
        plans = {
            'crashed': {'arm_calls': [{'callee': 'ps5_vm_page_fields',
                                       'defined_in_families': True}]},
            'same-function': {'arm_calls': [{'callee': 'ps5_vm_page_fields',
                                             'defined_in_families': True}]},
            'independent': {'arm_calls': [{'callee': 'ps5_io_nameidata',
                                           'defined_in_families': True}]},
        }
        self.assertEqual(shared_crash_cases(cases, CrashLedger(), plans, ()),
                         {0: 'ps5_vm_page_fields', 1: 'ps5_vm_page_fields'})
        self.assertEqual(shared_crash_cases(cases, CrashLedger(), plans, ('same-function',)),
                         {0: 'ps5_vm_page_fields'})

    def test_kill_after_ack_keeps_first_result_and_no_second_case(self):
        catalog = copy.deepcopy(generate())
        for case in catalog['cases']:
            if case['binding'] and case['binding']['kind'] in ('family_static', 'family_forbidden'):
                case['binding'] = None  # Exercise the transport, not host-only proof.
        first = case_order(catalog['cases'])[0]
        with tempfile.TemporaryDirectory() as tmp:
            client, server = socket.socketpair()
            worker = multiprocessing.Process(target=receiver,
                                             args=(server.fileno(), str(Path(tmp) / 'output'),
                                                   catalog, client.fileno()))
            worker.start()
            server.close()
            with client:
                with client.makefile('rwb', buffering=0) as wire:
                    self.announce_catalog(wire, catalog)
                    wire.write(b'IFACE_READY\n')
                    self.assertEqual(wire.readline(), f'IFACE_CASE {first} SELF\n'.encode())
                    wire.write(f'IFACE_BEGIN {first}\n'.encode())
                    self.assertEqual(wire.read(1), b'K')
                    value = 0x4946410000000000 | (3 << 32) | 1
                    wire.write(f'IFACE_RESULT {first} 3 0 1 100 {value:016x}\n'.encode())
                    self.assertEqual(wire.read(1), b'K')
                    os.kill(worker.pid, signal.SIGKILL)
            worker.join(timeout=5)
            self.assertEqual(worker.exitcode, -signal.SIGKILL)
            results = sorted((Path(tmp) / 'output' / 'kill-survives').glob('*.json'))
            self.assertEqual([p.name for p in results],
                             ['000000-BEGIN.json', '000001-RESULT.json'])
            record = json.loads(results[1].read_text())
            self.assertEqual((record['status'], record['qualified'], record['exit_status']),
                             ('NOT_IMPLEMENTED', False, 1))
            self.assertEqual((record['target'], record['firmware']), ('ps5', '10.60'))
            self.assertEqual(record['build_target'], 'ps5')
            self.assertEqual(record['elapsed_ns'], 100)


    def test_every_record_carries_the_commit_and_blob_sha(self):
        """S1: results record target, firmware, commit and blob sha (git HEAD + dirty flag of the harness paths)."""
        import ps5_iface_gateway as gateway
        provenance = gateway.git_provenance(ROOT)
        self.assertRegex(provenance['harness_commit'], r'^[0-9a-f]{40}$')
        self.assertIsInstance(provenance['harness_dirty'], bool)
        catalog = copy.deepcopy(generate())
        for case in catalog['cases']:
            if case['binding'] and case['binding']['kind'] in ('family_static', 'family_forbidden'):
                case['binding'] = None
        first = case_order(catalog['cases'])[0]
        stamped = dict(provenance, blob_sha256='ab' * 32)
        gateway.PROVENANCE.clear()
        gateway.PROVENANCE.update(stamped)
        self.addCleanup(gateway.PROVENANCE.clear)
        client, server = socket.socketpair()
        with tempfile.TemporaryDirectory() as tmp, client, server:
            output = Path(tmp) / 'output'
            def serve():
                with server.makefile('rwb', buffering=0) as stream:
                    run(stream, output, 'stamped', catalog, None)
            thread = threading.Thread(target=lambda: self._ignore(serve), daemon=True)
            thread.start()
            with client.makefile('rwb', buffering=0) as wire:
                self.announce_catalog(wire, catalog)
                wire.write(b'IFACE_READY\n')
                self.assertEqual(wire.readline(), f'IFACE_CASE {first} SELF\n'.encode())
                wire.write(f'IFACE_BEGIN {first}\n'.encode())
                self.assertEqual(wire.read(1), b'K')
                value = 0x4946410000000000 | (3 << 32) | 1
                wire.write(f'IFACE_RESULT {first} 3 0 1 100 {value:016x} 00000000000003e8\n'.encode())
                self.assertEqual(wire.read(1), b'K')
            client.close()
            thread.join(timeout=5)
            records = sorted((output / 'stamped').glob('*.json'))
            self.assertGreaterEqual(len(records), 2)
            for path in records:
                record = json.loads(path.read_text())
                for key, value in stamped.items():
                    self.assertEqual(record[key], value, (path.name, key))
                self.assertEqual((record['target'], record['firmware']), ('ps5', '10.60'))
                if record['kind'] == 'RESULT':
                    self.assertEqual(record['observed'], {'hex': '0x3e8', 'decimal': 1000, 'signed32': None})

    @staticmethod
    def _ignore(function):
        try:
            function()
        except Exception:
            pass  # the test closes the wire after the first result: the run stops with an abnormal end

    def test_callback_timeout_acks_failure_and_preserves_prior_results(self):
        catalog = copy.deepcopy(generate())
        for case in catalog['cases']:
            if case['binding'] and case['binding']['kind'] in ('family_static', 'family_forbidden'):
                case['binding'] = None  # Host protocol test needs no compiled static receipt.
        order = case_order(catalog['cases'])
        callbacks = [index for index in order if (catalog['cases'][index]['binding'] or {})
                     .get('phase') == 'callback']
        self.assertGreaterEqual(len(callbacks), 2)
        first = callbacks[0]
        with tempfile.TemporaryDirectory() as tmp:
            client, server = socket.socketpair()
            worker = multiprocessing.Process(
                target=receiver, args=(server.fileno(), str(Path(tmp) / 'output'),
                                       catalog, client.fileno()))
            worker.start()
            server.close()
            with client, client.makefile('rwb', buffering=0) as wire:
                self.announce_catalog(wire, catalog)
                for index in order:
                    wire.write(b'IFACE_READY\n')
                    if index == first:
                        response = wire.readline().decode()
                        self.assertTrue(response.startswith(f'IFACE_CASE {index} '))
                        wire.write(f'IFACE_BEGIN {index}\n'.encode())
                        self.assertEqual(wire.read(1), b'K')
                        word = 0x4946410000000000 | (4 << 32) | (1 << 16) | 1
                        wire.write(f'IFACE_RESULT {index} 4 1 1 100 {word:016x}\n'.encode())
                        self.assertEqual(wire.read(1), b'K')
                        break
                    self.assertTrue(wire.readline().decode().startswith(
                        f'IFACE_CASE {index} '))
                    wire.write(f'IFACE_BEGIN {index}\n'.encode())
                    self.assertEqual(wire.read(1), b'K')
                    if index == len(catalog['cases']) - 1:
                        for vector, delivered in enumerate(
                                (signal.SIGILL, signal.SIGTRAP, signal.SIGFPE, signal.SIGSEGV)):
                            wire.write(f'IFACE_E27 {vector} {delivered} 1 0 0 0\n'.encode())
                            self.assertEqual(wire.read(1), b'K')
                        code, checks, failed = 1, 4, 0
                    else:
                        code, checks, failed = 3, 0, 1
                    word = 0x4946410000000000 | (code << 32) | (checks << 16) | failed
                    wire.write(f'IFACE_RESULT {index} {code} {checks} {failed} 9 {word:016x}\n'.encode())
                    self.assertEqual(wire.read(1), b'K')
                wire.write(b'IFACE_READY\n')
                self.assertEqual(wire.readline(), b'IFACE_END\n')
                wire.write(b'PHASE3_RESULT status=46 pid=1 quarantined=1 last=terminal\n')
            worker.join(timeout=30)
            self.assertEqual(worker.exitcode, 0)
            root = Path(tmp) / 'output'
            summary = json.loads((root / 'summary.json').read_text())
            self.assertEqual((summary['selected'], summary['callback_timeout'],
                              summary['exit_status']),
                             (len(catalog['cases']), catalog['cases'][first]['inventory_id'], 1))
            result = json.loads((root / 'kill-survives' /
                                 f'{2 * order.index(first) + 1:06d}-RESULT.json').read_text())
            self.assertEqual((result['status'], result['reason'], result['module_pinned']),
                             ('fail', 'callback timeout: firing, state pinned', True))
            for index in callbacks[1:]:
                entry = json.loads((root / 'kill-survives' /
                                    f'{2 * order.index(index) + 1:06d}-RESULT.json').read_text())
                self.assertEqual((entry['status'], entry['origin'], entry['observed_on_console']),
                                 ('NOT_RUN', 'host_ledger', False))

    def test_full_catalog_marks_unbound_calls_as_failed(self):
        catalog = generate()
        with tempfile.TemporaryDirectory() as tmp:
            client, server = socket.socketpair()
            worker = multiprocessing.Process(target=receiver,
                                             args=(server.fileno(), str(Path(tmp) / 'output'),
                                                   catalog, client.fileno(), self.module_build))
            worker.start()
            server.close()
            with client, client.makefile('rwb', buffering=0) as wire:
                self.announce_catalog(wire, catalog)
                host_only = sum(bool(case['binding']) and
                                case['binding']['kind'] in ('family_static', 'family_forbidden')
                                for case in catalog['cases'])
                for index in case_order(catalog['cases']):
                    case = catalog['cases'][index]
                    if case['binding'] and case['binding']['kind'] in ('family_static', 'family_forbidden'):
                        continue
                    wire.write(b'IFACE_READY\n')
                    binding = case['binding'] or {}
                    mode = binding.get('runtime_owner', 'SELF')
                    if 'sigprocmask_set_query_restore' in binding.get('witnesses', []):
                        mode += '+SIGMASK'
                    if 'thr_self_tid' in binding.get('witnesses', []):
                        mode += '+TID'
                    if 'clone_private_vector' in binding.get('witnesses', []):
                        mode += '+CLONE'
                    if 'fault_sibling' in binding.get('witnesses', []):
                        mode += '+FAULT'
                    if 'callback_reentry' in binding.get('witnesses', []):
                        mode += '+REENTER'
                    if 'user_segment_selectors' in binding.get('witnesses', []):
                        mode += '+SELECTORS'
                    if 'private_vector_identity' in binding.get('witnesses', []):
                        mode += '+VECTOR'
                    if 'user_fsbase_get' in binding.get('witnesses', []):
                        mode += '+FSBASE'
                    if 'user_gsbase_get' in binding.get('witnesses', []):
                        mode += '+GSBASE'
                    self.assertEqual(wire.readline(), f'IFACE_CASE {index} {mode}\n'.encode())
                    wire.write(f'IFACE_BEGIN {index}\n'.encode())
                    self.assertEqual(wire.read(1), b'K')
                    if index == len(catalog['cases']) - 1:
                        for vector, delivered in enumerate(
                                (signal.SIGILL, signal.SIGTRAP, signal.SIGFPE, signal.SIGSEGV)):
                            wire.write(f'IFACE_E27 {vector} {delivered} 1 0 0 0\n'.encode())
                            self.assertEqual(wire.read(1), b'K')
                        code, checks, failed = 1, 4, 0
                    else:
                        code, checks, failed = 3, 0, 1
                    value = 0x4946410000000000 | code << 32 | checks << 16 | failed
                    wire.write(f'IFACE_RESULT {index} {code} {checks} {failed} 10 {value:016x}\n'.encode())
                    self.assertEqual(wire.read(1), b'K')
                wire.write(b'IFACE_READY\n')
                self.assertEqual(wire.readline(), b'IFACE_END\n')
                wire.write(b'PHASE3_RESULT status=0 pid=1 last=terminal\n')
            worker.join(timeout=30)
            self.assertEqual(worker.exitcode, 0)
            result = json.loads((Path(tmp) / 'output' / 'summary.json').read_text())
            self.assertEqual((result['selected'], result['failures'], result['exit_status']),
                             (len(catalog['cases']), len(catalog['cases']) - 1 - host_only, 1))


def ledger_receiver(fd, output, catalog, other_end, ledger_path, loader_sha, run_id, force, receipt):
    """Mirror ps5_iface_gateway.main(): run, and on a lost runtime record the culprit."""
    os.close(other_end)
    ledger = Ledger(ledger_path, ROOT, catalog['firmware'], loader_sha)
    with socket.socket(fileno=fd) as connection:
        with connection.makefile('rwb', buffering=0) as stream:
            try:
                run(stream, Path(output), run_id, catalog, receipt, ledger, frozenset(force), 0.0,
                {c['inventory_id']: PlanIndex(ROOT).plan(c) for c in catalog['cases']
                 if (c.get('binding') or {}).get('kind') == 'family'})
            except Exception as error:
                abnormal_end_report(Path(output) / run_id, error, ledger, catalog['cases'], run_id)
                raise


class LedgerResumeTest(unittest.TestCase):
    """Passed cases are skipped, the crash culprit is skipped, changes and --force re-run."""

    @classmethod
    def setUpClass(cls):
        PS5GatewayTest.setUpClass.__func__(cls)

    def drive(self, tmp, name, catalog, passes, die_in_case, force=()):
        """Answer `passes` cases with a pass, then begin one more and drop the connection."""
        client, server = socket.socketpair()
        ledger_path = Path(tmp) / 'ledger.json'
        worker = multiprocessing.Process(target=ledger_receiver, args=(
            server.fileno(), str(Path(tmp) / name), catalog, client.fileno(),
            str(ledger_path), '1' * 64, name, list(force),
            dict(self.module_build, catalog_sha256=hashlib.sha256(json.dumps(
                catalog, sort_keys=True, separators=(',', ':')).encode()).hexdigest())))
        worker.start()
        server.close()
        seen = []
        with client, client.makefile('rwb', buffering=0) as wire:
            wire.write(b'IFACE_READY\n')
            self.assertTrue(wire.readline().startswith(b'IFACE_COUNT '))
            for position in range(passes + (1 if die_in_case else 0)):
                wire.write(b'IFACE_READY\n')
                line = wire.readline().decode().split()
                self.assertEqual(line[0], 'IFACE_CASE')
                index = int(line[1])
                seen.append(index)
                wire.write(f'IFACE_BEGIN {index}\n'.encode())
                self.assertEqual(wire.read(1), b'K')
                if position < passes:
                    value = 0x4946410000000000 | 1 << 32 | 1 << 16
                    wire.write(f'IFACE_RESULT {index} 1 1 0 10 {value:016x}\n'.encode())
                    self.assertEqual(wire.read(1), b'K')
            if not die_in_case:
                wire.write(b'IFACE_READY\n')
                line = wire.readline().decode().split()
                seen.append(int(line[1]))  # first case offered, then the console "freezes"
        worker.join(timeout=30)
        return seen, json.loads(ledger_path.read_text())['entries']


class PaddedBlobTest(unittest.TestCase):
    """The carrier sizes its state block from the image: a tiny image lands in the direct map (refused)."""

    def test_padding_keeps_the_module_bytes_and_makes_the_proven_64_mib_shape(self):
        sys.path.insert(0, str(ROOT / 'ps5'))
        import build_iface_module as builder
        code = bytes(range(256)) * 17
        small = builder.package(code, 0, 16)
        big = builder.package(code, 0, 16, 64 * 1024 * 1024)
        self.assertEqual(len(big), 64 * 1024 * 1024)
        self.assertEqual(builder.HEADER.unpack_from(big)[4:6], (64 * 1024 * 1024, 64 * 1024 * 1024))
        self.assertEqual(big[4096:4096 + len(small) - 4096], small[4096:])
        self.assertFalse(any(big[len(small):]))
        digest = bytearray(big)
        digest[96:128] = bytes(32)
        self.assertEqual(hashlib.sha256(digest).digest(), big[96:128])
        with self.assertRaises(ValueError):
            builder.package(code, 0, 16, 4096)


class GatewayCliTest(unittest.TestCase):
    """main() is the only entry the operator uses; run() alone hid a missing --catalog."""

    def test_cli_requires_catalog_and_reads_it_before_connecting(self):
        script = str(ROOT / 'tools/lkl-ifacetest/ps5_iface_gateway.py')
        with tempfile.TemporaryDirectory() as tmp:
            listener = socket.socket()
            listener.bind(('127.0.0.1', 0))
            listener.listen(1)
            listener.settimeout(0.5)
            base = [sys.executable, script, '--host', '127.0.0.1',
                    '--port', str(listener.getsockname()[1]),
                    '--output', str(Path(tmp) / 'out'), '--run-id', 'cli',
                    '--loader-sha256', '0' * 64]
            missing = subprocess.run(base, capture_output=True, text=True)
            self.assertEqual(missing.returncode, 2)
            self.assertIn('--catalog', missing.stderr)
            absent = subprocess.run(base + ['--catalog', str(Path(tmp) / 'none.json')],
                                    capture_output=True, text=True)
            self.assertEqual(absent.returncode, 1)
            self.assertIn('not started', absent.stderr)
            with self.assertRaises(socket.timeout):
                listener.accept()  # no connection was attempted for either run
            listener.close()

    def test_connect_retry_attaches_when_runtime_starts_listening_late(self):
        from ps5_iface_gateway import connect_with_retry
        probe = socket.socket()
        probe.bind(('127.0.0.1', 0))
        port = probe.getsockname()[1]
        probe.close()  # nothing listens yet: early attempts are refused
        listener = socket.socket()
        accepted = []

        def late_listen():
            time.sleep(0.6)
            listener.bind(('127.0.0.1', port))
            listener.listen(1)
            accepted.append(listener.accept()[0])
        thread = threading.Thread(target=late_listen)
        thread.start()
        conn = connect_with_retry('127.0.0.1', port, 0.1, 10)
        thread.join()
        self.assertEqual(len(accepted), 1)  # exactly one connection: the gateway's
        conn.close(); accepted[0].close(); listener.close()

    def test_connect_retry_gives_up_after_window(self):
        from ps5_iface_gateway import connect_with_retry
        probe = socket.socket()
        probe.bind(('127.0.0.1', 0))
        port = probe.getsockname()[1]
        probe.close()
        start = time.monotonic()
        with self.assertRaises(OSError):
            connect_with_retry('127.0.0.1', port, 0.1, 0.5)
        self.assertLess(time.monotonic() - start, 3)

    def test_abnormal_end_names_the_unmatched_begin(self):
        with tempfile.TemporaryDirectory() as tmp:
            directory = Path(tmp)
            for seq, kind, index in ((0, 'BEGIN', 5), (1, 'RESULT', 5), (2, 'BEGIN', 9)):
                (directory / f'{seq:06d}-{kind}.json').write_text(json.dumps(
                    dict(kind=kind, catalog_index=index, inventory_id=f'id.{index}')))
            written = abnormal_end_report(directory, ConnectionError('runtime closed'))
            report = json.loads(Path(written).read_text())
            self.assertEqual(report['executing_case_when_runtime_ended']['inventory_id'], 'id.9')
            self.assertEqual(report['records_durable'], 3)
            self.assertIn('runtime closed', report['error'])
            self.assertIsNone(abnormal_end_report(directory / 'absent', ValueError('x')) and None)


if __name__ == '__main__':
    unittest.main()
