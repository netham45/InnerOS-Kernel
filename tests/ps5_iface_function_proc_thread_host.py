#!/usr/bin/env python3
"""Offline family coverage and C-fixture checks; never a PS5 execution claim."""
import copy
import json
import re
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest
from ps5_iface_fw_fixture import golden_preamble

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'tools/lkl-ifacetest'))
from ps5_catalog import _family_cases

FAMILIES = ('function_proc_thread', 'layout_proc_thread', 'layout_trapframe', 'layout_signal')
SPLIT = ROOT / 'tests/fixtures/ps5-family-split-1.json'
# The host maps relocated text below the canonical-user boundary; retain the
# production witness loader and adapt only its text-range check for host ELF.
WITNESS_LOADER = ((ROOT / 'ps5/iface_module.c').read_text().split(
    '#ifdef PS5_HAS_WITNESS_CASES\n', 1)[1].split('\n#endif', 1)[0]
    .replace('(uap[1] >> 48) != 0xffff', '(uap[1] >> 48) != 0')
    .replace('(extra->clone_vector >> 48) == 0xffff',
             '(extra->clone_vector >> 48) == 0'))
CALLBACK_LOADER = ((ROOT / 'ps5/iface_module.c').read_text().split(
    '#ifdef PS5_HAS_CALLBACK_WITNESS_CASES\n', 1)[1].split('\n#endif', 1)[0]
    .replace('(exchange->clone_vector >> 48) == 0xffff',
             '(exchange->clone_vector >> 48) == 0')
    .replace('(exchange->clone_table >> 48) == 0xffff',
             '(exchange->clone_table >> 48) == 0'))


def family_document(family):
    return json.loads((ROOT / 'ps5/iface/cases' / (family + '.json')).read_text())


def binding_records():
    ledger = json.loads((ROOT / 'ps5/iface/ps5_bindings.json').read_text())
    records = {record['id']: record for record in ledger['records']}
    records.update({f'helpers.{name}': dict(record, id=f'helpers.{name}',
                                              runnable_index=None)
                    for name, record in ledger['helpers'].items()})
    return records

def supporting_macro(ident, proof):
    stem = re.sub(r'[^A-Za-z0-9]+', '_', ident).strip('_').upper()
    if proof.get('address') and proof.get('address_space') == 'text':
        return f'PS5_BINDING_{stem}_TEXT_OFFSET', int(proof['address'], 0)
    if proof.get('address') and proof.get('address_space') == 'data':
        return f'PS5_BINDING_{stem}_DATA_OFFSET', int(proof['address'], 0)
    if isinstance(proof.get('offset'), int):
        return f'PS5_BINDING_{stem}_FIELD_OFFSET', proof['offset']
    if isinstance(proof.get('value'), int):
        return f'PS5_BINDING_{stem}_VALUE', proof['value']
    raise ValueError(f'supporting binding has no typed value: {ident}')


