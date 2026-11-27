#!/usr/bin/env python3
"""Check the actual frame reader, narrow flags width and user register witnesses."""
import unittest
from ps5_iface_function_proc_thread_host import (
    binding_records, check_manifest, compile_family, family_document, ni_body)
from ps5_iface_layout_signal_host import (
    SIGNAL_SECTIONS, SIGNAL_STUBS, staged_hook_calls)

FAMILY = 'layout_trapframe'


class TrapframeLayoutFamilyTest(unittest.TestCase):
    def test_exact_coverage_and_forbidden_rejection(self):
        check_manifest(self, FAMILY)

    def test_live_success_each_bad_register_and_uninitialized_ni(self):
        records = binding_records()
        body = []
        live = [c for c in family_document(FAMILY)['cases']
                if c['execution'] == 'live_object' and
                c.get('phase') != 'callback' and
                c.get('witnesses') != ['user_segment_selectors']]
        self.assertEqual(len(live), 14)
        for case in live:
            record = records[case['id']]
            index, offset = record['runnable_index'], record['offset']
            width = 'put32' if case['id'].endswith('tf_flags') else 'put64'
            bad_value = 0 if case['id'].endswith('tf_flags') else 1
            call = f'ps5_iface_{FAMILY}({index}u,td,uap)'
            body.extend([f'init_fixture(backing,sizeof(backing),{index});',
                         # Nonzero selectors adjacent to flags catch accidental 64-bit loads.
                         'put32((void *)at64(td,1120),140,0x003b003b);',
                         f'expect({call},IFACE_STATUS_PASS);',
                         f'{width}((void *)at64(td,1120),{offset},{bad_value});',
                         f'expect({call},IFACE_STATUS_FAIL);'])
        # Real frame reads must not happen through an invalid pointer or wrong GS td.
        index = records['kabi.offset.trapframe.tf_rcx']['runnable_index']
        body.extend([f'init_fixture(backing,sizeof(backing),{index});',
                     'put64(td,1120,0);',
                     f'expect(ps5_iface_{FAMILY}({index},td,uap),IFACE_STATUS_FAIL);',
                     f'init_fixture(backing,sizeof(backing),{index});',
                     'put64(pcpu,0,0);',
                     f'expect(ps5_iface_{FAMILY}({index},td,uap),IFACE_STATUS_FAIL);',
                     ni_body(FAMILY)])
        compile_family(FAMILY, '\n'.join(body))

    def test_oversized_field_is_rejected_before_frame_read(self):
        records = binding_records()
        targets = ('kabi.offset.trapframe.tf_rcx',
                   'kabi.offset.trapframe.tf_flags')
        overrides = {ident: 0xfffffff8 for ident in targets}
        body = []
        for ident in targets:
            index = records[ident]['runnable_index']
            body.extend([f'init_fixture(backing,sizeof(backing),{index});',
                         f'{{uint64_t result=ps5_iface_{FAMILY}({index}u,td,uap);',
                         'expect(result,IFACE_STATUS_FAIL);',
                         'assert(((result>>16)&0xffff)==4);}',
                         ])
        # A frame+4GiB read from the host stack would fault; the fourth
        # assertion is the range check and no register assertion is reached.
        compile_family(FAMILY, '\n'.join(body), offset_overrides=overrides)


    def test_four_independent_user_selector_witnesses(self):
        records = binding_records()
        cases = [case for case in family_document(FAMILY)['cases']
                 if case.get('witnesses') == ['user_segment_selectors']]
        self.assertEqual(len(cases), 4)
        body = ['alignas(8) struct iface_runtime_witness_v1 witness;',
                'alignas(8) struct iface_runtime_extra_v1 extra;']
        selectors = {'tf_ds': ('ds', 0x3b), 'tf_es': ('es', 0x23),
                     'tf_fs': ('fs', 0x43), 'tf_gs': ('gs', 0x53)}
        for case in cases:
            ident = case['id'].rsplit('.', 1)[-1]
            name, value = selectors[ident]
            index, offset = records[case['id']]['runnable_index'], case['binding']['offset']
            call = f'ps5_iface_{FAMILY}({index}u,td,uap)'
            body.extend([f'init_fixture(backing,sizeof(backing),{index}u);',
                         'memset(&witness,0,sizeof(witness));',
                         'memset(&extra,0,sizeof(extra));',
                         'witness.magic=IFACE_WITNESS_MAGIC;',
                         'witness.version=IFACE_WITNESS_VERSION;',
                         'witness.size=sizeof(witness);',
                         f'witness.index={index}u;',
                         'witness.flags=IFACE_WITNESS_SELECTORS;',
                         'witness.reserved=(uintptr_t)&extra;',
                         'extra.magic=IFACE_EXTRA_MAGIC;',
                         'extra.version=IFACE_EXTRA_VERSION;',
                         'extra.size=sizeof(extra);',
                         f'extra.index={index}u;',
                         f'extra.{name}={value}u;',
                         f'*(uint16_t *)(at64(td,1120)+{offset}u)={value}u;',
                         'uap[5]=(uintptr_t)&witness;',
                         f'expect({call},IFACE_STATUS_PASS);',
                         f'*(uint16_t *)(at64(td,1120)+{offset}u)={value+1}u;',
                         f'expect({call},IFACE_STATUS_FAIL);',
                         f'*(uint16_t *)(at64(td,1120)+{offset}u)={value}u;',
                         'extra.index++;',
                         f'expect({call},IFACE_STATUS_FAIL);',
                         f'extra.index={index}u;',
                         'witness.flags=0;',
                         f'expect({call},IFACE_STATUS_FAIL);'])
        compile_family(FAMILY, '\n'.join(body))

    def test_late_fault_hook_continues_native_exception(self):
        index = binding_records()['kabi.offset.trapframe.tf_addr']['runnable_index']
        body = [
            f'init_fixture(backing,sizeof(backing),{index}u);',
            f'setup_signal({index}u);',
            'put64(sig_vector,IFACE_CLONE_OWNER_OFFSET,0);',
            'assert(ps5_trap_user_fault(sibling_td)==1);',
            'assert(at64(sig_vector,IFACE_CLONE_ACTIVE_OFFSET)==0);',
            'put64(sig_vector,IFACE_CLONE_EXTENSION_OFFSET,0);',
            'assert(ps5_trap_user_fault(sibling_td)==1);',
            'assert(at64(sig_vector,IFACE_CLONE_ACTIVE_OFFSET)==0);',
            'put64(proc,PS5_BINDING_KABI_OFFSET_PROC_P_SYSENT_FIELD_OFFSET,'
            '(uintptr_t)(sig_stock_vector+8));',
            'assert(ps5_trap_user_fault(sibling_td)==1);',
        ]
        compile_family(FAMILY, '\n'.join(body),
                       stubs=SIGNAL_STUBS, extra_sections=SIGNAL_SECTIONS)

    def test_owned_user_fault_callback_frame_and_witness(self):
        records = binding_records()
        cases = [case for case in family_document(FAMILY)['cases']
                 if case.get('phase') == 'callback']
        self.assertEqual(len(cases), 3)
        body = ['trap_mode=1;']
        for n, case in enumerate(cases, 1):
            self.assertEqual(case['kernel_callbacks'], ['ps5_trap_user_fault'])
            self.assertEqual(case['witnesses'],
                             ['clone_private_vector', 'fault_sibling',
                              'callback_reentry'])
            index = records[case['id']]['runnable_index']
            call = f'ps5_iface_{FAMILY}({index}u,td,uap)'
            body.extend([f'init_fixture(backing,sizeof(backing),{index}u);',
                         f'setup_signal({index}u);'])
            body.extend(staged_hook_calls(call, 'PASS'))
            body.extend(['assert(at64(sig_vector,'
                         'PS5_BINDING_HELPERS_SYSENTVEC_USER_PAGEFAULT_CALLBACK_FIELD_OFFSET)==0);',
                         'assert((uintptr_t)ps5_trap_callback_owner()=='
                         'at64(sig_vector,IFACE_CLONE_OWNER_OFFSET));',
                         f'init_fixture(backing,sizeof(backing),{index}u);',
                         f'setup_signal({index}u);corrupt={n}u;'])
            body.extend(staged_hook_calls(call, 'FAIL'))
            body.extend(['corrupt=0;',
                         'assert(at64(sig_vector,'
                         'PS5_BINDING_HELPERS_SYSENTVEC_USER_PAGEFAULT_CALLBACK_FIELD_OFFSET)==0);',
                         'assert((uintptr_t)ps5_trap_callback_owner()=='
                         'at64(sig_vector,IFACE_CLONE_OWNER_OFFSET));'])
        first = records[cases[0]['id']]['runnable_index']
        body.extend([f'init_fixture(backing,sizeof(backing),{first}u);',
                     f'setup_signal({first}u);',
                     'put64(proc,PS5_BINDING_KABI_OFFSET_PROC_P_SYSENT_FIELD_OFFSET,'
                     'uap[3]+PS5_BINDING_HELPERS_SYSENTVEC_STOCK_734_DATA_OFFSET);',
                     f'expect(ps5_iface_{FAMILY}({first}u,td,uap),IFACE_STATUS_FAIL);',
                     f'init_fixture(backing,sizeof(backing),{first}u);',
                     f'setup_signal({first}u);',
                     f'assert(ps5_iface_{FAMILY}({first}u,td,uap)=='
                     'IFACE_WORD(IFACE_STATUS_CALLBACK_ARMED,'
                     'IFACE_CALLBACK_STAGE_ARM,0));',
                     'sig_exchange.stage=IFACE_CALLBACK_STAGE_TRIGGER;',
                     f'assert(ps5_iface_{FAMILY}({first}u,td,uap)=='
                     'IFACE_WORD(IFACE_STATUS_CALLBACK_ARMED,'
                     'IFACE_CALLBACK_STAGE_TRIGGER,0));',
                     'sig_exchange.stage=IFACE_CALLBACK_STAGE_FINISH;',
                     f'{{uint64_t result=ps5_iface_{FAMILY}({first}u,td,uap);',
                     'assert(((result>>32)&0xff)==IFACE_STATUS_CALLBACK_TIMEOUT);',
                     'assert(((result>>16)&0xffff)==2);}',
                     'assert(at64(sig_vector,'
                     'PS5_BINDING_HELPERS_SYSENTVEC_USER_PAGEFAULT_CALLBACK_FIELD_OFFSET)=='
                     '(uintptr_t)ps5_trap_user_fault);',
                     'assert((uintptr_t)ps5_trap_callback_owner()=='
                     'at64(sig_vector,IFACE_CLONE_OWNER_OFFSET));',
                     f'init_fixture(backing,sizeof(backing),{first}u);',
                     f'setup_signal({first}u);suppress_signal=1;',
                     f'assert(ps5_iface_{FAMILY}({first}u,td,uap)=='
                     'IFACE_WORD(IFACE_STATUS_CALLBACK_ARMED,'
                     'IFACE_CALLBACK_STAGE_ARM,0));',
                     'sig_exchange.stage=IFACE_CALLBACK_STAGE_TRIGGER;',
                     f'{{uint64_t result=ps5_iface_{FAMILY}({first}u,td,uap);',
                     'assert(((result>>32)&0xff)==IFACE_STATUS_CALLBACK_TIMEOUT);',
                     'assert(((result>>16)&0xffff)==1);}',
                     'assert(at64(sig_vector,'
                     'PS5_BINDING_HELPERS_SYSENTVEC_USER_PAGEFAULT_CALLBACK_FIELD_OFFSET)=='
                     '(uintptr_t)ps5_trap_user_fault);',
                     'assert((uintptr_t)ps5_trap_callback_owner()=='
                     'at64(sig_vector,IFACE_CLONE_OWNER_OFFSET));'])
        compile_family(FAMILY, '\n'.join(body),
                       stubs=SIGNAL_STUBS, extra_sections=SIGNAL_SECTIONS)

if __name__ == '__main__':
    unittest.main()
