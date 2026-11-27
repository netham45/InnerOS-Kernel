#!/usr/bin/env python3
"""Exercise live sigacts metadata checks and reject destroyed/unbound resources."""
import unittest
from ps5_iface_function_proc_thread_host import (
    binding_records, check_manifest, compile_family, family_document, ni_body)

FAMILY = 'layout_signal'
SIGNAL_SECTIONS = {
    'sig_original': 0x102aea50, 'sig_alloc': 0x10c04a50,
    'sig_copyout': 0x1028e420, 'sig_pause': 0x10c026a0,
}
SIGNAL_STUBS = r'''
static alignas(4096) unsigned char sig_vector[0x220];
static alignas(64) unsigned char sig_table[64], ksi[112];
static alignas(64) unsigned char sig_stock_vector[0x228] __attribute__((unused));
static alignas(64) unsigned char sibling_td[0x800];
static struct iface_runtime_witness_v1 sig_witness;
static struct iface_runtime_callback_v2 sig_exchange;
static unsigned sent, original_called, corrupt, suppress_signal, trap_mode;
__attribute__((section(".ps5_sig_original"),noinline,used))
static void sig_original(uintptr_t catcher, void *info, void *mask) {
    (void)catcher;(void)mask;assert(info==ksi);++original_called;
}
__attribute__((section(".ps5_sig_alloc"),noinline,used))
static void *sig_alloc(size_t length,struct malloc_type *type,int flags) {
    assert(type==(struct malloc_type *)(uintptr_t)
        (uap[3]+PS5_BINDING_HELPERS_M_TEMP_DATA_OFFSET));
    assert(length<=256 && flags==0x101);
    void *p=calloc(1,length);assert(p);return p;
}
__attribute__((noinline))
static void sig_trigger(void) {
    if (trap_mode) {
        uintptr_t frame=at64(td,PS5_BINDING_KABI_OFFSET_THREAD_TD_FRAME_FIELD_OFFSET);
        memcpy(sibling_td,td,sizeof(sibling_td));
        put64((void *)frame,128,corrupt==1 ? 0x44440008 : 0x44440000);
        put64((void *)frame,80,corrupt==2 ? 0x1122334455667799ULL :
            0x1122334455667788ULL);
        put32((void *)frame,120,corrupt==3 ? 11 : 12);
        put64(pcpu,0,(uintptr_t)sibling_td);
        assert(((int (*)(void *))(uintptr_t)at64(sig_vector,
            PS5_BINDING_HELPERS_SYSENTVEC_USER_PAGEFAULT_CALLBACK_FIELD_OFFSET))
            (sibling_td)==1);
        put64(pcpu,0,(uintptr_t)td);
    } else {
        memset(ksi,0,sizeof(ksi));
        put32(ksi,16,corrupt==3 ? 12 : 11);
        put32(ksi,24,corrupt==2 ? 2 : 1);
        put32(ksi,56,corrupt==4 ? 13 : 12);
        put64(ksi,40,corrupt==1 ? 0x44440008 : 0x44440000);
        ((void (*)(uintptr_t,void *,void *))(uintptr_t)
            at64(sig_vector,PS5_BINDING_HELPERS_SYSENTVEC_SENDSIG_CALLBACK_FIELD_OFFSET))
            (0,ksi,NULL);
    }
    sig_exchange.signal_number=11;sig_exchange.si_code=1;
    sig_exchange.fault_address=0x44440000;
    /* 10.60: the SDK ucontext slot named mc_trapno holds the kernel tf_r11 (low 32 bits), mc_r11 holds something else; trapno cases expect the constant T_PAGEFLT (12) */
    sig_exchange.trapno=(int32_t)0x55667788;sig_exchange.user_r11=0x1122334455667788ULL;
    sig_exchange.caught=1;++sent;
}
__attribute__((noinline))
static int sig_copyout_impl(const void *src,void *dst,size_t len) {
    if (dst==(void *)&sig_exchange && len==sizeof(sig_exchange)) {
        memcpy(dst,src,len);
        return 0;
    }
    assert(dst==(void *)&sig_exchange.armed && len==sizeof(uint32_t));
    memcpy(dst,src,len);
    if (!suppress_signal) sig_trigger();
    return 0;
}
__attribute__((section(".ps5_sig_copyout"),noinline,used))
static int sig_copyout(const void *src,void *dst,size_t len) {
    return sig_copyout_impl(src,dst,len);
}
__attribute__((section(".ps5_sig_pause"),noinline,used))
static int sig_pause(const char *name,int64_t ticks,int64_t slack,int flags) {
    (void)name;(void)ticks;(void)slack;(void)flags;return 0;
}
static void setup_signal(unsigned index) {
    memset(sig_vector,0,sizeof(sig_vector));
    memset(&sig_witness,0,sizeof(sig_witness));
    memset(&sig_exchange,0,sizeof(sig_exchange));
    sig_witness.magic=IFACE_WITNESS_MAGIC;
    sig_witness.version=IFACE_WITNESS_VERSION;
    sig_witness.size=sizeof(sig_witness);sig_witness.index=index;
    sig_witness.flags=IFACE_WITNESS_CLONE|IFACE_WITNESS_FAULT_SIBLING|
                      IFACE_WITNESS_REENTER;
    sig_witness.reserved=(uintptr_t)&sig_exchange;
    sig_exchange.magic=IFACE_CALLBACK_MAGIC;
    sig_exchange.version=IFACE_CALLBACK_VERSION;
    sig_exchange.size=sizeof(sig_exchange);sig_exchange.index=index;
    sig_exchange.stage=IFACE_CALLBACK_STAGE_ARM;
    sig_exchange.clone_vector=(uintptr_t)sig_vector;
    sig_exchange.clone_table=(uintptr_t)sig_table;
    sig_exchange.vector_bytes=IFACE_CLONE_EXTENSION_OFFSET+
                              sizeof(struct iface_clone_extension_v1);
    sig_exchange.table_bytes=sizeof(sig_table);
    uap[5]=(uintptr_t)&sig_witness;
    put64(proc,PS5_BINDING_KABI_OFFSET_PROC_P_SYSENT_FIELD_OFFSET,
        (uintptr_t)sig_vector);
    put64(sig_vector,PS5_BINDING_HELPERS_SYSENTVEC_SENDSIG_CALLBACK_FIELD_OFFSET,
        (uintptr_t)sig_original);
    put64(sig_vector,IFACE_CLONE_EXTENSION_OFFSET,IFACE_CLONE_EXTENSION_MAGIC);
    put64(sig_vector,IFACE_CLONE_SENDSIG_ORIGINAL_OFFSET,
        (uintptr_t)sig_original);
}
'''