def check_manifest(test, family):
    document = family_document(family)
    records = binding_records()
    expected = json.loads(SPLIT.read_text())['families'][family]['ids']
    test.assertEqual([case['id'] for case in document['cases']], expected)
    for case in document['cases']:
        proof = records[case['id']]
        test.assertEqual(case['kind'], proof['kind'])
        test.assertEqual(case['binding_status'], proof['status'])
        for key in ('address', 'address_space', 'function', 'prototype', 'offset', 'value'):
            if proof.get(key) is not None:
                test.assertEqual(case['binding'][key], proof[key])
        if case['execution'] == 'NOT_IMPLEMENTED':
            test.assertTrue(case['reason'])
            if case['reason'] == 'CFI callback (O9)':
                test.assertTrue(case['required_callback'])
        elif case.get('phase') == 'callback':
            test.assertTrue(case['kernel_callbacks'])
            test.assertGreater(case['callback_rank'], 0)
            test.assertGreater(case['callback_timeout_ms'], 0)
            test.assertFalse(proof.get('exec_forbidden', False))
        else:
            test.assertEqual(case['kernel_callbacks'], [])
            test.assertFalse(proof.get('exec_forbidden', False))
        for ident in case.get('supporting_bindings', []):
            test.assertIn(ident, records)
            test.assertEqual(records[ident]['status'], 'proven', ident)
    emitted = set()
    for case in document['cases']:
        if case['execution'] not in ('call', 'live_object'):
            continue
        for ident in case.get('supporting_bindings', []):
            emitted.add(supporting_macro(ident, records[ident])[0])
    header = (ROOT / 'ps5/iface/families' / (family + '.h')).read_text()
    if family == 'layout_signal' and (
            records['helpers.private_vector_callback_owner']['status'] != 'proven'):
        # Production preprocessor excludes both proof-gated callback blocks;
        # their macros must not be attributed to executing sigacts metadata.
        header = re.sub(
            r'#if defined\(PS5_BINDING_HELPERS_PRIVATE_VECTOR_CALLBACK_OWNER_FIELD_OFFSET\)'
            r'.*?#endif[^\n]*', '', header, flags=re.S)
    used = set(re.findall(r'\bPS5_BINDING_[A-Z0-9_]+\b', header))
    test.assertFalse(used - emitted, f'family uses unbound typed macros: {used - emitted}')
    with tempfile.TemporaryDirectory() as directory:
        path = Path(directory) / (family + '.json')
        path.write_text(json.dumps(document))
        selected = _family_cases(Path(directory), records, list(records))
        test.assertEqual(set(selected), set(expected))
        # Production validator, not a test-local substitute, rejects forbidden calls.
        candidate = copy.deepcopy(document)
        case = next((c for c in candidate['cases'] if c['execution'] == 'live_object'),
                    candidate['cases'][1])
        case.update(execution='live_object', macro='PS5_CASE_FORBIDDEN_HOST', kernel_callbacks=[])
        records = copy.deepcopy(records)
        records[case['id']]['exec_forbidden'] = True
        path.write_text(json.dumps(candidate))
        with test.assertRaisesRegex(ValueError, 'execution-forbidden'):
            _family_cases(Path(directory), records, list(records))


