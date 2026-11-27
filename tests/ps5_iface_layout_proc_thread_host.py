#!/usr/bin/env python3
"""Run actual read-only proc family C bodies over offline host-owned resources."""
import unittest
from ps5_iface_function_proc_thread_host import (
    binding_records, check_manifest, compile_family, family_document, ni_body)

FAMILY = 'layout_proc_thread'
CORRUPT = {
    'p_mtx': 'put32(proc,312,0);',
    'p_ucred': 'put64(proc,64,(uintptr_t)other);',
    'p_sigacts': 'put64(proc,168,0);',
    'p_threads': 'put64(proc,16,0);',
    'p_numthreads': 'put32(proc,2880,2);',
    'p_vmspace': 'put64(proc,512,(uintptr_t)other);',
    'p_flag': 'put32(proc,176,0x204);',
    'p_sysent': 'put64(proc,2560,0);',
    'td_kstack': 'put64(td,1136,0);',
    'td_kstack_pages': 'put32(td,1144,0);',
    'td_pcb': 'put64(td,1016,0);',
    'td_retval': 'put64(td,1032,1);',
    'td_ucred': 'put64(td,320,(uintptr_t)other);',
    'pc_cpuid': 'put32(pcpu,52,3);',
    'td_oncpu': 'put32(td,1316,3);',
    'pcb_fsbase': 'put64((void *)at64(td,1016),64,0);',
    'pcb_gsbase': 'put64((void *)at64(td,1016),72,0);',
    'pcb_onfault': 'put64((void *)at64(td,1016),264,1);',
    'td_lock': 'put64(td,0,0);',
    'td_pflags': 'put32(td,236,0x200000);',
    'td_state': 'put32(td,1024,2);',
    'td_sigmask': 'put32(td,956,0);',
    'td_tid': 'put32(td,156,4243);',
}