def staged_hook_calls(call, final_status):
    return [
        f'assert({call}==IFACE_WORD(IFACE_STATUS_CALLBACK_ARMED,'
        'IFACE_CALLBACK_STAGE_ARM,0));',
        'assert(sig_exchange.kernel_state==at64(sig_vector,IFACE_CLONE_OWNER_OFFSET));',
        'sig_exchange.stage=IFACE_CALLBACK_STAGE_TRIGGER;',
        f'assert({call}==IFACE_WORD(IFACE_STATUS_CALLBACK_ARMED,'
        'IFACE_CALLBACK_STAGE_TRIGGER,0));',
        'assert(at64(sig_vector,IFACE_CLONE_ACTIVE_OFFSET)==0);',
        'sig_exchange.reserved=IFACE_CALLBACK_TRIGGER_JOINED;',
        'sig_exchange.stage=IFACE_CALLBACK_STAGE_FINISH;',
        f'expect({call},IFACE_STATUS_{final_status});',
        'assert(sig_exchange.kernel_state==0);',
        'assert(at64(sig_vector,IFACE_CLONE_ACTIVE_OFFSET)==0);',
    ]

class SignalLayoutFamilyTest(unittest.TestCase):
    def test_exact_coverage_and_forbidden_rejection(self):
        check_manifest(self, FAMILY)

    def test_live_mutex_bad_resource_pid_and_ni(self):
        index = binding_records()['kabi.offset.sigacts.ps_mtx']['runnable_index']
        call = f'ps5_iface_{FAMILY}({index}u,td,uap)'
        body = []
        for corrupt in ('put32(acts,3248,0);', 'put64(acts,3264,6);',
                        'put64(proc,168,0);', 'uap[4]++;'):
            body.extend([f'init_fixture(backing,sizeof(backing),{index});',
                         f'expect({call},IFACE_STATUS_PASS);', corrupt,
                         f'expect({call},IFACE_STATUS_FAIL);'])
        body.append(ni_body(FAMILY))
        compile_family(FAMILY, '\n'.join(body))


    def test_late_observer_preserves_native_signal_without_owner(self):
        index = binding_records()['kabi.offset.ksiginfo.ksi_addr']['runnable_index']
        body = [
            f'init_fixture(backing,sizeof(backing),{index}u);',
            f'setup_signal({index}u);',
            'unsigned old=original_called;',
            'put64(sig_vector,IFACE_CLONE_OWNER_OFFSET,0);',
            'ps5_signal_sendsig(0,ksi,NULL);',
            'assert(original_called==old+1 && '
            'at64(sig_vector,IFACE_CLONE_ACTIVE_OFFSET)==0);',
            'put64(sig_vector,IFACE_CLONE_EXTENSION_OFFSET,0);',
            'ps5_signal_sendsig(0,ksi,NULL);',
            'assert(original_called==old+2 && '
            'at64(sig_vector,IFACE_CLONE_ACTIVE_OFFSET)==0);',
            'put64(sig_stock_vector+8,'
            'PS5_BINDING_HELPERS_SYSENTVEC_SENDSIG_CALLBACK_FIELD_OFFSET,'
            '(uintptr_t)sig_original);',
            'put64(proc,PS5_BINDING_KABI_OFFSET_PROC_P_SYSENT_FIELD_OFFSET,'
            '(uintptr_t)(sig_stock_vector+8));',
            'ps5_signal_sendsig(0,ksi,NULL);',
            'assert(original_called==old+3);',
        ]
        compile_family(FAMILY, '\n'.join(body),
                       stubs=SIGNAL_STUBS, extra_sections=SIGNAL_SECTIONS)

    def test_real_sendsig_callback_oracle_and_private_vector_restore(self):
        records = binding_records()
        cases = [case for case in family_document(FAMILY)['cases']
                 if case.get('phase') == 'callback']
        if records['helpers.private_vector_callback_owner']['status'] != 'proven':
            self.assertEqual(cases, [])
            self.assertEqual(sum(c.get('reason', '').startswith(
                'helpers.private_vector_callback_owner is unproven')
                for c in family_document(FAMILY)['cases']), 4)
            return
        self.assertEqual(len(cases), 4)
        body = []
        for n, case in enumerate(cases, 1):
            self.assertEqual(case['kernel_callbacks'], ['ps5_signal_sendsig'])
            self.assertEqual(case['witnesses'],
                             ['clone_private_vector', 'fault_sibling',
                              'callback_reentry'])
            index = records[case['id']]['runnable_index']
            call = f'ps5_iface_{FAMILY}({index}u,td,uap)'
            body.extend([f'init_fixture(backing,sizeof(backing),{index}u);',
                         f'setup_signal({index}u);'])
            body.extend(staged_hook_calls(call, 'PASS'))
            body.extend(['assert(at64(sig_vector,'
                         'PS5_BINDING_HELPERS_SYSENTVEC_SENDSIG_CALLBACK_FIELD_OFFSET)=='
                         '(uintptr_t)sig_original);',
                         'assert((uintptr_t)ps5_signal_owner()=='
                         'at64(sig_vector,IFACE_CLONE_OWNER_OFFSET));',
                         'assert(sig_exchange.caught && sig_exchange.armed);',
                         f'init_fixture(backing,sizeof(backing),{index}u);',
                         f'setup_signal({index}u);corrupt={n}u;'])
            body.extend(staged_hook_calls(call, 'FAIL'))
            body.extend(['corrupt=0;',
                         'assert(at64(sig_vector,'
                         'PS5_BINDING_HELPERS_SYSENTVEC_SENDSIG_CALLBACK_FIELD_OFFSET)=='
                         '(uintptr_t)sig_original);',
                         'assert((uintptr_t)ps5_signal_owner()=='
                         'at64(sig_vector,IFACE_CLONE_OWNER_OFFSET));'])
        index = records[cases[0]['id']]['runnable_index']
        body.extend([f'init_fixture(backing,sizeof(backing),{index}u);',
                     f'setup_signal({index}u);',
                     'put64(proc,PS5_BINDING_KABI_OFFSET_PROC_P_SYSENT_FIELD_OFFSET,'
                     'uap[3]+PS5_BINDING_HELPERS_SYSENTVEC_STOCK_734_DATA_OFFSET);',
                     f'expect(ps5_iface_{FAMILY}({index}u,td,uap),IFACE_STATUS_FAIL);',
                     f'init_fixture(backing,sizeof(backing),{index}u);',
                     f'setup_signal({index}u);',
                     f'assert(ps5_iface_{FAMILY}({index}u,td,uap)=='
                     'IFACE_WORD(IFACE_STATUS_CALLBACK_ARMED,'
                     'IFACE_CALLBACK_STAGE_ARM,0));',
                     'sig_exchange.stage=IFACE_CALLBACK_STAGE_TRIGGER;',
                     f'assert(ps5_iface_{FAMILY}({index}u,td,uap)=='
                     'IFACE_WORD(IFACE_STATUS_CALLBACK_ARMED,'
                     'IFACE_CALLBACK_STAGE_TRIGGER,0));',
                     'sig_exchange.stage=IFACE_CALLBACK_STAGE_FINISH;',
                     f'{{uint64_t result=ps5_iface_{FAMILY}({index}u,td,uap);',
                     'assert(((result>>32)&0xff)==IFACE_STATUS_CALLBACK_TIMEOUT);',
                     'assert(((result>>16)&0xffff)==2);}',
                     'assert(at64(sig_vector,'
                     'PS5_BINDING_HELPERS_SYSENTVEC_SENDSIG_CALLBACK_FIELD_OFFSET)=='
                     '(uintptr_t)ps5_signal_sendsig);',
                     'assert((uintptr_t)ps5_signal_owner()=='
                     'at64(sig_vector,IFACE_CLONE_OWNER_OFFSET));',
                     f'init_fixture(backing,sizeof(backing),{index}u);',
                     f'setup_signal({index}u);suppress_signal=1;',
                     f'assert(ps5_iface_{FAMILY}({index}u,td,uap)=='
                     'IFACE_WORD(IFACE_STATUS_CALLBACK_ARMED,'
                     'IFACE_CALLBACK_STAGE_ARM,0));',
                     'sig_exchange.stage=IFACE_CALLBACK_STAGE_TRIGGER;',
                     f'{{uint64_t result=ps5_iface_{FAMILY}({index}u,td,uap);',
                     'assert(((result>>32)&0xff)==IFACE_STATUS_CALLBACK_TIMEOUT);',
                     'assert(((result>>16)&0xffff)==1);}',
                     'assert((uintptr_t)ps5_signal_owner()=='
                     'at64(sig_vector,IFACE_CLONE_OWNER_OFFSET));',
                     'assert(at64(sig_vector,'
                     'PS5_BINDING_HELPERS_SYSENTVEC_SENDSIG_CALLBACK_FIELD_OFFSET)=='
                     '(uintptr_t)ps5_signal_sendsig);'])
        compile_family(FAMILY, '\n'.join(body),
                       stubs=SIGNAL_STUBS, extra_sections=SIGNAL_SECTIONS)

if __name__ == '__main__':
    unittest.main()