C_FIXTURE = r'''
#define _GNU_SOURCE 1
#include <assert.h>
#include <stdalign.h>
#include <stdint.h>
#include <stdio.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/syscall.h>
#include <asm/prctl.h>
#define IFACE_STATUS_PASS 1u
#define IFACE_STATUS_FAIL 2u
#define IFACE_STATUS_NOT_IMPLEMENTED 3u
#define IFACE_STATUS_CALLBACK_TIMEOUT 4u
#define IFACE_WORD(s,c,f) (UINT64_C(0x4946410000000000) | ((uint64_t)(s)<<32) | ((uint64_t)(c)<<16) | (f))
struct iface_checks { unsigned count, failed; };
static void iface_observe(void *td, uint64_t value) __attribute__((unused)); static void iface_observe(void *td, uint64_t value) { (void)td; (void)value; } static int iface_check(struct iface_checks *c, int valid, const char *message) {
    if (!valid) fprintf(stderr, "failed check: %s\n", message);
    ++c->count; c->failed += !valid; return valid;
}
static uint64_t result_from_checks(struct iface_checks c) {
    return IFACE_WORD(c.failed ? IFACE_STATUS_FAIL : IFACE_STATUS_PASS,c.count,c.failed);
}
static int kernel_object(uintptr_t p) { return p >= 0x10000 && !(p & 7) && !(p >> 47); }
#include "kmod/lkl_ifacetest/iface_shared_cases.h"
#include "ps5/iface/runtime_witness.h"
#include "ps5/iface/runtime/clone_extension.h"
#define PS5_WITNESS_COPYIN_TEXT_OFFSET 0x28e4d0u
#define PS5_WITNESS_COPYOUT_TEXT_OFFSET 0x28e420u
@WITNESS_LOADER@
@CALLBACK_LOADER@
@DEFINES@
#include "ps5/iface/families/@FAMILY@.h"
struct proc;
struct vmspace;
static alignas(64) unsigned char td[0x800], proc[0x1000], acts[0xd00];
static alignas(64) unsigned char cred[64], other[64], mutex[32], pcpu[64], vm[64];
static uint64_t uap[6];
static int critical_balance, mutex_balance, vm_references;
static struct vmspace *vm_return;
static void put64(void *p, unsigned o, uint64_t v) { memcpy((unsigned char *)p+o,&v,8); }
static void put32(void *p, unsigned o, uint32_t v) { memcpy((unsigned char *)p+o,&v,4); }
static uintptr_t at64(void *p,unsigned o) { uintptr_t v; memcpy(&v,(unsigned char *)p+o,8); return v; }
__attribute__((section(".ps5_enter"),noinline,used))
static void host_enter(void) { ++critical_balance; }
__attribute__((section(".ps5_leave"),noinline,used))
static void host_leave(void) { --critical_balance; }
__attribute__((section(".ps5_lock"),noinline,used))
static void host_lock(volatile uintptr_t *word,int opts,const char *file,int line) {
    (void)opts;(void)file;(void)line; assert(*word==4); *word=(uintptr_t)td; ++mutex_balance;
}
__attribute__((section(".ps5_unlock"),noinline,used))
static void host_unlock(volatile uintptr_t *word,int opts,const char *file,int line) {
    (void)opts;(void)file;(void)line; assert(*word==(uintptr_t)td); *word=4; --mutex_balance;
}
__attribute__((section(".ps5_vm_acquire"),noinline,used))
static struct vmspace *host_vm_acquire(struct proc *p) {
    assert((uintptr_t)p==(uintptr_t)proc); ++vm_references; return vm_return;
}
__attribute__((section(".ps5_vm_free"),noinline,used))
static void host_vm_free(struct vmspace *p) { assert(p==vm_return); --vm_references; }
__attribute__((section(".ps5_copyin"),noinline,used))
static int host_copyin(const void *src, void *dst, size_t length) {
    if (!src || (length != sizeof(struct iface_runtime_witness_v1) &&
                 length != sizeof(struct iface_runtime_callback_v2) &&
                 length != sizeof(struct iface_runtime_extra_v1))) return 14;
    memcpy(dst, src, length);
    return 0;
}
static void init_mutex(void *p) { put64(p,0,(uintptr_t)cred+1);put32(p,8,0x10000);put64(p,24,4); }
static void init_fixture(void *backing,size_t length,unsigned index) {
    uintptr_t stack=((uintptr_t)backing-0x8000)&~(uintptr_t)0x3fff;
    uintptr_t high=((uintptr_t)backing+length+0x3fff)&~(uintptr_t)0x3fff;
    uintptr_t pcb=((uintptr_t)backing+length-0x600)&~(uintptr_t)63;
    uintptr_t frame=pcb-0x110;
    memset(td,0,sizeof(td));memset(proc,0,sizeof(proc));memset(acts,0,sizeof(acts));
    memset((void *)frame,0,0x110);memset((void *)pcb,0,0x1c0);
    memset(pcpu,0,sizeof(pcpu)); memset(uap,0,sizeof(uap));
    uap[0]=2;uap[1]=0x10000000;uap[2]=index;uap[3]=0xffff800001000000ULL;
    uap[4]=4242;uap[5]=0x12345678;
    put64(td,8,(uintptr_t)proc);put32(proc,188,4242);
    put64(td,0,(uintptr_t)mutex);init_mutex(mutex);
    put64(td,16,0);put64(td,24,(uintptr_t)proc+16);
    put64(proc,16,(uintptr_t)td);put64(proc,24,(uintptr_t)td+16);put32(proc,2880,1);
    put64(proc,64,(uintptr_t)cred);put64(td,320,(uintptr_t)cred);
    put64(proc,168,(uintptr_t)acts);init_mutex(acts+3240);init_mutex(proc+304);
    put64(td,1136,stack);put32(td,1144,(uint32_t)((high-stack)>>14));
    put64(td,1016,pcb);put64(td,1120,frame);put32(td,1024,4);
    put64(td,1032,0);put64(td,1040,index);
    put64(pcpu,0,(uintptr_t)td);put64(pcpu,32,pcb);put32(pcpu,52,2);put32(td,1316,2);
    vm_return=(struct vmspace *)vm;put64(proc,512,(uintptr_t)vm);
    put64((void *)frame,24,uap[3]);put64((void *)frame,48,504);
    put64((void *)frame,56,uap[5]^0x11111);put64((void *)frame,64,uap[5]^0x22222);
    put64((void *)frame,88,uap[5]^0x33333);put64((void *)frame,96,uap[5]^0x44444);
    put64((void *)frame,104,uap[5]^0x55555);put64((void *)frame,112,uap[5]^0x66666);
    put32((void *)frame,136,1);put64((void *)frame,224,2);put64((void *)frame,232,0x400000);
    put64((void *)frame,240,0x43);put64((void *)frame,248,0x202);
    put64((void *)frame,256,0x70000000);put64((void *)frame,264,0x3b);
    assert(critical_balance==0 && mutex_balance==0 && vm_references==0);
}
static void expect(uint64_t word,unsigned status) {
    if (((word>>32)&0xff)!=status)
        fprintf(stderr,"case %llu status %u, expected %u, checks %u, failed %u\n",
            (unsigned long long)uap[2],(unsigned)((word>>32)&0xff),status,
            (unsigned)((word>>16)&0xffff),(unsigned)(word&0xffff));
    assert(((word>>32)&0xff)==status);
    assert((word&0xffff)==(status==IFACE_STATUS_PASS ? 0 : 1));
    if(status==IFACE_STATUS_PASS) assert(((word>>16)&0xffff)>0);
    assert(critical_balance==0 && mutex_balance==0 && vm_references==0);
}
@STUBS@
int main(void) {
    alignas(16384) unsigned char backing[131072];
    uintptr_t saved_gs=0;
    (void)backing; (void)other;
    assert((uintptr_t)host_enter==0x106bd160 && (uintptr_t)host_leave==0x106bd180);
    assert((uintptr_t)host_lock==0x104eec40 && (uintptr_t)host_unlock==0x104ef1d0);
    assert((uintptr_t)host_vm_acquire==0x103133c0 && (uintptr_t)host_vm_free==0x10313180);
    assert((uintptr_t)host_copyin==0x1028e4d0);
    assert(syscall(SYS_arch_prctl,ARCH_GET_GS,&saved_gs)==0);
    assert(syscall(SYS_arch_prctl,ARCH_SET_GS,pcpu)==0);
    @BODY@
    assert(syscall(SYS_arch_prctl,ARCH_SET_GS,saved_gs)==0);
    return 0;
}
'''


