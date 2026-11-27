#!/usr/bin/env python3
"""Host-only schema/provenance tests; no kernel execution and no console access."""
import copy
import hashlib
import importlib.util
import json
from pathlib import Path
import subprocess
import sys
import unittest

ROOT = Path(__file__).resolve().parents[1]
SPEC = importlib.util.spec_from_file_location('ps5_bindings_validator', ROOT / 'ps5/iface/validate_bindings.py')
VALIDATOR = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(VALIDATOR)
TABLE = json.loads((ROOT / 'ps5/iface/ps5_bindings.json').read_text())
CATALOG = json.loads((ROOT / 'artifacts/bsd-interface-inventory.json').read_text())


class Bindings(unittest.TestCase):
    def row(self, table, id_):
        return next(r for r in table['records'] if r['id'] == id_)

    def rejects(self, mutate, message):
        table = copy.deepcopy(TABLE)
        mutate(table)
        errors = VALIDATOR.validate(table, CATALOG)
        self.assertTrue(errors, 'mutation was accepted')
        self.assertTrue(any(message in e['message'] for e in errors), errors)

    def test_complete_catalog(self):
        self.assertEqual(799, len(TABLE['records']))
        self.assertEqual(795, len([r for r in TABLE['records'] if r['runnable_index'] is not None]))
        self.assertEqual([e['id'] for e in CATALOG['entries']], [r['id'] for r in TABLE['records']])
        self.assertEqual([], VALIDATOR.validate(TABLE, CATALOG))

    def test_checkpoint_source_only_ids_have_no_fabricated_ps5_proof(self):
        delta = json.loads((ROOT / 'artifacts/bsd-interface-v163-checkpoint-delta.json').read_text())
        self.assertEqual(121, len(delta['entries']))
        for entry in delta['entries']:
            record = self.row(TABLE, entry['id'])
            self.assertEqual('unproven', record['status'])
            self.assertIsNone(record['survey_verdict'])
            self.assertIsNone(record['address'])
            self.assertIsNone(record['offset'])
            self.assertIsNone(record['value'])
            self.assertIsNone(record['prototype'])
            self.assertTrue(record['required_data'])
        known = (VALIDATOR.CHECKPOINT_SOURCE_ONLY_IDS | VALIDATOR.CPUSET_UNSURVEYED_IDS | VALIDATOR.GDT_UNSURVEYED_IDS |
                 VALIDATOR.PAGEDAEMON_UNSURVEYED_IDS | VALIDATOR.BRIDGE_UNSURVEYED_IDS | VALIDATOR.SHM_UNSURVEYED_IDS |
                 VALIDATOR.SMP_UNSURVEYED_IDS | VALIDATOR.B4_UNSURVEYED_IDS |
                 VALIDATOR.SMPA_UNSURVEYED_IDS | VALIDATOR.KQ_UNSURVEYED_IDS |
                 VALIDATOR.B3_UNSURVEYED_IDS | VALIDATOR.FPEXT_UNSURVEYED_IDS |
                 VALIDATOR.B6_UNSURVEYED_IDS | VALIDATOR.SOCKLOCK_UNSURVEYED_IDS | VALIDATOR.B9B_UNSURVEYED_IDS)
        ids = {entry['id'] for entry in delta['entries']}
        self.assertLessEqual(known, ids)
        self.assertTrue(all(id_.startswith('inline.core.vec.vec_internal.h.assembly.') for id_ in ids - known), sorted(ids - known))   # the staged vec change's inline asm sites
        self.rejects(lambda t: self.row(t, 'loader.sys_socket').update(
            status='proven', survey_verdict='one_to_one', address='0x5557f0',
            address_space='text', reason=None, required_data=[]),
            'source-only checkpoint ID has no reviewed PS5 binding proof')

    def test_i386_tls_base_imports_are_unproven_and_null_on_the_ps5(self):
        self.assertEqual({'kimports.update_gdt_fsbase', 'kimports.update_gdt_gsbase', 'loader.update_gdt_fsbase',
                          'loader.update_gdt_gsbase'}, VALIDATOR.GDT_UNSURVEYED_IDS)
        for id_ in VALIDATOR.GDT_UNSURVEYED_IDS:
            record = self.row(TABLE, id_)
            self.assertEqual('unproven', record['status'])
            self.assertIsNone(record['address'])
            self.assertIsNone(record['survey_verdict'])
            self.assertTrue(record['required_data'])
        self.rejects(lambda t: self.row(t, 'kimports.update_gdt_fsbase').update(
            status='proven', survey_verdict='one_to_one', address='0x5557f0', address_space='text', reason=None, required_data=[]),
            'new i386 TLS-base ID has no reviewed PS5 survey proof')

    def test_page_daemon_imports_are_unproven_on_the_ps5(self):
        self.assertEqual({'loader.pagedaemon_wakeup', 'loader.vm_free_count', 'symbol.vm_cnt', 'symbol.vm_ndomains'},
                         VALIDATOR.PAGEDAEMON_UNSURVEYED_IDS)
        for id_ in VALIDATOR.PAGEDAEMON_UNSURVEYED_IDS:
            record = self.row(TABLE, id_)
            self.assertEqual('unproven', record['status'])
            self.assertIsNone(record['address'])
            self.assertIsNone(record['survey_verdict'])
            self.assertTrue(record['required_data'])
        self.rejects(lambda t: self.row(t, 'loader.pagedaemon_wakeup').update(
            status='proven', survey_verdict='one_to_one', address='0x5557f0', address_space='text', reason=None, required_data=[]),
            'new page-daemon ID has no reviewed PS5 survey proof')

    def test_socket_bridge_layout_assertions_are_unproven_on_the_ps5(self):
        self.assertEqual({'inline.core.bridge.bridge.c.layout_assert.996fc4a33390',
                          'inline.core.bridge.bridge.c.layout_assert.c4285c8d11c0'}, VALIDATOR.BRIDGE_UNSURVEYED_IDS)
        for id_ in VALIDATOR.BRIDGE_UNSURVEYED_IDS:
            record = self.row(TABLE, id_)
            self.assertEqual('unproven', record['status'])
            self.assertIsNone(record['address'])
            self.assertIsNone(record['survey_verdict'])
            self.assertTrue(record['required_data'])
        self.rejects(lambda t: self.row(t, 'inline.core.bridge.bridge.c.layout_assert.c4285c8d11c0').update(
            status='proven', survey_verdict='one_to_one', value=48, reason=None, required_data=[]),
            'new socket bridge layout ID has no reviewed PS5 survey proof')

    def test_shared_memory_window_ids_are_unproven_on_the_ps5(self):
        self.assertEqual({'kimports.shm_map', 'kimports.shm_unmap', 'kimports.m_get2', 'kimports.shm_file_info', 'kimports.pmap_kextract',
                          'loader.shm_map', 'loader.shm_unmap', 'loader.m_get2', 'loader.DTYPE_SHM', 'loader.pmap_kextract', 'loader.FWRITE',
                          'inline.struct.file.f_type', 'inline.struct.file.f_flag'}, VALIDATOR.SHM_UNSURVEYED_IDS)
        for id_ in VALIDATOR.SHM_UNSURVEYED_IDS:
            record = self.row(TABLE, id_)
            self.assertEqual('unproven', record['status'])
            self.assertIsNone(record['address'])
            self.assertIsNone(record['survey_verdict'])
            self.assertTrue(record['required_data'])
        # The proven PS5 helpers are cited as building blocks, never copied into a catalog binding.
        helper = TABLE['helpers']['pmap_kextract']
        self.assertEqual('proven', helper['status'])
        for id_ in ('kimports.pmap_kextract', 'loader.pmap_kextract'):
            self.assertIn(helper['address'], ' '.join(self.row(TABLE, id_)['notes']) + self.row(TABLE, id_)['reason'])
        self.rejects(lambda t: self.row(t, 'kimports.shm_map').update(
            status='proven', survey_verdict='one_to_one', address='0x5557f0', address_space='text', reason=None, required_data=[]),
            'new shared-memory window ID has no reviewed PS5 survey proof')
        self.rejects(lambda t: self.row(t, 'kimports.pmap_kextract').update(
            status='proven', address=helper['address'], address_space='text', reason=None, required_data=[]),
            'new shared-memory window ID has no reviewed PS5 survey proof')
        self.rejects(lambda t: self.row(t, 'loader.FWRITE').update(status='proven', value=2, reason=None, required_data=[]),
                     'new shared-memory window ID has no reviewed PS5 survey proof')

    def test_smp_rendezvous_ids_are_unproven_on_the_ps5(self):
        self.assertEqual({'kimports.smp_rendezvous', 'loader.smp_rendezvous', 'hook.kimports.smp_rendezvous.setup'},
                         VALIDATOR.SMP_UNSURVEYED_IDS)
        for id_ in VALIDATOR.SMP_UNSURVEYED_IDS:
            record = self.row(TABLE, id_)
            self.assertEqual('unproven', record['status'])
            self.assertIsNone(record['address'])
            self.assertIsNone(record['survey_verdict'])
            self.assertTrue(record['required_data'])
        self.rejects(lambda t: self.row(t, 'kimports.smp_rendezvous').update(
            status='proven', survey_verdict='one_to_one', address='0x5557f0', address_space='text', reason=None, required_data=[]),
            'new smp_rendezvous ID has no reviewed PS5 survey proof')

    def test_memfd_object_ids_are_unproven_on_the_ps5(self):
        self.assertEqual({'kimports.shm_create', 'kimports.kern_ftruncate', 'loader.kern_ftruncate', 'loader.kern_shm_open', 'loader.kern_shm_open2',
                          'loader.SHM_ANON', 'loader.O_RDWR'}, VALIDATOR.B4_UNSURVEYED_IDS)
        for id_ in VALIDATOR.B4_UNSURVEYED_IDS:
            record = self.row(TABLE, id_)
            self.assertEqual('unproven', record['status'])
            self.assertIsNone(record['address'])
            self.assertIsNone(record['survey_verdict'])
            self.assertTrue(record['required_data'])
        self.rejects(lambda t: self.row(t, 'kimports.shm_create').update(
            status='proven', survey_verdict='one_to_one', address='0x5557f0', address_space='text', reason=None, required_data=[]),
            'new memfd object ID has no reviewed PS5 survey proof')

    def test_smp_rendezvous_action_hook_is_unproven_on_the_ps5(self):
        self.assertEqual({'hook.kimports.smp_rendezvous.action'}, VALIDATOR.SMPA_UNSURVEYED_IDS)
        record = self.row(TABLE, 'hook.kimports.smp_rendezvous.action')
        self.assertEqual('unproven', record['status'])
        self.assertIsNone(record['address'])
        self.assertIsNone(record['survey_verdict'])
        self.assertTrue(record['required_data'])
        self.assertIs(True, record['callback_phase'])
        self.rejects(lambda t: self.row(t, 'hook.kimports.smp_rendezvous.action').update(
            status='proven', survey_verdict='one_to_one', address='0x5557f0', address_space='text', reason=None, required_data=[]),
            'new smp_rendezvous action hook has no reviewed PS5 survey proof')

    def test_kq_op_ids_are_unproven_on_the_ps5(self):
        self.assertEqual(28, len(VALIDATOR.KQ_UNSURVEYED_IDS))
        self.assertIn('kimports.kq_op', VALIDATOR.KQ_UNSURVEYED_IDS)
        for id_ in VALIDATOR.KQ_UNSURVEYED_IDS:
            record = self.row(TABLE, id_)
            self.assertEqual('unproven', record['status'])
            self.assertIsNone(record['address'])
            self.assertIsNone(record['survey_verdict'])
            self.assertTrue(record['required_data'])
        self.rejects(lambda t: self.row(t, 'kimports.kq_op').update(
            status='proven', survey_verdict='one_to_one', address='0x5557f0', address_space='text', reason=None, required_data=[]),
            'new kq_op ID has no reviewed PS5 survey proof')

    def test_gpu_layout_ids_are_unproven_on_the_ps5(self):
        self.assertEqual({'inline.core.dev.dev_gpu_vtest.c.layout_assert.c4285c8d11c0', 'inline.core.dev.dev_gpu_vtest.c.layout_assert.996fc4a33390',
                          'inline.core.dev.dev_gpu.h.layout_assert.6af1c6ead2d4'}, VALIDATOR.B3_UNSURVEYED_IDS)
        for id_ in VALIDATOR.B3_UNSURVEYED_IDS:
            record = self.row(TABLE, id_)
            self.assertEqual('unproven', record['status'])
            self.assertIsNone(record['address'])
            self.assertIsNone(record['survey_verdict'])
            self.assertTrue(record['required_data'])
        self.rejects(lambda t: self.row(t, 'inline.core.dev.dev_gpu.h.layout_assert.6af1c6ead2d4').update(
            status='proven', survey_verdict='one_to_one', value=24, reason=None, required_data=[]),
            'new GPU layout ID has no reviewed PS5 survey proof')

    def test_fault_profile_ext_mirror_id_is_unproven_on_the_ps5(self):
        self.assertEqual({'inline.core.entry.snap_kernel_internal.h.layout_assert.b37216b8ad58'}, VALIDATOR.FPEXT_UNSURVEYED_IDS)
        record = self.row(TABLE, 'inline.core.entry.snap_kernel_internal.h.layout_assert.b37216b8ad58')
        self.assertEqual('unproven', record['status'])
        self.assertIsNone(record['survey_verdict'])
        self.assertTrue(record['required_data'])
        # The sealed 36-word assertion keeps its own (proven, surveyed) record: the extension never replaces it.
        sealed = self.row(TABLE, 'inline.core.entry.snap_kernel_internal.h.layout_assert.79d986cd584c')
        self.assertEqual('proven', sealed['status'])
        self.assertIn('36 * 8', sealed['resolution']['declaration'])
        self.rejects(lambda t: self.row(t, 'inline.core.entry.snap_kernel_internal.h.layout_assert.b37216b8ad58').update(
            status='proven', survey_verdict='one_to_one', value=544, reason=None, required_data=[]),
            'new fault-profile ext mirror ID has no reviewed PS5 survey proof')

    def test_audio_layout_ids_are_unproven_on_the_ps5(self):
        self.assertEqual({'inline.core.dev.dev_snd_pa.c.layout_assert.c4285c8d11c0', 'inline.core.dev.dev_snd_pa.c.layout_assert.996fc4a33390',
                          'inline.core.dev.dev_snd.h.layout_assert.d723f4ecc0e0'}, VALIDATOR.B6_UNSURVEYED_IDS)
        for id_ in VALIDATOR.B6_UNSURVEYED_IDS:
            record = self.row(TABLE, id_)
            self.assertEqual('unproven', record['status'])
            self.assertIsNone(record['address'])
            self.assertIsNone(record['survey_verdict'])
            self.assertTrue(record['required_data'])
        self.rejects(lambda t: self.row(t, 'inline.core.dev.dev_snd.h.layout_assert.d723f4ecc0e0').update(
            status='proven', survey_verdict='one_to_one', value=16, reason=None, required_data=[]),
            'new audio layout ID has no reviewed PS5 survey proof')

    def test_socket_lock_thunk_ids_are_unproven_on_the_ps5(self):
        self.assertEqual(16, len(VALIDATOR.SOCKLOCK_UNSURVEYED_IDS))
        for id_ in VALIDATOR.SOCKLOCK_UNSURVEYED_IDS:
            record = self.row(TABLE, id_)
            self.assertEqual('unproven', record['status'], id_)
            self.assertIsNone(record['address'])
            self.assertIsNone(record['survey_verdict'])
            self.assertTrue(record['required_data'])
        # The three thunked imports keep their own records: the PS5 adapter still has to take the sockbuf lock itself.
        self.assertIn('sockbuf lock', self.row(TABLE, 'kimports.soupcall_set')['reason'])
        self.rejects(lambda t: self.row(t, 'loader.SOLISTEN_LOCK').update(status='proven', survey_verdict='one_to_one', value=1, reason=None, required_data=[]),
                     'new socket-lock ID has no reviewed PS5 survey proof')

    def test_relay_kernel_imports_are_unproven_on_the_ps5(self):
        self.assertEqual({'kimports.kern_socketpair', 'kimports.kern_writev', 'kimports.kern_readv', 'loader.kern_socketpair', 'loader.kern_writev', 'loader.kern_readv'},
                         VALIDATOR.B9B_UNSURVEYED_IDS)
        for id_ in VALIDATOR.B9B_UNSURVEYED_IDS:
            record = self.row(TABLE, id_)
            self.assertEqual('unproven', record['status'])
            self.assertIsNone(record['address'])
            self.assertIsNone(record['survey_verdict'])
            self.assertTrue(record['required_data'])
        # kern_preadv / kern_pwritev (the sibling raw imports) keep their surveyed, proven records.
        self.assertEqual('proven', self.row(TABLE, 'kimports.kern_preadv')['status'])
        self.rejects(lambda t: self.row(t, 'kimports.kern_writev').update(status='proven', survey_verdict='one_to_one', address='0x513830', address_space='text', reason=None,
                                                                          required_data=[]), 'new relay import ID has no reviewed PS5 survey proof')

    def test_cpuset_imports_are_unproven_without_selected_mask_contract(self):
        self.assertEqual({'kimports.cpuset_setthread', 'loader.cpuset_setthread'},
                         VALIDATOR.CPUSET_UNSURVEYED_IDS)
        for id_ in VALIDATOR.CPUSET_UNSURVEYED_IDS:
            record = self.row(TABLE, id_)
            self.assertEqual('unproven', record['status'])
            self.assertIsNone(record['address'])
            self.assertIsNone(record['prototype'])
            self.assertIsNone(record['survey_verdict'])
            self.assertIn('256-byte', record['reason'])
            self.assertTrue(record['required_data'])
            self.rejects(lambda t, key=id_: self.row(t, key).update(
                status='proven', address='0x847710', address_space='text',
                reason=None, required_data=[]),
                'new cpuset ID has no reviewed PS5 survey proof')

    def test_missing_id(self):
        self.rejects(lambda t: t['records'].pop(), 'missing catalog ID')

    def test_duplicate_id(self):
        self.rejects(lambda t: t['records'].__setitem__(1, copy.deepcopy(t['records'][0])), 'duplicate catalog ID')

    def test_unknown_id(self):
        self.rejects(lambda t: t['records'][0].__setitem__('id', 'kimports.invented'), 'unknown catalog ID')

    def test_unknown_field(self):
        self.rejects(lambda t: t['records'][0].__setitem__('fallback_address', '0x1234'), 'record schema')

    def test_wrong_kind(self):
        self.rejects(lambda t: t['records'][0].__setitem__('kind', 'constant'), 'kind does not match')

    def test_false_catalog_digest(self):
        self.rejects(lambda t: t['catalog'].__setitem__('id_sha256', '0' * 64), 'catalog ID set/order digest')

    def test_runnable_vs_retained(self):
        self.rejects(lambda t: self.row(t, 'symbol.version').__setitem__('runnable_index', 677), 'runnable index mismatch')

    def test_missing_signature(self):
        self.rejects(lambda t: self.row(t, 'kimports._sleep').__setitem__('prototype', None), 'complete prototype')

    def test_signature_structure(self):
        self.rejects(lambda t: self.row(t, 'kimports._sleep')['prototype'].__setitem__('argument_types', ['...']), 'types must be explicit')

    def test_signature_declaration_disagreement(self):
        self.rejects(lambda t: self.row(t, 'kimports.fget')['prototype'].__setitem__('c', 'int fget(void);'), 'declaration disagrees')

    def test_unproven_requires_reason(self):
        self.rejects(lambda t: self.row(t, 'symbol.version').__setitem__('reason', ''), 'explicit reason')

    def test_proven_needs_operand(self):
        self.rejects(lambda t: self.row(t, 'kabi.constant.PCATCH').__setitem__('value', None), 'numeric operand')

    def test_integer_not_boolean(self):
        self.rejects(lambda t: self.row(t, 'kabi.constant.PCATCH').__setitem__('value', True), 'integer or null')

    def test_zero_is_valid_offset(self):
        record = self.row(TABLE, 'kabi.offset.thread.td_lock')
        self.assertEqual('proven', record['status'])
        self.assertEqual(0, record['offset'])

    def test_offset_cannot_be_negative(self):
        self.rejects(lambda t: self.row(t, 'kabi.offset.proc.p_sysent').__setitem__('offset', -1), 'negative struct offset')

    def test_no_guessed_native_save_pointer(self):
        record = self.row(TABLE, 'kabi.offset.pcb.pcb_save')
        self.assertEqual('unproven', record['status'])
        self.assertIsNone(record['offset'])
        self.assertIn('inline', record['reason'])

    def test_ambiguous_declared_size_not_fabricated(self):
        for id_ in ('kabi.size.sysentvec', 'kabi.constant.SYSENT_FLAGS_SIZE', 'kabi.offset.sysentvec.sv_minuser'):
            record = self.row(TABLE, id_)
            self.assertEqual('unproven', record['status'])
            self.assertIsNone(record['value'])
            self.assertIsNone(record['offset'])

    def test_mutex_base_not_word(self):
        self.assertEqual(0x130, self.row(TABLE, 'kabi.offset.proc.p_mtx')['offset'])
        self.assertEqual(0xca8, self.row(TABLE, 'kabi.offset.sigacts.ps_mtx')['offset'])
        record = self.row(TABLE, 'kimports.mtx_init')
        self.assertEqual('volatile uintptr_t *', record['prototype']['argument_types'][0])
        self.assertTrue(record['adapter_required'])

    def test_fget_numeric_mode_not_rights_pointer(self):
        record = self.row(TABLE, 'kimports.fget')
        self.assertEqual(['struct thread *', 'int', 'struct file **', 'int'], record['prototype']['argument_types'])
        self.assertTrue(record['adapter_required'])

    def test_six_input_kmem(self):
        record = self.row(TABLE, 'kimports.kmem_malloc')
        self.assertEqual('0x52a940', record['address'])
        self.assertEqual(['struct vmem *', 'size_t', 'int', 'uint64_t', 'uint64_t', 'int8_t'], record['prototype']['argument_types'])
        self.assertTrue(record['adapter_required'])

    def test_five_input_named_constructor(self):
        record = next(r for r in TABLE['additional_raw_functions'] if r['function'] == 'thread_create')
        self.assertEqual('0x477a30', record['address'])
        self.assertEqual(['struct thread *', 'struct rtprio *', 'int (*)(struct thread *, void *)', 'void *', 'const char *'], record['prototype']['argument_types'])
        self.assertIn('32-byte', ' '.join(record['notes']))
        self.assertNotIn('loader.thread_create', [r['id'] for r in TABLE['records']])

    def test_user_only_wrapper_not_socket_primitive(self):
        recv = self.row(TABLE, 'kimports.kern_recvit')
        raw = self.row(TABLE, 'kimports.soreceive')
        self.assertEqual(3, len(recv['prototype']['argument_types']))
        self.assertEqual(6, len(raw['prototype']['argument_types']))
        self.assertEqual('0x532430', raw['address'])

    def test_missing_callback_setters_are_not_accept_filter(self):
        for id_ in ('kimports.soupcall_set', 'kimports.solisten_upcall_set'):
            record = self.row(TABLE, id_)
            self.assertEqual('unproven', record['status'])
            self.assertIsNone(record['address'])

    def test_duplicate_different_functions(self):
        def mutate(t):
            self.row(t, 'kimports.wakeup_one')['address'] = self.row(t, 'kimports.wakeup')['address']
        self.rejects(mutate, 'different functions or signatures')

    def test_existing_same_function_aliases(self):
        a, b = self.row(TABLE, 'kimports._sleep'), self.row(TABLE, 'loader._sleep')
        self.assertEqual(a['address'], b['address'])
        self.assertEqual(a['function'], b['function'])
        self.assertEqual(a['prototype'], b['prototype'])

    def test_alias_signature_must_agree(self):
        def mutate(t):
            r = self.row(t, 'loader._sleep')
            p = r['prototype']
            p['argument_types'] = ['void *']
            p['c'] = 'int _sleep(void *);'
        self.rejects(mutate, 'different functions or signatures')

    def test_function_outside_text(self):
        self.rejects(lambda t: self.row(t, 'kimports.wakeup').__setitem__('address', '0xcc0000'), 'outside the cited text range')

    def test_function_in_data(self):
        def mutate(t):
            self.row(t, 'kimports.wakeup').update(address='0x37a4030', address_space='data')
        self.rejects(mutate, 'function placed in data')

    def test_data_outside_image(self):
        self.rejects(lambda t: self.row(t, 'symbol.hz').__setitem__('address', '0x3c8c000'), 'outside the cited data range')

    def test_absolute_live_va_not_raw_offset(self):
        self.rejects(lambda t: self.row(t, 'kimports.wakeup').__setitem__('address', '0xffffffff9c852780'), 'outside the cited text range')

    def test_range_cannot_be_widened_to_hide_bad_address(self):
        self.rejects(lambda t: t['address_ranges']['text'].__setitem__('end_exclusive', '0xffffffffffffffff'), 'cited research envelope')

    def test_legitimate_four_byte_global(self):
        self.assertEqual('0x3b73d1c', self.row(TABLE, 'symbol.mp_ncpus')['address'])
        self.assertEqual('int32_t', self.row(TABLE, 'symbol.mp_ncpus')['c_type'])
        self.assertEqual(4, self.row(TABLE, 'symbol.mp_ncpus')['alignment_bytes'])

    def test_pointer_alignment_is_not_integer_alignment(self):
        self.rejects(lambda t: self.row(t, 'symbol.mp_ncpus').__setitem__('alignment_bytes', 8), 'typed alignment')

    def test_invalid_source_fingerprint(self):
        self.rejects(lambda t: t['sources'][0].__setitem__('sha256', 'guess'), 'SHA-256')

    def test_extra_duplicate_record_is_reported(self):
        self.rejects(lambda t: t['records'].append(copy.deepcopy(t['records'][0])), 'duplicate catalog ID')

    def test_every_citation_points_to_its_own_record(self):
        external = Path.home() / 'ps5_kernel'
        if not external.is_dir():
            self.skipTest('authoritative external research tree not installed')
        cache = {}
        for source in TABLE['sources']:
            path = external / source['path'].removeprefix('~/ps5_kernel/')
            data = path.read_bytes()
            self.assertEqual(source['sha256'], hashlib.sha256(data).hexdigest(), str(path))
        for record in TABLE['records'] + TABLE['additional_raw_functions'] + list(TABLE['helpers'].values()):
            for cite in record['evidence']:
                path = (external / cite['path'].removeprefix('~/ps5_kernel/')) if cite['path'].startswith('~/ps5_kernel/') else ROOT / cite['path']
                if cite['path'] == '~/ps5_kernel/kernel_1060.bin':
                    self.assertEqual(VALIDATOR.IMAGE_SHA256, cite['image_sha256'])
                    expected = bytes.fromhex(cite['bytes'])
                    with path.open('rb') as image:
                        image.seek(int(cite['offset'], 16))
                        self.assertEqual(expected, image.read(len(expected)))
                    continue
                if path not in cache:
                    text = path.read_text()
                    cache[path] = (text.splitlines(), json.loads(text) if path.suffix == '.json' else None)
                lines, obj = cache[path]
                self.assertLessEqual(cite['line'], len(lines), str(path))
                if 'json_pointer' in cite:
                    for key in cite['json_pointer'].split('/')[1:]:
                        key = key.replace('~1', '/').replace('~0', '~')
                        obj = obj[int(key)] if isinstance(obj, list) else obj[key]
                    source_id = record.get('source_id', record.get('id', record.get('name')))
                    self.assertEqual(source_id, obj['id'])
                    self.assertIn(json.dumps(source_id), lines[cite['line'] - 1])

    def test_compile_local_predicates_are_not_firmware_addresses(self):
        records = [r for r in TABLE['records']
                   if r.get('resolution', {}).get('operation') == 'compile_local_assert']
        self.assertEqual(51, len(records))
        for record in records:
            self.assertEqual('proven', record['status'])
            self.assertIsNone(record['address'])
            self.assertIsNone(record['offset'])
            self.assertIsNone(record['value'])
            self.assertIs(record['resolution']['expected'], True)

    def test_compile_local_predicate_cannot_be_replaced(self):
        id_ = 'inline.core.entry.blob_header.c.layout_assert.1310cdff5eb8'
        self.rejects(lambda t: self.row(t, id_)['resolution'].__setitem__(
            'declaration', '_Static_assert(1, "invented")'), 'compile-local assertion')

    def test_compile_local_expected_must_be_boolean(self):
        id_ = 'inline.core.entry.blob_header.c.layout_assert.1310cdff5eb8'
        self.rejects(lambda t: self.row(t, id_)['resolution'].__setitem__(
            'expected', 1), 'compile-local assertion')

    def test_compile_local_predicate_cannot_invent_an_address(self):
        id_ = 'inline.core.entry.blob_header.c.layout_assert.1310cdff5eb8'
        def mutate(t):
            self.row(t, id_).update(address='0x1000', address_space='text')
        self.rejects(mutate, 'compile-local assertion')

    def test_unproven_needs_exact_prerequisites(self):
        self.rejects(lambda t: self.row(t, 'symbol.version').pop('required_data'),
                     'exact required_data')

    def test_panic_is_static_only(self):
        record = self.row(TABLE, 'loader.panic')
        self.assertEqual('proven', record['status'])
        self.assertEqual('0x7fd7c0', record['address'])
        self.assertIs(record['exec_forbidden'], True)
        self.assertIn('never call', record['exec_forbidden_reason'])
        self.assertEqual(record['address'], record['disassembly_signature']['start'])

    def test_panic_execution_ban_cannot_be_removed(self):
        def mutate(t):
            record = self.row(t, 'loader.panic')
            for field in ('exec_forbidden', 'exec_forbidden_reason', 'disassembly_signature'):
                record.pop(field)
        self.rejects(mutate, 'dangerous entry requires exec_forbidden')

    def test_forbidden_callable_requires_signature(self):
        self.rejects(lambda t: self.row(t, 'loader.panic').pop('disassembly_signature'),
                     'immutable disassembly signature')

    def test_forbidden_signature_requires_matching_address(self):
        self.rejects(lambda t: self.row(t, 'loader.panic')['disassembly_signature'].__setitem__(
            'start', '0x7fd810'), 'immutable disassembly signature')

    def test_forbidden_signature_requires_matching_image(self):
        self.rejects(lambda t: self.row(t, 'loader.panic')['disassembly_signature'].__setitem__(
            'image_sha256', '0' * 64), 'immutable disassembly signature')

    def test_forbidden_signature_requires_bytes(self):
        self.rejects(lambda t: self.row(t, 'loader.panic')['disassembly_signature'].__setitem__(
            'bytes', 'not disassembly'), 'immutable disassembly signature')

    def test_forbidden_execution_needs_reason(self):
        self.rejects(lambda t: self.row(t, 'loader.panic').__setitem__(
            'exec_forbidden_reason', ''), 'specific reason')

    def test_extra_vpanic_cannot_bypass_execution_policy(self):
        def mutate(t):
            record = copy.deepcopy(t['additional_raw_functions'][0])
            for field in ('exec_forbidden', 'exec_forbidden_reason', 'disassembly_signature', 'callback_phase'):
                record.pop(field, None)
            record.update(function='vpanic', address='0x7fd810')
            record['prototype'] = {'return_type': 'void',
                                   'argument_types': ['const char *', 'void *'],
                                   'variadic': False,
                                   'c': 'void vpanic(const char *, void *);'}
            t['additional_raw_functions'].append(record)
        self.rejects(mutate, 'dangerous entry requires exec_forbidden')

    def test_fatal_address_cannot_be_renamed_to_escape_policy(self):
        def mutate(t):
            record = copy.deepcopy(t['additional_raw_functions'][0])
            for field in ('exec_forbidden', 'exec_forbidden_reason', 'disassembly_signature', 'callback_phase'):
                record.pop(field, None)
            record['address'] = '0x7fd250'
            t['additional_raw_functions'] = [record]
        self.rejects(mutate, 'dangerous entry requires exec_forbidden')

    def test_kernel_fault_injection_is_forbidden(self):
        for id_ in ('inline.core.entry.fault.c.assembly.cff9572afccb',
                    'inline.core.entry.test_k1.c.assembly.5bc7efcc5760'):
            self.assertIs(self.row(TABLE, id_)['exec_forbidden'], True)
            self.rejects(lambda t: self.row(t, id_).__setitem__('exec_forbidden', False),
                         'dangerous entry requires exec_forbidden')

    def test_socket_shutdown_is_not_machine_shutdown(self):
        for id_ in ('kimports.kern_shutdown', 'loader.kern_shutdown'):
            record = self.row(TABLE, id_)
            self.assertEqual('sys_shutdown', record['function'])
            self.assertEqual('0x558a30', record['address'])
            self.assertFalse(record.get('exec_forbidden', False))

    def test_seven_input_raw_open_is_not_six_input_import(self):
        record = self.row(TABLE, 'kimports.kern_openat')
        self.assertEqual(7, len(record['prototype']['argument_types']))
        self.assertEqual('0x8fc610', record['address'])
        self.assertTrue(record['adapter_required'])

    def test_charged_thread_allocator_is_pointer_returning(self):
        record = self.row(TABLE, 'kimports.kern_thr_alloc')
        self.assertEqual(['int'], record['prototype']['argument_types'])
        self.assertEqual('struct thread *', record['prototype']['return_type'])
        self.assertEqual('0xb88c20', record['address'])
        self.assertTrue(record['adapter_required'])

    def test_nonzero_fill_and_lexicographic_compare_are_distinct(self):
        self.assertEqual('0x4c43c0', self.row(TABLE, 'loader.memset')['address'])
        self.assertEqual('0x381ed0', self.row(TABLE, 'loader.memcmp')['address'])
        self.assertEqual('0x28e2d0', self.row(TABLE, 'loader.bcmp')['address'])

    def test_static_signature_matches_research_image_when_available(self):
        path = Path.home() / 'ps5_kernel/kernel_1060.bin'
        if not path.is_file():
            self.skipTest('authoritative external image not installed')
        with path.open('rb') as image:
            for record in TABLE['records'] + TABLE['additional_raw_functions'] + list(TABLE['helpers'].values()):
                signature = record.get('disassembly_signature')
                if signature is None:
                    continue
                expected = bytes.fromhex(signature['bytes'])
                image.seek(int(signature['start'], 16))
                self.assertEqual(expected, image.read(len(expected)))

    def test_helpers_are_separate_from_catalog_ids(self):
        self.assertIsInstance(TABLE['helpers'], dict)
        self.assertEqual(799, len(TABLE['records']))
        self.assertTrue(VALIDATOR.REQUIRED_HELPERS <= set(TABLE['helpers']))
        self.assertEqual('proven', TABLE['helpers']['pmap_kextract']['status'])

    def test_socket_send_helper_has_seven_input_target_abi(self):
        record = TABLE['helpers']['sosend']
        self.assertEqual('proven', record['status'])
        self.assertEqual('0x530ac0', record['address'])
        self.assertEqual('sosend', record['function'])
        self.assertEqual([
            'struct socket *', 'struct sockaddr *', 'struct uio *',
            'struct mbuf *', 'struct mbuf *', 'int', 'struct thread *'
        ], record['prototype']['argument_types'])
        self.rejects(lambda t: t['helpers'].pop('sosend'), 'missing required helper')

    def test_process_tailq_links_have_correct_pointer_types(self):
        next_link = TABLE['helpers']['thread.td_plist_next']
        previous_link = TABLE['helpers']['thread.td_plist_prev']
        self.assertEqual('proven', next_link['status'])
        self.assertEqual('proven', previous_link['status'])
        self.assertEqual(16, next_link['offset'])
        self.assertEqual('struct thread *', next_link['c_type'])
        self.assertEqual(24, previous_link['offset'])
        self.assertEqual('struct thread **', previous_link['c_type'])
        self.assertIn('NOT a direct previous-thread', previous_link['notes'][0])

    def test_current_pcb_is_kernel_gs_pointer_slot(self):
        record = TABLE['helpers']['pcpu.pc_curpcb']
        self.assertEqual('proven', record['status'])
        self.assertEqual(32, record['offset'])
        self.assertEqual('struct pcb *', record['c_type'])
        self.assertIsNone(record['address'])
        self.assertTrue(any(e.get('offset') == '0x24b527' for e in record['evidence']))

    def test_lock_name_is_object_base_relative(self):
        record = TABLE['helpers']['lock_object.lo_name']
        self.assertEqual('proven', record['status'])
        self.assertEqual(0, record['offset'])
        self.assertEqual('const char *', record['c_type'])

    def test_surveyed_process_operands_are_explicit_constants(self):
        for name, value in [
                ('kproc.p_flag_required_mask', 0x204),
                ('thread.td_pflags_kthread_mask', 0x200000),
                ('thread.running_state', 4),
                ('trapframe.syscall_tf_err', 2),
                ('trapframe.syscall_tf_flags', 1)]:
            record = TABLE['helpers'][name]
            self.assertEqual('proven', record['status'])
            self.assertEqual('constant', record['kind'])
            self.assertEqual(value, record['value'])
            self.assertIsNone(record['address'])
        self.assertIn('NOT a user-thread marker',
                      TABLE['helpers']['thread.td_pflags_kthread_mask']['notes'][0])

    def test_socket_native_release_stays_unqualified(self):
        record = TABLE['helpers']['socket_mbuf_release_nocallback']
        self.assertEqual('unproven', record['status'])
        self.assertIn('producer/refcount/type', record['reason'])
        self.assertTrue(record['required_data'])
        self.assertTrue(record['callback_phase'])
        self.assertFalse(record.get('exec_forbidden', False))
        self.assertIsNone(record['address'])
        self.rejects(lambda t: t['helpers'].pop('socket_mbuf_release_nocallback'),
                     'missing required helper')

    def test_io_field_offsets_preserve_target_access_widths(self):
        expected = [
            ('file.f_type', 0x20, 'uint16_t'),
            ('file.f_flag', 0x24, 'uint32_t'),
            ('socket.so_rcv_lock', 0xf0, 'uintptr_t'),
            ('socket.so_rcv_cc', 0x14c, 'uint32_t'),
            ('socket.so_snd_lock', 0x238, 'uintptr_t'),
            ('socket.so_snd_state', 0x260, 'uint8_t'),
            ('socket.so_rcv_state', 0x118, 'uint8_t'),
            ('nameidata.path', 0, 'const char *'),
            ('nameidata.segment', 8, 'int32_t'),
            ('nameidata.dirfd', 0x38, 'int32_t'),
            ('nameidata.thread', 0x98, 'struct thread *'),
            ('nameidata.rights', 0x10, 'uint64_t[2]'),
            ('nameidata.flags', 0x90, 'uint64_t'),
        ]
        for name, offset, c_type in expected:
            with self.subTest(name=name):
                record = TABLE['helpers'][name]
                self.assertEqual('proven', record['status'])
                self.assertEqual('field', record['kind'])
                self.assertEqual(offset, record['offset'])
                self.assertEqual(c_type, record['c_type'])
                self.assertTrue(any(e.get('bytes') for e in record['evidence']))
                self.rejects(lambda t: t['helpers'].pop(name),
                             'missing required helper')

    def test_socket_shutdown_observers_are_only_proven_byte_views(self):
        for field, mask in [('snd', 0x10), ('rcv', 0x20)]:
            state = TABLE['helpers']['socket.so_%s_state' % field]
            self.assertIn('LOW-BYTE', state['notes'][0])
            record = TABLE['helpers']['socket.%s_shutdown_mask' % field]
            self.assertEqual('proven', record['status'])
            self.assertEqual('constant', record['kind'])
            self.assertEqual(mask, record['value'])

    def test_page_zero_flag_oracle_stays_independently_unproven(self):
        record = TABLE['helpers']['vm_page_zero_flag_producer']
        self.assertEqual('contract', record['kind'])
        self.assertEqual('unproven', record['status'])
        for key in ('address', 'address_space', 'offset', 'value',
                    'prototype', 'function'):
            self.assertIsNone(record[key])
        self.assertIn('kernel-owned PG_ZERO', record['reason'])
        self.assertTrue(any('lock' in item for item in record['required_data']))
        self.assertTrue(any('incorrect candidate field offset' in item
                            for item in record['required_data']))
        self.rejects(lambda t: t['helpers'].pop('vm_page_zero_flag_producer'),
                     'missing required helper')

    def test_allocator_flags_operand_is_independent_binary_word_field(self):
        record = TABLE['helpers']['vm_page_allocator_zero_flags_field']
        self.assertEqual('field', record['kind'])
        self.assertEqual('proven', record['status'])
        self.assertEqual(98, record['offset'])
        self.assertEqual('uint16_t', record['c_type'])
        self.assertIsNone(record['address'])
        self.assertNotIn('source_id', record)
        witness = record['evidence'][0]
        self.assertEqual('~/ps5_kernel/kernel_1060.bin', witness['path'])
        self.assertEqual('0xb8305f', witness['offset'])
        self.assertTrue(witness['bytes'].endswith('664189442462'))
        self.assertNotIn('json_pointer', witness)
        self.rejects(lambda t: t['helpers'].pop('vm_page_allocator_zero_flags_field'),
                     'missing required helper')

    def test_global_identity_oracles_use_immutable_constant_names(self):
        for name, field, label in (
                ('kernel_arena_identity_oracle', 'vmem.vm_name', 'kernel arena'),
                ('namei_zone_identity_oracle', 'uma_zone.uz_name', 'NAMEI')):
            with self.subTest(name=name):
                record = TABLE['helpers'][name]
                self.assertEqual('contract', record['kind'])
                self.assertEqual('proven', record['status'])
                self.assertEqual('constant_name_identity', record['resolution']['operation'])
                self.assertEqual(field, record['resolution']['name_field'])
                self.assertEqual((label + '\0').encode().hex(),
                                 record['resolution']['canonical_name_hex'])
                self.assertEqual([], record['required_data'])
                self.assertTrue(any(cite.get('offset') == record['address']
                                    for cite in record['evidence']))
                self.rejects(lambda t: t['helpers'][name]['resolution'].__setitem__(
                    'canonical_name_hex', '00'), 'constant-name identity recipe')
                self.rejects(lambda t: t['helpers'].pop(name),
                             'missing required helper')

    def test_role_identity_oracles_use_immutable_constant_names(self):
        for name, source_id, literal in (
                ('proctree_lock_identity_oracle', 'symbol.proctree_lock', 'proctree'),
                ('pa_lock_identity_oracle', 'symbol.pa_lock', 'vm page'),
                ('soname_type_identity_oracle', 'symbol.M_SONAME', 'soname'),
                ('sysctl_kern_oid_identity_oracle', 'symbol.sysctl___kern', 'kern')):
            with self.subTest(name=name):
                record = TABLE['helpers'][name]
                self.assertEqual('contract', record['kind'])
                self.assertEqual('proven', record['status'])
                self.assertEqual(source_id, record['source_id'])
                self.assertEqual((literal + '\0').encode().hex(),
                                 record['resolution']['canonical_name_hex'])
                self.assertTrue(record['resolution']['read_only'])
                self.assertTrue(record['resolution']['callback_free'])
                self.rejects(lambda t: t['helpers'][name]['resolution'].__setitem__(
                    'pointer_must_equal_canonical', False), 'constant-name identity recipe')
                self.rejects(lambda t: t['helpers'].pop(name),
                             'missing required helper')

    def test_missing_required_helper(self):
        self.rejects(lambda t: t['helpers'].pop('pmap_kextract'), 'missing required helper')

    def test_helper_key_must_match_name(self):
        self.rejects(lambda t: t['helpers']['malloc'].__setitem__('name', 'free'),
                     'helper name/key mismatch')

    def test_helper_signature_is_required(self):
        self.rejects(lambda t: t['helpers']['pmap_kextract'].__setitem__('prototype', None),
                     'complete prototype')

    def test_helper_aliases_share_canonical_identity(self):
        a, b = TABLE['helpers']['pmap_kextract'], TABLE['helpers']['vtophys']
        self.assertEqual(a['address'], b['address'])
        self.assertEqual(a['function'], b['function'])
        self.assertEqual(a['prototype'], b['prototype'])

    def test_helper_collision_checks_include_catalog(self):
        self.rejects(lambda t: t['helpers']['pmap_kextract'].__setitem__(
            'address', TABLE['helpers']['malloc']['address']),
            'different functions or signatures')

    def test_unknown_helper_status_is_rejected(self):
        self.rejects(lambda t: t['helpers']['m_get'].__setitem__('status', 'probably'),
                     'helper status')

    def test_unproven_helper_needs_exact_reason(self):
        self.rejects(lambda t: t['helpers']['vmspace_alloc'].__setitem__('reason', ''),
                     'unproven helper needs a reason')

    def test_unproven_helper_needs_requirements(self):
        self.rejects(lambda t: t['helpers']['uma_zdestroy'].__setitem__('required_data', []),
                     'unproven helper needs a reason')

    def test_helper_citations_are_required(self):
        self.rejects(lambda t: t['helpers']['M_TEMP'].__setitem__('evidence', []),
                     'authoritative file-and-line citation')

    def test_binary_evidence_cannot_change_image(self):
        def mutate(t):
            cite = next(e for e in t['helpers']['M_TEMP']['evidence'] if 'bytes' in e)
            cite['image_sha256'] = '0' * 64
        self.rejects(mutate, 'immutable binary evidence')

    def test_binary_evidence_cannot_escape_image(self):
        def mutate(t):
            cite = next(e for e in t['helpers']['M_TEMP']['evidence'] if 'bytes' in e)
            cite['offset'] = '0x3c8c000'
        self.rejects(mutate, 'binary evidence outside')

    def test_dmap_is_live_computation_not_fallback_constant(self):
        record = TABLE['helpers']['DMAP_BASE']
        self.assertEqual('expression', record['kind'])
        self.assertIsNone(record['address'])
        self.assertIsNone(record['value'])
        self.assertEqual('dmap_pml4_slot', record['resolution']['pml4_slot'])
        self.assertEqual('0x39b1194', TABLE['helpers']['dmap_pml4_slot']['address'])
        self.assertEqual('0x39b1198', TABLE['helpers']['dmap_pdpt_slot']['address'])

    def test_dmap_cannot_freeze_fallback(self):
        self.rejects(lambda t: t['helpers']['DMAP_BASE'].__setitem__(
            'value', 0xffffff0000000000), 'live helper expression')

    def test_live_expression_recipe_cannot_change(self):
        self.rejects(lambda t: t['helpers']['PTE_FOR_VA']['resolution'].__setitem__(
            'leaf_bytes', 16), 'live helper expression')

    def test_live_expression_dependency_must_be_proven(self):
        def mutate(t):
            t['helpers']['dmap_pml4_slot'].update(
                status='unproven', reason='test missing value', required_data=['test missing value'])
        self.rejects(mutate, 'expression dependency is unproven')

    def test_physical_dmap_requires_proven_base(self):
        def mutate(t):
            t['helpers']['DMAP_BASE'].update(
                status='unproven', reason='test missing base', required_data=['test missing base'])
        self.rejects(mutate, 'expression dependency is unproven')

    def test_kernel_pmap_is_object_not_pointer_variable(self):
        record = TABLE['helpers']['kernel_pmap']
        self.assertEqual('proven', record['status'])
        self.assertEqual('0x39b0ef8', record['address'])
        self.assertEqual('struct pmap', record['c_type'])
        self.assertNotIn('resolution', record)

    def test_field_helpers_do_not_invent_function_addresses(self):
        for name, offset in [('vm_map.pmap', 0x1d8), ('file.f_count', 0x28),
                             ('pmap.pm_stats.resident_count', 0x50),
                             ('pmap.pm_stats.wired_count', 0x58)]:
            record = TABLE['helpers'][name]
            self.assertEqual('field', record['kind'])
            self.assertEqual(offset, record['offset'])
            self.assertIsNone(record['address'])

    def test_module_callbacks_run_only_in_final_phase(self):
        for name in ('callout_init', 'callout_reset_sbt_on', 'eventhandler_register',
                     'eventhandler_deregister', 'kproc_create', 'kthread_add',
                     'kthread_exit', 'm_freem', 'mbuf_external_init',
                     'uma_zalloc_arg', 'uma_zfree_arg', 'wakeup', 'wakeup_one',
                     'thread_lock_flags_'):
            record = TABLE['helpers'][name]
            self.assertIs(record['callback_phase'], True)
            self.assertFalse(record.get('exec_forbidden', False))
            self.rejects(lambda t: t['helpers'][name].pop('callback_phase'),
                         'callback helper requires callback_phase')

    def test_callback_gate_cannot_be_restored_as_execution_ban(self):
        self.rejects(lambda t: t['helpers']['kthread_add'].update(
            exec_forbidden=True, exec_forbidden_reason='obsolete callback ban'),
            'non-dangerous entry must not be exec_forbidden')

    def test_catalog_callback_fixture_is_not_execution_forbidden(self):
        record = self.row(TABLE, 'kimports.kproc_create')
        self.assertTrue(record['callback_phase'])
        self.assertFalse(record.get('exec_forbidden', False))
        self.rejects(lambda t: self.row(t, 'kimports.kproc_create').pop(
            'callback_phase'), 'callback site requires callback_phase')

    def test_receive_upcall_clear_runs_in_callback_phase(self):
        for id_ in ('kimports.soupcall_clear', 'loader.soupcall_clear'):
            record = self.row(TABLE, id_)
            self.assertEqual('0x534cc0', record['address'])
            self.assertTrue(record['callback_phase'])
            self.assertFalse(record.get('exec_forbidden', False))
            self.rejects(lambda t, key=id_: self.row(t, key).pop('callback_phase'),
                         'callback site requires callback_phase')

    def test_scheduler_enqueue_is_owned_worker_callback_phase(self):
        for id_ in ('kimports.sched_add', 'loader.sched_add'):
            record = self.row(TABLE, id_)
            self.assertEqual('0x6d17c0', record['address'])
            self.assertTrue(record['callback_phase'])
            self.assertFalse(record.get('exec_forbidden', False))
            self.rejects(lambda t, key=id_: self.row(t, key).pop('callback_phase'),
                         'callback site requires callback_phase')
        helper = TABLE['helpers']['sched_add']
        self.assertEqual('proven', helper['status'])
        self.assertTrue(helper['callback_phase'])
        self.rejects(lambda t: t['helpers']['sched_add'].pop('callback_phase'),
                     'callback helper requires callback_phase')

    def test_child_pcb_copy_enters_only_owned_worker_callback_phase(self):
        for id_ in ('kimports.cpu_copy_thread', 'loader.cpu_copy_thread'):
            record = self.row(TABLE, id_)
            self.assertEqual('0xa50c70', record['address'])
            self.assertEqual(['struct thread *', 'struct thread *'],
                             record['prototype']['argument_types'])
            self.assertTrue(record['callback_phase'])
            self.rejects(lambda t, key=id_: self.row(t, key).pop('callback_phase'),
                         'callback site requires callback_phase')

    def test_sysctl_handler_is_callable_on_owned_request(self):
        record = self.row(TABLE, 'loader.sysctl_handle_int')
        self.assertTrue(record['callback_phase'])
        self.assertFalse(record.get('exec_forbidden', False))
        self.assertEqual('0x57d970', record['address'])

    def test_terminal_helper_cannot_exit_the_test_caller(self):
        self.assertIs(TABLE['helpers']['exit1']['exec_forbidden'], True)
        self.rejects(lambda t: t['helpers']['exit1'].__setitem__('exec_forbidden', False),
                     'dangerous entry requires exec_forbidden')

    def test_sy_call_fixture_uses_private_callback_phase(self):
        record = self.row(TABLE, 'hook.sysent.sy_call')
        self.assertTrue(record['callback_phase'])
        self.assertFalse(record.get('exec_forbidden', False))
        self.rejects(lambda t: self.row(t, 'hook.sysent.sy_call').pop(
            'callback_phase'), 'callback site requires callback_phase')

    def test_owned_mbuf_external_size_is_panic_safe(self):
        helpers = TABLE['helpers']
        self.assertEqual(0x100, helpers['mbuf.ext_supported_size']['value'])
        self.assertEqual('0x4696b0', helpers['mbuf_external_init']['address'])
        self.assertEqual(0x10, helpers['mbuf.m_data']['offset'])
        self.assertEqual(0x18, helpers['mbuf.m_len']['offset'])
        self.assertEqual(253, helpers['mbuf.ext_mod_type']['value'])
        self.assertEqual(0x100, helpers['mbuf.ext_flag']['value'])
        self.assertEqual(0x1c, helpers['mbuf.m_flags']['offset'])
        self.assertTrue(any(e.get('offset') == '0x4699e6'
                            for e in helpers['mbuf.ext_supported_size']['evidence']))
        for name in ('m_get', 'm_extadd'):
            self.assertEqual('unproven', helpers[name]['status'])
            self.assertIsNone(helpers[name]['address'])
        self.rejects(lambda t: t['helpers'].pop('mbuf.ext_supported_size'),
                     'missing required helper')

    def test_private_signal_callback_chains_stock_handler(self):
        self.assertEqual(0x30, TABLE['helpers']['sysentvec.sendsig_callback']['offset'])
        self.assertTrue(TABLE['helpers']['sysentvec.sendsig_callback']['callback_phase'])
        self.assertEqual('0x2aea50', TABLE['helpers']['sysentvec.stock_sendsig_entry']['address'])
        self.assertEqual(0xe8, TABLE['helpers']['sysentvec.sibling_detach_callback']['offset'])
        self.assertEqual(0xf0, TABLE['helpers']['sysentvec.user_pagefault_callback']['offset'])
        self.rejects(lambda t: t['helpers'].pop('sysentvec.sendsig_callback'),
                     'missing required helper')

    def test_stock_sysentvec_identity_checks_all_three_objects(self):
        for name, address in (('sysentvec.stock_677', '0x1a7a850'),
                              ('sysentvec.stock_734', '0x1a7a6d8'),
                              ('sysentvec.stock_734_alt', '0x27ae240')):
            helper = TABLE['helpers'][name]
            self.assertEqual('proven', helper['status'])
            self.assertEqual(address, helper['address'])
            self.assertEqual('struct sysentvec', helper['c_type'])
            self.rejects(lambda t, key=name: t['helpers'][key].__setitem__(
                'address', '0x1'), 'stock sysentvec requires proven read-only object address')

    def test_signal_layout_offsets_are_callback_phase_sites(self):
        ids = ('kabi.offset.ksiginfo.ksi_addr', 'kabi.offset.ksiginfo.ksi_code',
               'kabi.offset.ksiginfo.ksi_signo', 'kabi.offset.ksiginfo.ksi_trapno',
               'kabi.offset.sysentvec.sv_sendsig',
               'kabi.offset.sysentvec.sv_thread_detach',
               'kabi.offset.sysentvec.sv_trap',
               'kabi.offset.trapframe.tf_addr', 'kabi.offset.trapframe.tf_r11',
               'kabi.offset.trapframe.tf_trapno')
        for id_ in ids:
            self.assertEqual('proven', self.row(TABLE, id_)['status'])
            self.assertIs(self.row(TABLE, id_)['callback_phase'], True)
            self.rejects(lambda t, key=id_: self.row(t, key).pop('callback_phase'),
                         'callback site requires callback_phase=true')

    def test_mbuf_layout_checks_execute_with_external_free_callback(self):
        for id_, offset in (('kabi.offset.mbuf.m_data', 0x10),
                            ('kabi.offset.mbuf.m_len', 0x18),
                            ('kabi.offset.mbuf.m_next', 0)):
            record = self.row(TABLE, id_)
            self.assertEqual(offset, record['offset'])
            self.assertTrue(record['callback_phase'])
            self.rejects(lambda t, key=id_: self.row(t, key).pop('callback_phase'),
                         'callback site requires callback_phase')

    def test_interface_clone_extension_is_owned_not_stock_padding(self):
        helpers = TABLE['helpers']
        self.assertEqual(0x3145584543494649, helpers['iface_clone_owner_magic']['value'])
        self.assertEqual(0x200, helpers['iface_clone_owner_magic_offset']['offset'])
        self.assertEqual(0x208, helpers['private_vector_callback_owner']['offset'])
        self.assertEqual(0x210, helpers['private_vector_callback_active']['offset'])
        self.assertEqual('uint32_t', helpers['private_vector_callback_active']['c_type'])
        self.assertEqual(0x218, helpers['private_vector_stock_sendsig_original']['offset'])
        self.assertEqual(0x30, helpers['sysentvec.sendsig_callback']['offset'])
        for name, offset in (('private_vector_original_syscall', 0x220),
                             ('private_vector_original_fetch', 0x228),
                             ('private_vector_original_set', 0x230),
                             ('private_vector_original_trap', 0x238)):
            self.assertEqual(offset, helpers[name]['offset'])
            self.assertTrue(helpers[name]['callback_phase'])
        for name in ('iface_clone_owner_magic', 'iface_clone_owner_magic_offset',
                     'private_vector_callback_owner', 'private_vector_callback_active',
                     'private_vector_stock_sendsig_original',
                     'private_vector_original_syscall', 'private_vector_original_fetch',
                     'private_vector_original_set', 'private_vector_original_trap'):
            self.assertEqual('proven', helpers[name]['status'])
            self.assertTrue(any(e['path'] == 'ps5/loader-patches/interface-test-mode.patch'
                                for e in helpers[name]['evidence']))
            self.rejects(lambda t, key=name: t['helpers'][key].__setitem__(
                'status', 'unproven'), 'owned interface clone extension contract mismatch')
        self.rejects(lambda t: t['helpers']['private_vector_callback_owner'].__setitem__(
            'offset', 0x110), 'owned interface clone extension contract mismatch')
        self.rejects(lambda t: t['helpers']['private_vector_callback_active'].__setitem__(
            'c_type', 'uint64_t'), 'owned interface clone extension contract mismatch')
        self.rejects(lambda t: t['helpers']['private_vector_stock_sendsig_original'].__setitem__(
            'offset', 0x110), 'owned interface clone extension contract mismatch')
        self.rejects(lambda t: t['helpers']['sysentvec.sendsig_callback'].__setitem__(
            'offset', 0x38), 'captured stock sendsig source must match native callback offset')

    def test_unowned_thread_unwind_stays_unproven_until_lifecycle_is_typed(self):
        for name in ('owned_thread_allocation_unwind', 'owned_scheduler_fork_context',
                     'owned_thread_link_unwind', 'owned_single_exit_lifecycle',
                     'thread_exit_precursor'):
            record = TABLE['helpers'][name]
            self.assertEqual('unproven', record['status'])
            self.assertEqual('contract', record['kind'])
            self.assertTrue(record['callback_phase'])
            self.assertTrue(record['required_data'])
            self.rejects(lambda t, key=name: t['helpers'][key].pop('callback_phase'),
                         'callback helper requires callback_phase')

    def test_detach_requires_real_owned_single_exit_sibling(self):
        helper = TABLE['helpers']['owned_sibling_detach_trigger']
        self.assertEqual('unproven', helper['status'])
        self.assertIsNone(helper['address'])
        self.assertIn('SINGLE_EXIT', helper['reason'])

    def test_zone_constructor_requires_matched_destruction(self):
        create = TABLE['helpers']['uma_zcreate']
        destroy = TABLE['helpers']['uma_zdestroy']
        self.assertEqual('proven', create['status'])
        self.assertEqual('0x47acb0', create['address'])
        self.assertEqual(8, len(create['prototype']['argument_types']))
        self.assertEqual('unproven', destroy['status'])
        self.assertIsNone(destroy['address'])

    def test_child_fork_remains_forbidden(self):
        self.assertIs(TABLE['helpers']['fork1']['exec_forbidden'], True)
        self.assertEqual('unproven', TABLE['helpers']['child_fork_vector_lifetime']['status'])

    def test_runtime_thread_id_is_user_syscall_not_kernel_call(self):
        record = TABLE['helpers']['runtime_thr_self_tid']
        self.assertEqual('proven', record['status'])
        self.assertEqual('user_syscall', record['kind'])
        self.assertEqual('user', record['execution_domain'])
        self.assertEqual(432, record['value'])
        self.assertEqual(['long *'], record['prototype']['argument_types'])
        self.assertEqual(8, record['resolution']['output_bytes'])
        self.assertEqual(0x9c, TABLE['helpers']['thread.td_tid']['offset'])
        self.assertIsNone(record['address'])

    def test_runtime_thread_id_number_cannot_be_guessed(self):
        self.rejects(lambda t: t['helpers']['runtime_thr_self_tid'].__setitem__(
            'value', 431), 'user thread-ID syscall ABI')

    def test_runtime_thread_id_width_cannot_be_native_guess(self):
        self.rejects(lambda t: t['helpers']['runtime_thr_self_tid']['resolution'].__setitem__(
            'output_bytes', 4), 'user thread-ID syscall ABI')

    def test_user_syscall_cannot_be_rebound_as_kernel_entry(self):
        def mutate(t):
            t['helpers']['runtime_thr_self_tid'].update(
                address='0x477ed0', address_space='text')
        self.rejects(mutate, 'user thread-ID syscall ABI')

    def test_runtime_fs_and_gs_base_getters_match_target_sysarch_dispatch(self):
        for name, operation, pcb_offset in (('runtime_fsbase_get', 0x80, 0x40),
                                            ('runtime_gsbase_get', 0x82, 0x48)):
            record = TABLE['helpers'][name]
            self.assertEqual('proven', record['status'])
            self.assertEqual('user_syscall', record['kind'])
            self.assertEqual('user', record['execution_domain'])
            self.assertEqual(165, record['value'])
            self.assertEqual('sysarch', record['function'])
            self.assertEqual(['int', 'void *'], record['prototype']['argument_types'])
            self.assertEqual(operation, record['resolution']['suboperation'])
            self.assertEqual(pcb_offset, record['resolution']['pcb_offset'])
            self.assertEqual(8, record['resolution']['output_bytes'])
            self.assertIsNone(record['address'])
            self.rejects(lambda t, key=name: t['helpers'][key]['resolution'].__setitem__(
                'suboperation', 0x81), 'invalid user sysarch syscall ABI')

    def test_runtime_monotonic_clock_is_a_user_syscall_not_bare_uptime(self):
        clock = TABLE['helpers']['runtime_monotonic_clock_gettime']
        self.assertEqual('proven', clock['status'])
        self.assertEqual('user_syscall', clock['kind'])
        self.assertEqual('user', clock['execution_domain'])
        self.assertEqual(232, clock['value'])
        self.assertEqual(4, clock['resolution']['clock_id'])
        self.assertEqual(16, clock['resolution']['output_bytes'])
        self.assertIsNone(clock['address'])
        self.rejects(lambda t: t['helpers']['runtime_monotonic_clock_gettime'][
            'resolution'].__setitem__('clock_id', 1), 'invalid user clock syscall ABI')

    def test_target_robust_list_register_is_op27_not_native_op26(self):
        record = TABLE['helpers']['runtime_robust_list_register']
        self.assertEqual('proven', record['status'])
        self.assertEqual('user_syscall', record['kind'])
        self.assertEqual(454, record['value'])
        self.assertEqual(27, record['resolution']['suboperation'])
        self.assertEqual(24, record['resolution']['input_bytes_max'])
        self.assertEqual([0x3d8, 0x3e0, 0x3e8],
                         record['resolution']['thread_offsets'])
        self.assertIn('does not provide a user query', record['notes'][1])
        self.rejects(lambda t: t['helpers']['runtime_robust_list_register'][
            'resolution'].__setitem__('suboperation', 26),
            'invalid user robust-list syscall ABI')

    def test_user_witness_contracts_cannot_invent_missing_syscalls(self):
        for name in ('runtime_robust_list_preserve_restore',
                     'runtime_thread_name_set_query', 'runtime_process_comm_set_query',
                     'runtime_user_pending_signal_query',
                     'runtime_user_cpu_ticks_getrusage'):
            record = TABLE['helpers'][name]
            self.assertEqual('unproven', record['status'])
            self.assertEqual('contract', record['kind'])
            self.assertIsNone(record['address'])
            self.assertIsNone(record['value'])
            self.assertTrue(record['required_data'])
            self.rejects(lambda t, key=name: t['helpers'][key].update(
                status='proven', reason=None, required_data=[]),
                'proven helper needs a numeric operand')

    def test_exact_unproven_lifetime_gates_remain_explicit(self):
        for name in ('owned_thread_lifecycle', 'owned_process_lifecycle',
                     'runtime_owned_thread_504', 'private_vm_map_init_destroy',
                     'bounded_worker_stop_join', 'thread_reap_barrier'):
            record = TABLE['helpers'][name]
            self.assertEqual('unproven', record['status'])
            self.assertTrue(record['required_data'])
            self.assertIsNone(record['address'])

    def test_current_thread_nesting_helpers_are_typed(self):
        for name in ('sched_pin', 'sched_unpin', 'spinlock_enter', 'spinlock_exit'):
            record = TABLE['helpers'][name]
            self.assertEqual('proven', record['status'])
            self.assertEqual('void', record['prototype']['return_type'])
            self.assertEqual([], record['prototype']['argument_types'])

    def test_cli(self):
        run = subprocess.run([sys.executable, str(ROOT / 'ps5/iface/validate_bindings.py')], cwd=ROOT, capture_output=True, text=True, check=False)
        self.assertEqual(0, run.returncode, run.stdout + run.stderr)
        result = json.loads(run.stdout)
        self.assertTrue(result['ok'])
        self.assertEqual(799, result['records'])
        self.assertEqual(len(TABLE['helpers']), result['helpers'])
        self.assertEqual([], result['errors'])


if __name__ == '__main__':
    unittest.main()