class ProcLayoutFamilyTest(unittest.TestCase):
    def test_exact_coverage_and_forbidden_rejection(self):
        check_manifest(self, FAMILY)

    def test_fork_layout_cases_wait_for_private_vector_lifetime(self):
        cases = family_document(FAMILY)['cases']
        fork_fields = [c for c in cases if c['id'].startswith('kabi.offset.fork_req.')]
        copied_fields = [c for c in cases if c['id'] in {
            'kabi.offset.thread.td_startcopy', 'kabi.offset.thread.td_endcopy',
            'kabi.offset.thread.td_startzero', 'kabi.offset.thread.td_endzero'}]
        self.assertEqual((len(fork_fields), len(copied_fields)), (4, 4))
        for case in fork_fields + copied_fields:
            self.assertEqual(case['execution'], 'NOT_IMPLEMENTED')
            self.assertEqual(case['runtime_owner'], 'CHILD')
            self.assertEqual(case['reason'], 'private-vector fork lifetime unproven')
            self.assertEqual(case['kernel_callbacks'], [])
            self.assertNotIn('required_callback', case)


    def test_live_success_each_bad_resource_and_ni(self):
        records = binding_records()
        body = []
        live = [c for c in family_document(FAMILY)['cases'] if c['execution'] == 'live_object']
        self.assertEqual(len(live), 23)
        body.append('alignas(8) struct iface_runtime_witness_v1 witness;')
        body.append('alignas(8) struct iface_runtime_extra_v1 extra;')
        body.append('alignas(4096) unsigned char private_vector[0x220];')
        for case in live:
            index = records[case['id']]['runnable_index']
            corrupt = CORRUPT[case['id'].rsplit('.', 1)[1]]
            call = f'ps5_iface_{FAMILY}({index}u,td,uap)'
            if case['id'].endswith(('.pcb_fsbase', '.pcb_gsbase')):
                is_fs = case['id'].endswith('.pcb_fsbase')
                name = 'fsbase' if is_fs else 'gsbase'
                field = 64 if is_fs else 72
                value = '0x12344000' if is_fs else '0xabcdef00'
                body.extend([f'init_fixture(backing,sizeof(backing),{index});',
                             'memset(&witness,0,sizeof(witness));',
                             'memset(&extra,0,sizeof(extra));',
                             'witness.magic=IFACE_WITNESS_MAGIC;',
                             'witness.version=IFACE_WITNESS_VERSION;',
                             'witness.size=sizeof(witness);',
                             f'witness.index={index};',
                             f'witness.flags=IFACE_WITNESS_{name.upper()};',
                             'witness.reserved=(uintptr_t)&extra;',
                             'extra.magic=IFACE_EXTRA_MAGIC;',
                             'extra.version=IFACE_EXTRA_VERSION;',
                             'extra.size=sizeof(extra);',
                             f'extra.index={index};',
                             f'extra.user_{name}={value}u;',
                             f'put64((void *)at64(td,1016),{field},{value}u);',
                             'uap[5]=(uintptr_t)&witness;',
                             f'expect({call},IFACE_STATUS_PASS);',
                             corrupt, f'expect({call},IFACE_STATUS_FAIL);',
                             f'put64((void *)at64(td,1016),{field},{value}u);',
                             f'extra.user_{name}^=1u;',
                             f'expect({call},IFACE_STATUS_FAIL);',
                             f'extra.user_{name}^=1u;',
                             'witness.flags=0;',
                             f'expect({call},IFACE_STATUS_FAIL);'])
            elif case['id'].endswith('.p_sysent'):
                body.extend([f'init_fixture(backing,sizeof(backing),{index});',
                             'memset(&witness,0,sizeof(witness));',
                             'memset(&extra,0,sizeof(extra));',
                             'witness.magic=IFACE_WITNESS_MAGIC;',
                             'witness.version=IFACE_WITNESS_VERSION;',
                             'witness.size=sizeof(witness);',
                             f'witness.index={index};',
                             'witness.flags=IFACE_WITNESS_VECTOR;',
                             'witness.reserved=(uintptr_t)&extra;',
                             'extra.magic=IFACE_EXTRA_MAGIC;',
                             'extra.version=IFACE_EXTRA_VERSION;',
                             'extra.size=sizeof(extra);',
                             f'extra.index={index};',
                             'extra.clone_vector=(uintptr_t)private_vector;',
                             'uap[5]=(uintptr_t)&witness;',
                             'put64(proc,2560,(uintptr_t)private_vector);',
                             f'expect({call},IFACE_STATUS_PASS);',
                             corrupt, f'expect({call},IFACE_STATUS_FAIL);',
                             'put64(proc,2560,(uintptr_t)private_vector);',
                             'extra.magic=0;',
                             f'expect({call},IFACE_STATUS_FAIL);',
                             'extra.magic=IFACE_EXTRA_MAGIC;',
                             'extra.index++;',
                             f'expect({call},IFACE_STATUS_FAIL);',
                             f'extra.index={index};',
                             'witness.flags=0;',
                             f'expect({call},IFACE_STATUS_FAIL);'])
            elif case['id'].endswith('.td_sigmask'):
                body.extend([f'init_fixture(backing,sizeof(backing),{index});',
                             'memset(&witness,0,sizeof(witness));',
                             'witness.magic=IFACE_WITNESS_MAGIC;',
                             'witness.version=IFACE_WITNESS_VERSION;',
                             'witness.size=sizeof(witness);',
                             f'witness.index={index};',
                             'witness.flags=IFACE_WITNESS_SIGMASK;',
                             'witness.mask_installed[0]=0x4000;',
                             'witness.mask_installed[1]=0x20;',
                             'witness.mask_installed[2]=0x80000000u;',
                             'witness.mask_installed[3]=0x400;',
                             'put32(td,944,0x4000);put32(td,948,0x20);',
                             'put32(td,952,0x80000000u);put32(td,956,0x400);',
                             'uap[5]=(uintptr_t)&witness;',
                             f'expect({call},IFACE_STATUS_PASS);',
                             corrupt, f'expect({call},IFACE_STATUS_FAIL);',
                             'put32(td,956,0x400);witness.flags=0;',
                             f'expect({call},IFACE_STATUS_FAIL);',
                             'witness.flags=IFACE_WITNESS_SIGMASK;',
                             'witness.mask_installed[0]^=1;',
                             f'expect({call},IFACE_STATUS_FAIL);'])
            elif case['id'].endswith('.td_tid'):
                body.extend([f'init_fixture(backing,sizeof(backing),{index});',
                             'memset(&witness,0,sizeof(witness));',
                             'witness.magic=IFACE_WITNESS_MAGIC;',
                             'witness.version=IFACE_WITNESS_VERSION;',
                             'witness.size=sizeof(witness);',
                             f'witness.index={index};',
                             'witness.flags=IFACE_WITNESS_TID;',
                             'witness.user_tid=4242;put32(td,156,4242);',
                             'uap[5]=(uintptr_t)&witness;',
                             f'expect({call},IFACE_STATUS_PASS);',
                             corrupt, f'expect({call},IFACE_STATUS_FAIL);'])
                for mutation in ('witness.magic=0;', 'witness.index++;',
                                 'witness.flags=0;', 'witness.user_tid=0;',
                                 'witness.setup_error=1;', 'uap[5]=1;'):
                    body.extend(['put32(td,156,4242);',
                                 'witness.magic=IFACE_WITNESS_MAGIC;',
                                 f'witness.index={index};',
                                 'witness.flags=IFACE_WITNESS_TID;',
                                 'witness.user_tid=4242;',
                                 'witness.setup_error=0;',
                                 'uap[5]=(uintptr_t)&witness;',
                                 mutation, f'expect({call},IFACE_STATUS_FAIL);'])
            else:
                body.extend([f'init_fixture(backing,sizeof(backing),{index});',
                             f'expect({call},IFACE_STATUS_PASS);',
                             corrupt, f'expect({call},IFACE_STATUS_FAIL);'])
        # A cyclic or excessive list must fail and release the real fixture lock.
        index = records['kabi.offset.proc.p_threads']['runnable_index']
        for corrupt in ('put64(td,16,(uintptr_t)td);', 'put64(td,24,0);',
                        'put32(proc,2880,1025);'):
            body.extend([f'init_fixture(backing,sizeof(backing),{index});', corrupt,
                         f'expect(ps5_iface_{FAMILY}({index},td,uap),IFACE_STATUS_FAIL);'])
        index = records['kabi.offset.pcb.pcb_onfault']['runnable_index']
        body.extend([f'init_fixture(backing,sizeof(backing),{index});',
                     'put64(pcpu,32,(uintptr_t)other);',
                     f'expect(ps5_iface_{FAMILY}({index},td,uap),IFACE_STATUS_FAIL);'])
        # Wrong CPU offset: independent td_oncpu detects it after balanced leave.
        body.extend(['{struct iface_checks c={0,0};',
                     'ps5_proc_cpu(&c,td,56,1316,host_enter,host_leave);',
                     'assert(c.failed==1 && critical_balance==0);}',
                     ni_body(FAMILY)])
        compile_family(FAMILY, '\n'.join(body))


if __name__ == '__main__':
    unittest.main()