def compile_family(family, body, offset_overrides=None, *, stubs='', extra_sections=None):
    definitions = []
    records = binding_records()
    for name in FAMILIES:
        for case in family_document(name)['cases']:
            if 'macro' not in case:
                continue
            record = records[case['id']]
            definitions.append(f"#define {case['macro']}_INDEX {record['runnable_index']}u")
            if record.get('offset') is not None:
                offset = (offset_overrides or {}).get(case['id'], record['offset'])
                definitions.append(f"#define {case['macro']}_FIELD_OFFSET {offset}u")
            for ident in case.get('supporting_bindings', []):
                macro, value = supporting_macro(ident, records[ident])
                definitions.append(f"#define {macro} {value}u")
    definitions = list(dict.fromkeys(definitions))
    source = (golden_preamble() + C_FIXTURE.replace('@DEFINES@', '\n'.join(definitions))
              .replace('@WITNESS_LOADER@', WITNESS_LOADER)
              .replace('@CALLBACK_LOADER@', CALLBACK_LOADER)
              .replace('@FAMILY@', family).replace('@BODY@', body)
              .replace('@STUBS@', stubs))
    sections = {'enter': 0x106bd160, 'leave': 0x106bd180, 'lock': 0x104eec40,
                'unlock': 0x104ef1d0, 'vm_acquire': 0x103133c0,
                'vm_free': 0x10313180, 'copyin': 0x1028e4d0}
    sections.update(extra_sections or {})
    with tempfile.TemporaryDirectory(prefix='ps5-proc-host-') as directory:
        path = Path(directory)
        (path / 'fixture.c').write_text(source)
        command = ['cc', '-std=c11', '-O2', '-Wall', '-Wextra', '-Werror',
                   '-Wno-unused-function', '-fno-omit-frame-pointer', '-no-pie',
                   '-I', str(ROOT), str(path / 'fixture.c'), '-o', str(path / 'fixture')]
        command.extend(f'-Wl,--section-start=.ps5_{name}=0x{address:x}'
                       for name, address in sections.items())
        compiled = subprocess.run(command, capture_output=True, text=True)
        if compiled.returncode:
            raise AssertionError(f'family C compile failed ({compiled.returncode}):\\n{compiled.stderr}')
        exercised = subprocess.run([str(path / 'fixture')], capture_output=True, text=True)
        if exercised.returncode:
            raise AssertionError(f'family C fixture failed ({exercised.returncode}):\\n{exercised.stderr}')


