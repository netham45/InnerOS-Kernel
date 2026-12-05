#!/usr/bin/env python3
"""Host-only function_sync contract and real C adapter tests; no PS5 execution."""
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
FAMILY = 'function_sync'
C_SOURCE = '#include <assert.h>\n#include <stddef.h>\n#include <stdint.h>\n#define IFACE_MAGIC 0x4946410000000000ULL\n#define IFACE_STATUS_PASS 1u\n#define IFACE_STATUS_FAIL 2u\n#define IFACE_STATUS_NOT_IMPLEMENTED 3u\n#define IFACE_STATUS_CALLBACK_TIMEOUT 4u\n#define IFACE_WORD(s,c,f) (IFACE_MAGIC | ((uint64_t)(s)<<32) | ((uint64_t)(c)<<16) | (f))\nstruct iface_checks { unsigned count, failed; };\nstatic void iface_observe(void *td, uint64_t value) __attribute__((unused)); static void iface_observe(void *td, uint64_t value) { (void)td; (void)value; } static int iface_check(struct iface_checks *c, int valid, const char *why) {\n    (void)why; ++c->count; c->failed += !valid; return valid;\n}\nstatic uint64_t result_from_checks(struct iface_checks c) {\n    return IFACE_WORD(c.failed ? IFACE_STATUS_FAIL : IFACE_STATUS_PASS,c.count,c.failed);\n}\nstatic int kernel_object(uintptr_t value) {return value && !(value&7);}\n#include "kmod/lkl_ifacetest/iface_shared_cases.h"\nstatic void passed(uint64_t r) { assert(((r>>32)&0xffu)==IFACE_STATUS_PASS && (r & 0xffffu)==0 && ((r>>16)&0xffffu)>0); }\nstatic void failed(uint64_t r) { assert(((r>>32)&0xffu)==IFACE_STATUS_FAIL && (r & 0xffffu)>0 && ((r>>16)&0xffffu)>0); }\n\n#include "ps5/iface/families/function_sync.h"\nstatic _Alignas(8) uint64_t owner_storage;\nstatic uintptr_t owner;\nstatic unsigned live, destroyed, lock_calls, unlock_calls, sx_xunlock_calls, sx_sunlock_calls, sleep_calls;\nstatic uint32_t nesting, spin_nesting;\nstatic unsigned leave_calls;\nstatic int64_t sleep_now;\nstatic int sleep_mode;\nstatic struct ps5_sync_lock *from_word(volatile uintptr_t *w) {\n    return (struct ps5_sync_lock *)((uint8_t *)(uintptr_t)w-0x18);\n}\nstatic void mi(volatile uintptr_t *w,const char *n,const char *t,int flags) {\n    struct ps5_sync_lock *m=from_word(w); (void)t; assert(flags==0 || flags==1);\n    m->name=n; m->flags=0x10000; *w=4; ++live;\n}\nstatic void ml(volatile uintptr_t *w,int flags,const char *f,int line) {\n    (void)flags; (void)f; (void)line; assert(*w==4); *w=owner; ++lock_calls;\n}\nstatic void mu(volatile uintptr_t *w,int flags,const char *f,int line) {\n    (void)flags; (void)f; (void)line; assert(*w==owner); *w=4; ++unlock_calls;\n}\nstatic void md(volatile uintptr_t *w) {\n    assert(*w==4); from_word(w)->flags=0; *w=6; --live; ++destroyed;\n}\nstatic void bad_m(volatile uintptr_t *w,int o,const char *f,int l) {\n    (void)w;(void)o;(void)f;(void)l;\n}\nstatic void bad_mi(volatile uintptr_t *w,const char *n,const char *t,int o) {\n    (void)n;(void)t;(void)o; *w=0; /* plausible native11 cookie at wrong binding */\n}\nstatic void si(struct sx *p,const char *n,int o) {\n    struct ps5_sync_lock *s=(void *)p; assert(o==0);\n    s->name=n; s->flags=0x10000; s->word=1; ++live;\n}\nstatic int xl(struct sx *p,int o,const char *f,int l) {\n    struct ps5_sync_lock *s=(void *)p; (void)o;(void)f;(void)l;\n    assert(s->word==1); s->word=owner; return 0;\n}\nstatic void xu(struct sx *p,const char *f,int l) {\n    struct ps5_sync_lock *s=(void *)p; (void)f;(void)l;\n    assert(s->word==owner); s->word=1; ++sx_xunlock_calls;\n}\nstatic int sl(struct sx *p,int o,const char *f,int l) {\n    struct ps5_sync_lock *s=(void *)p; (void)o;(void)f;(void)l;\n    assert(s->word==1); s->word=0x11; return 0;\n}\nstatic void su(struct sx *p,const char *f,int l) {\n    struct ps5_sync_lock *s=(void *)p; (void)f;(void)l;\n    assert(s->word==0x11); s->word=1; ++sx_sunlock_calls;\n}\nstatic void sd(struct sx *p) {\n    struct ps5_sync_lock *s=(void *)p; assert(s->word==1);\n    s->word=6; --live; ++destroyed;\n}\nstatic int bad_sl(struct sx *p,int o,const char *f,int l) {\n    (void)p;(void)o;(void)f;(void)l; return 1;\n}\nstatic void bad_su(struct sx *p,const char *f,int l) { (void)p;(void)f;(void)l; }\nstatic int bad_shared(struct sx *p,int o,const char *f,int l) {\n    int error=sl(p,o,f,l); ((struct ps5_sync_lock *)p)->word=0x21; return error;\n}\nstatic void release_bad_shared(struct sx *p,const char *f,int l) {\n    struct ps5_sync_lock *s=(void *)p; (void)f;(void)l;\n    assert(s->word==0x21); s->word=1; ++sx_sunlock_calls;\n}\nstatic void enter(void) { ++nesting; }\nstatic void leave(void) { assert(nesting>0); --nesting; ++leave_calls; }\nstatic void bad_critical(void) {}\n\nstatic void spl(volatile uintptr_t *w,int o,const char *f,int l) {\n    ml(w,o,f,l); ++nesting; ++spin_nesting;\n}\nstatic void spu(volatile uintptr_t *w,int o,const char *f,int l) {\n    mu(w,o,f,l); assert(nesting && spin_nesting); --nesting; --spin_nesting;\n}\nstatic int sleep_clock(struct thread *td,int id,struct timespec *out) {\n    struct ps5_sync_sample *s=(void *)out;(void)td; assert(id==4);\n    s->tv_sec=20; s->tv_nsec=sleep_now; return 0;\n}\nstatic int sleep_timeout(const void *channel,struct lock_object *p,int pri,\n    const char *name,int64_t interval,int64_t precision,int flags) {\n    struct ps5_sync_lock *m=(void *)p;\n    assert(channel && name && pri==90 && interval==4294967 && !precision && flags==0x100);\n    assert(m->word==owner); ++sleep_calls;\n    /* Host stand-in for genuine release/timeout/reacquire, never console proof. */\n    m->word=4; m->word=owner;\n    if (sleep_mode!=1) sleep_now+=sleep_mode==3 ? 101000000 : 1000000;\n    return sleep_mode==2 ? 0 : 35;\n}\n\nstatic struct ps5_sync_wake_owner wake_pool[3];\nstatic unsigned wake_allocated, wake_calls, wake_drains, wake_pauses;\nstatic int wake_mode;\nstatic struct ps5_sync_wake_owner *wake_target;\nstatic void (*wake_fn)(void *);\nstatic void *wake_arg;\nstatic void *wake_alloc(size_t n,struct malloc_type *t,int flags) {\n    assert(n==sizeof(wake_pool[0]) && (uintptr_t)t==0x1000 && flags==0x102);\n    assert(wake_allocated<3); return &wake_pool[wake_allocated++];\n}\nstatic void wake_init_lock(struct callout *c,struct lock_object *l,int flags) {\n    wake_target=(void *)((uint8_t *)c - offsetof(struct ps5_sync_wake_owner,timer));\n    assert((void *)l==(void *)&wake_target->mutex && flags==0);\n    wake_target->timer.iflags=0;\n}\nstatic int wake_reset(struct callout *c,int64_t sbt,int64_t prec,\n    void (*fn)(void *),void *arg,int cpu,int flags) {\n    assert((void *)c==(void *)&wake_target->timer && sbt>0 && sbt<=42949672 &&\n           !prec && fn && arg && cpu==-1 && !flags);\n    wake_fn=fn; wake_arg=arg; wake_target->timer.iflags=4; return 0;\n}\nstatic int wake_stop(struct callout *c,int flags,void (*drain)(void *)) {\n    assert((void *)c==(void *)&wake_target->timer && !drain);\n    if (flags) {assert(flags==1);++wake_drains;}\n    wake_target->timer.iflags&=~4; return 1;\n}\nstatic void wake_call(const void *chan) {\n    assert(chan==(const void *)&wake_target->ready);++wake_calls;\n}\nstatic int wake_sleep(const void *chan,struct lock_object *lock,int pri,\n    const char *name,int64_t sbt,int64_t prec,int flags) {\n    assert(chan==(const void *)&wake_target->ready &&\n           (void *)lock==(void *)&wake_target->mutex && pri==90 &&\n           name && sbt==429496729 && !prec && !flags);\n    assert(wake_target->mutex.word==owner); wake_target->mutex.word=4;\n    if (wake_mode!=1) {\n        wake_target->mutex.word=owner;wake_target->timer.flags=2;\n        wake_fn(wake_arg);\n        wake_target->timer.flags=wake_mode==2 ? 2 : 0;\n        wake_target->mutex.word=4;wake_target->timer.iflags&=~4;\n    }\n    wake_target->mutex.word=owner; return wake_mode==1 ? 35 : 0;\n}\nstatic int wake_pause(const char *name,int64_t sbt,int64_t prec,int flags) {\n    assert(name && sbt==4294967 && !prec && flags==0x100);\n    ++wake_pauses;return 35;\n}\nstatic _Alignas(8) uint8_t fake_worker[0x500];\nstatic struct ps5_sync_lock worker_lock;\nstatic unsigned worker_releases, wrong_worker_owner;\nstatic void worker_lock_call(void *td,int opts,const char *file,int line) {\n    (void)opts;(void)file;(void)line; assert(td==fake_worker && worker_lock.word==4);\n    worker_lock.word=(uintptr_t)td+(wrong_worker_owner?8:0);\n    ++*(uint32_t *)(void *)(fake_worker+PS5_BINDING_INLINE_STRUCT_THREAD_TD_CRITNEST_FIELD_OFFSET);\n}\nstatic void worker_unlock_call(volatile uintptr_t *word,int opts,const char *file,int line) {\n    (void)opts;(void)file;(void)line; assert(word==&worker_lock.word);\n    worker_lock.word=4;\n    --*(uint32_t *)(void *)(fake_worker+PS5_BINDING_INLINE_STRUCT_THREAD_TD_CRITNEST_FIELD_OFFSET);\n    ++worker_releases;\n}\nint main(void) {\n    struct ps5_sync_mutex_ops m={mi,ml,mu,md,mu};\n    struct ps5_sync_sx_ops s={si,xl,xu,sl,su,sd,xu,su};\n    (void)&ps5_iface_function_vm; (void)&ps5_iface_function_proc_thread;\n    owner=(uintptr_t)&owner_storage;\n    passed(ps5_sync_mutex_case(&m,owner,0)); assert(!live && destroyed==1);\n    unsigned releases=unlock_calls;\n    failed(ps5_sync_mutex_case(&m,owner+8,0));\n    assert(unlock_calls==releases+1 && !live);\n    m.lock=ml; m.unlock=bad_m; failed(ps5_sync_mutex_case(&m,owner,0)); assert(!live);\n    m.init=bad_mi; failed(ps5_sync_mutex_case(&m,owner,0)); assert(!live);\n\n    m.init=mi; m.lock=spl; m.unlock=spu; m.cleanup_unlock=spu;\n    passed(ps5_sync_spin_case(&m,owner,&nesting,&spin_nesting)); assert(!live && !nesting && !spin_nesting);\n    m.unlock=bad_m;\n    failed(ps5_sync_spin_case(&m,owner,&nesting,&spin_nesting)); assert(!live && !nesting && !spin_nesting);\n    m.lock=spl; m.unlock=spu;\n    releases=unlock_calls;\n    failed(ps5_sync_spin_case(&m,owner+8,&nesting,&spin_nesting));\n    assert(unlock_calls==releases+1 && !live && !nesting && !spin_nesting);\n    m.lock=ml; m.unlock=mu; m.cleanup_unlock=mu;\n    passed(ps5_sync_sleep_case(&m,sleep_timeout,sleep_clock,(void *)owner)); assert(!live);\n    releases=unlock_calls; unsigned sleeps=sleep_calls;\n    failed(ps5_sync_sleep_case(&m,sleep_timeout,sleep_clock,(void *)(owner+8)));\n    assert(unlock_calls==releases+1 && sleep_calls==sleeps && !live);\n    sleep_mode=1; failed(ps5_sync_sleep_case(&m,sleep_timeout,sleep_clock,(void *)owner)); assert(!live);\n    sleep_mode=2; failed(ps5_sync_sleep_case(&m,sleep_timeout,sleep_clock,(void *)owner)); assert(!live);\n    sleep_mode=3; failed(ps5_sync_sleep_case(&m,sleep_timeout,sleep_clock,(void *)owner)); assert(!live);\n\n    passed(ps5_sync_sx_case(&s,owner)); assert(!live);\n    releases=sx_xunlock_calls; failed(ps5_sync_sx_case(&s,owner+8));\n    assert(sx_xunlock_calls==releases+1 && !live);\n    s.slock=bad_shared; s.sunlock=release_bad_shared; s.cleanup_sunlock=release_bad_shared;\n    releases=sx_sunlock_calls; failed(ps5_sync_sx_case(&s,owner));\n    assert(sx_sunlock_calls==releases+1 && !live);\n    s.slock=sl; s.sunlock=su; s.cleanup_sunlock=su;\n    s.xlock=bad_sl; failed(ps5_sync_sx_case(&s,owner)); assert(!live);\n    s.xlock=xl; s.xunlock=bad_su; failed(ps5_sync_sx_case(&s,owner)); assert(!live);\n    s.xunlock=xu; s.slock=bad_sl; failed(ps5_sync_sx_case(&s,owner)); assert(!live);\n    s.slock=sl; s.sunlock=bad_su; failed(ps5_sync_sx_case(&s,owner)); assert(!live);\n    passed(ps5_sync_critical_case(enter,leave,leave,&nesting)); assert(!nesting);\n    uint32_t wrong_observation=0; releases=leave_calls;\n    failed(ps5_sync_critical_case(enter,leave,leave,&wrong_observation));\n    assert(leave_calls==releases+1 && !nesting);\n    failed(ps5_sync_critical_case(enter,bad_critical,leave,&nesting)); assert(!nesting);\n    nesting=UINT32_MAX;\n    failed(ps5_sync_critical_case(enter,leave,leave,&nesting)); assert(nesting==UINT32_MAX);\n    /* Generated per-ID assertions below exercise production dispatch rejection,\n     * including every NI and every executing ID\'s invalid context gate. */\n    struct ps5_sync_wake_ops w={m,wake_init_lock,wake_reset,wake_stop,wake_sleep,wake_call,wake_pause,wake_alloc,(struct malloc_type *)(uintptr_t)0x1000};\n    wake_mode=0;passed(ps5_sync_wake_case(&w,owner,4294967));\n    assert(wake_allocated==1 && wake_calls==1 && wake_drains==1 && live==1);\n    wake_fn(wake_arg); /* Already-fetched late callback: owner and mutex remain live. */\n    assert(ps5_iface_callback_count(&wake_pool[0].completion)==2 && wake_calls==2 && live==1);\n    wake_mode=1;uint64_t timed=ps5_sync_wake_case(&w,owner,4294967);\n    assert(((timed>>32)&0xffu)==IFACE_STATUS_CALLBACK_TIMEOUT && ((timed>>16)&0xffffu)==1);\n    assert(wake_allocated==2 && live==2);\n    wake_mode=2;timed=ps5_sync_wake_case(&w,owner,4294967); /* fired, ACTIVE left set, drains idle: ordinary FAIL, no quarantine */\n    assert(((timed>>32)&0xffu)==IFACE_STATUS_FAIL);\n    assert(wake_allocated==3 && live==3 && wake_pauses==16);\n    worker_lock.word=4;\n    *(uintptr_t *)(void *)(fake_worker+PS5_BINDING_KABI_OFFSET_THREAD_TD_LOCK_FIELD_OFFSET)=(uintptr_t)&worker_lock;\n    struct ps5_sync_thread_result worker_result={0};\n    struct ps5_sync_thread_argument worker_arg={worker_lock_call,worker_unlock_call,&worker_result};\n    ps5_sync_thread_lock_body(&worker_arg,fake_worker);\n    assert(worker_result.observed==7 && worker_releases==1 && worker_lock.word==4);\n    wrong_worker_owner=1;ps5_sync_thread_lock_body(&worker_arg,fake_worker);\n    assert(worker_result.observed==5 && worker_releases==2 && worker_lock.word==4);\n__DISPATCH_ASSERTIONS__\n    return 0;\n}\n'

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
                if case.get('phase') == 'callback':
                    self.assertGreater(case.get('callback_rank', 0), 0)
                    self.assertGreater(case.get('callback_timeout_ms', 0), 0)
                    self.assertTrue(case.get('kernel_callbacks'))
                else:
                    self.assertEqual(case.get('kernel_callbacks'), [])
                self.assertEqual(case.get('runtime_owner'),
                                 'THREAD' if case['id'] in
                                 ('kimports.thread_lock_flags_', 'loader.thread_lock_flags_')
                                 else 'SELF')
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
            proc = json.loads((ROOT / 'ps5/iface/cases/function_proc_thread.json').read_text())
            for case in vm['cases'] + proc['cases']:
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
            documents.extend((vm, proc))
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