def ni_body(family):
    records = binding_records()
    return '\n'.join(
        f"expect(ps5_iface_{family}({records[c['id']]['runnable_index']}u,td,uap),IFACE_STATUS_NOT_IMPLEMENTED);"
        for c in family_document(family)['cases'] if c['execution'] == 'NOT_IMPLEMENTED')


CALLBACK_SECTIONS = {
    'cb_alloc': 0x10c04a50, 'cb_pause': 0x10c026a0,
    'cb_register': 0x10759080, 'cb_find': 0x10759630,
    'cb_deregister': 0x107593d0, 'cb_kthread': 0x1092b300,
    'cb_kproc': 0x1092ae20, 'cb_kproc_add': 0x1092bb00,
    'cb_kexit': 0x1092b5b0, 'cb_pexit': 0x1092b0c0,
    'cb_copy': 0x10a509e0, 'cb_copy_thread': 0x10a50c70,
    'cb_tlock': 0x104efaf0,
    'cb_sched': 0x106d17c0, 'cb_tunlock': 0x104ef760,
}
CALLBACK_STUBS = r'''
#include <setjmp.h>
static alignas(64) unsigned char worker_td[0x800], worker_proc[0x1000], worker_lock[64];
static alignas(16384) unsigned char worker_stack[16384];
static jmp_buf worker_escape;
static void (*worker_callback)(void *);
static void *worker_arg, *allocated_state;
static void (*thread_dtor)(void *, void *), (*process_dtor)(void *, void *);
static void *thread_dtor_arg, *process_dtor_arg;
static unsigned allocations, drained, scheduled, copied, wrong_owner, suppress_dtor;
static unsigned invalid_child;
__attribute__((section(".ps5_cb_alloc"),noinline,used))
static void *cb_alloc(size_t size, struct malloc_type *type, int flags) {
    assert(type==(struct malloc_type *)(uintptr_t)
        (uap[3]+PS5_BINDING_HELPERS_M_TEMP_DATA_OFFSET));
    assert(size<=256 && flags==0x101);
    allocated_state=calloc(1,size); assert(allocated_state);
    ++allocations; return allocated_state;
}
__attribute__((section(".ps5_cb_register"),noinline,used))
static void *cb_register(void *list,const char *name,void *handler,
                         const void *metadata,void *arg,int priority) {
    (void)list;assert(name==metadata && priority==10000);
    if (name==(const char *)(uintptr_t)(uap[3]+
        PS5_BINDING_HELPERS_THREAD_DTOR_NAME_DATA_OFFSET)) {
        thread_dtor=(void (*)(void *,void *))handler;thread_dtor_arg=arg;
        return (void *)1;
    }
    assert(name==(const char *)(uintptr_t)(uap[3]+
        PS5_BINDING_HELPERS_PROCESS_DTOR_NAME_DATA_OFFSET));
    process_dtor=(void (*)(void *,void *))handler;process_dtor_arg=arg;
    return (void *)2;
}
__attribute__((section(".ps5_cb_find"),noinline,used))
static void *cb_find(const char *name) {
    assert(name==(const char *)(uintptr_t)(uap[3]+
        PS5_BINDING_HELPERS_THREAD_DTOR_NAME_DATA_OFFSET) ||
           name==(const char *)(uintptr_t)(uap[3]+
        PS5_BINDING_HELPERS_PROCESS_DTOR_NAME_DATA_OFFSET));
    return (void *)3;
}
__attribute__((section(".ps5_cb_deregister"),noinline,used))
static void cb_deregister(void *list,void *tag) {
    assert(list==(void *)3);
    if(tag==(void *)1) {assert(thread_dtor);thread_dtor=NULL;}
    else {assert(tag==(void *)2 && process_dtor);process_dtor=NULL;}
    ++drained;
}
static void init_worker(void *proc_owner) {
    memset(worker_td,0,sizeof(worker_td));memset(worker_proc,0,sizeof(worker_proc));
    memset(worker_lock,0,sizeof(worker_lock));
    put64(worker_td,0,(uintptr_t)worker_lock);
    put64(worker_td,PS5_BINDING_KABI_OFFSET_THREAD_TD_PROC_FIELD_OFFSET,
          (uintptr_t)proc_owner);
    put64(worker_td,PS5_BINDING_KABI_OFFSET_THREAD_TD_KSTACK_FIELD_OFFSET,
          (uintptr_t)worker_stack);
    put32(worker_td,PS5_BINDING_KABI_OFFSET_THREAD_TD_KSTACK_PAGES_FIELD_OFFSET,1);
    put64(worker_td,PS5_BINDING_KABI_OFFSET_THREAD_TD_PCB_FIELD_OFFSET,
          (uintptr_t)(worker_stack+0x3e00));
    put64(worker_td,PS5_BINDING_KABI_OFFSET_THREAD_TD_FRAME_FIELD_OFFSET,
          (uintptr_t)(worker_stack+0x3b00));
    put64(worker_proc,PS5_BINDING_KABI_OFFSET_PROC_P_THREADS_FIELD_OFFSET,
          (uintptr_t)worker_td);
}
__attribute__((section(".ps5_cb_kthread"),noinline,used))
static int cb_kthread(void (*worker)(void *),void *arg,void *proc_owner,
                      void **thread,int flags,int pages,const char *name,...) {
    assert(!proc_owner && flags==0x20000 && pages==1 && name);
    init_worker((void *)(uintptr_t)(uap[3]+PS5_BINDING_SYMBOL_PROC0_DATA_OFFSET+
        (wrong_owner ? 8 : 0)));
    if (invalid_child)
        put64(worker_td,PS5_BINDING_KABI_OFFSET_THREAD_TD_PCB_FIELD_OFFSET,0);
    worker_callback=worker;worker_arg=arg;*thread=worker_td;return 0;
}
__attribute__((section(".ps5_cb_kproc"),noinline,used))
static int cb_kproc(void (*worker)(void *),void *arg,void **proc_owner,
                    int flags,int pages,const char *name,...) {
    assert(flags==0x20000 && pages==1 && name);
    init_worker(worker_proc);*proc_owner=worker_proc;
    worker_callback=worker;worker_arg=arg;return 0;
}
__attribute__((section(".ps5_cb_kproc_add"),noinline,used))
static int cb_kproc_add(void (*worker)(void *),void *arg,void **proc_owner,
                       void **thread,int flags,int pages,const char *procname,
                       const char *threadname,...) {
    assert(flags==0x20000 && pages==1 && procname && threadname);
    init_worker(worker_proc);*proc_owner=worker_proc;*thread=worker_td;
    worker_callback=worker;worker_arg=arg;return 0;
}
__attribute__((section(".ps5_cb_copy"),noinline,used))
static void cb_copy(void *thread,void (*worker)(void *),void *arg) {
    assert(thread==worker_td);worker_callback=worker;worker_arg=arg;
}
__attribute__((section(".ps5_cb_copy_thread"),noinline,used))
static void cb_copy_thread(void *child,void *source) {
    assert(child==worker_td && source==td && child!=source);
    ++copied;
}
__attribute__((section(".ps5_cb_tlock"),noinline,used))
static void cb_tlock(void *thread,int flags,const char *file,int line) {
    (void)flags;(void)file;(void)line;assert(thread==worker_td);
}
__attribute__((section(".ps5_cb_tunlock"),noinline,used))
static void cb_tunlock(volatile uintptr_t *lock,int flags,const char *file,int line) {
    (void)flags;(void)file;(void)line;
    assert((uintptr_t)lock==(uintptr_t)worker_lock+
        PS5_BINDING_KABI_OFFSET_MTX_MTX_LOCK_FIELD_OFFSET);
}
__attribute__((section(".ps5_cb_kexit"),noinline,used,noreturn))
static void cb_kexit(void) {
    if (!suppress_dtor && thread_dtor) thread_dtor(thread_dtor_arg,worker_td);
    if (!suppress_dtor && process_dtor) process_dtor(process_dtor_arg,worker_proc);
    longjmp(worker_escape,1);
}
__attribute__((section(".ps5_cb_pexit"),noinline,used,noreturn))
static void cb_pexit(int status) {assert(status==0);cb_kexit();}
__attribute__((section(".ps5_cb_sched"),noinline,used))
static void cb_sched(void *thread,int flags) {
    assert(thread==worker_td && flags==0 && worker_callback);++scheduled;
    if (!setjmp(worker_escape)) {
        put64(pcpu,0,(uintptr_t)worker_td);
        worker_callback(worker_arg);
        assert(!"native terminal returned");
    }
    put64(pcpu,0,(uintptr_t)td);
}
__attribute__((section(".ps5_cb_pause"),noinline,used))
static int cb_pause(const char *name,int64_t ticks,int64_t precision,int flags) {
    (void)name;(void)ticks;(void)precision;(void)flags;return 0;
}
'''

class ProcCallableFamilyTest(unittest.TestCase):
    def test_exact_coverage_and_forbidden_rejection(self):
        check_manifest(self, 'function_proc_thread')

    def test_exact_lifecycle_safety_gates(self):
        cases = family_document('function_proc_thread')['cases']
        self.assertEqual(len(cases), 41)
        callback = [case for case in cases if case.get('phase') == 'callback']
        self.assertEqual(len(callback), 14)
        self.assertEqual(sum(c['reason'].startswith('helpers.owned_sibling_detach_trigger ')
                             for c in cases if c['execution'] == 'NOT_IMPLEMENTED'), 1)
        self.assertEqual(sum(c['reason'] == 'private-vector fork lifetime unproven'
                             for c in cases if c['execution'] == 'NOT_IMPLEMENTED'), 12)
        prerequisites = {
            'helpers.owned_thread_allocation_unwind': 6,
            'helpers.owned_scheduler_fork_context': 2,
            'helpers.owned_thread_link_unwind': 2,
            'helpers.owned_single_exit_lifecycle': 2,
            'helpers.thread_exit_precursor': 2,
        }
        for name, count in prerequisites.items():
            self.assertEqual(sum(name in c.get('prerequisite_ids', [])
                                 for c in cases if c['execution'] == 'NOT_IMPLEMENTED'),
                             count)
        records = binding_records()
        for case in cases:
            if case['execution'] != 'NOT_IMPLEMENTED':
                self.assertIn('ps5_lifecycle_worker', case['kernel_callbacks'])
                self.assertIn('ps5_lifecycle_thread_dtor', case['kernel_callbacks'])
                self.assertIn('kimports.pause_sbt', case['supporting_bindings'])
                self.assertNotIn('helpers.free', case['supporting_bindings'])
            elif case['id'] == 'hook.sysentvec.sv_thread_detach':
                self.assertEqual(case['prerequisite_ids'],
                                 ['helpers.owned_sibling_detach_trigger'])
                self.assertNotIn('required_callback', case)
            elif case['reason'] == 'private-vector fork lifetime unproven':
                self.assertNotIn('required_callback', case)
                self.assertIn('child', case['setup'])
            else:
                for ident in case['prerequisite_ids']:
                    self.assertEqual(records[ident]['status'], 'unproven')
                    self.assertIn(ident, case['reason'])
        for name in ('fork1', 'exit1'):
            for prefix in ('kimports', 'loader'):
                case = next(c for c in cases if c['id'] == f'{prefix}.{name}')
                self.assertEqual(case['reason'], 'private-vector fork lifetime unproven')
        compile_family('function_proc_thread', ni_body('function_proc_thread'))

    def test_owned_callback_lifecycle_bad_owner_and_pinned_timeout(self):
        records = binding_records()
        callback = [case for case in family_document('function_proc_thread')['cases']
                    if case.get('phase') == 'callback']
        body = []
        drain_count = 0
        for case in callback:
            index = records[case['id']]['runnable_index']
            drain_count += 2 if 'kproc' in case['id'] else 1
            body.extend([f'init_fixture(backing,sizeof(backing),{index}u);',
                         f'expect(ps5_iface_function_proc_thread({index}u,td,uap),'
                         'IFACE_STATUS_PASS);',
                         'assert(allocated_state && '
                         '((struct ps5_proc_callback_case *)allocated_state)->'
                         'thread_reaped.fired==1);',
                         'assert(!thread_dtor && !process_dtor);'])
        body.append('assert(copied==2);')
        first = records['kimports.kthread_exit']['runnable_index']
        body.extend([f'assert(allocations=={len(callback)} && drained=={drain_count});',
                     'suppress_dtor=1;',
                     f'init_fixture(backing,sizeof(backing),{first}u);',
                     f'{{uint64_t result=ps5_iface_function_proc_thread({first}u,td,uap);',
                     'assert(((result>>32)&0xff)==IFACE_STATUS_CALLBACK_TIMEOUT);',
                     'assert(((result>>16)&0xffff)==3);}',
                     'assert(thread_dtor && allocated_state);'])
        compile_family('function_proc_thread', '\n'.join(body),
                       stubs=CALLBACK_STUBS, extra_sections=CALLBACK_SECTIONS)


    def test_mismatched_worker_owner_fail_stops_before_schedule(self):
        index = binding_records()['kimports.kthread_exit']['runnable_index']
        body = [f'init_fixture(backing,sizeof(backing),{index}u);',
                'wrong_owner=1;',
                f'{{uint64_t result=ps5_iface_function_proc_thread({index}u,td,uap);',
                'assert(((result>>32)&0xff)==IFACE_STATUS_CALLBACK_TIMEOUT);',
                'assert(((result>>16)&0xffff)==4);}',
                'assert(!scheduled && allocated_state && thread_dtor);']
        compile_family('function_proc_thread', '\n'.join(body),
                       stubs=CALLBACK_STUBS, extra_sections=CALLBACK_SECTIONS)

    def test_uninitialized_child_is_fail_stop_without_copy(self):
        index = binding_records()['kimports.cpu_copy_thread']['runnable_index']
        body = [f'init_fixture(backing,sizeof(backing),{index}u);',
                'invalid_child=1;',
                f'{{uint64_t result=ps5_iface_function_proc_thread({index}u,td,uap);',
                'assert(((result>>32)&0xff)==IFACE_STATUS_CALLBACK_TIMEOUT);',
                'assert(((result>>16)&0xffff)==4);}',
                'assert(!copied && !scheduled && allocated_state && thread_dtor);']
        compile_family('function_proc_thread', '\n'.join(body),
                       stubs=CALLBACK_STUBS, extra_sections=CALLBACK_SECTIONS)

if __name__ == '__main__':
    unittest.main()
