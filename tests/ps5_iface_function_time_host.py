#!/usr/bin/env python3
"""Host-only function_time contract and real C adapter tests; no PS5 execution."""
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
FAMILY = 'function_time'
C_SOURCE = '#include <assert.h>\n#include <stddef.h>\n#include <stdint.h>\n#define IFACE_MAGIC 0x4946410000000000ULL\n#define IFACE_STATUS_PASS 1u\n#define IFACE_STATUS_FAIL 2u\n#define IFACE_STATUS_NOT_IMPLEMENTED 3u\n#define IFACE_STATUS_CALLBACK_TIMEOUT 4u\n#define IFACE_WORD(s,c,f) (IFACE_MAGIC | ((uint64_t)(s)<<32) | ((uint64_t)(c)<<16) | (f))\nstruct iface_checks { unsigned count, failed; };\nstatic void iface_observe(void *td, uint64_t value) __attribute__((unused)); static void iface_observe(void *td, uint64_t value) { (void)td; (void)value; } static int iface_check(struct iface_checks *c, int valid, const char *why) {\n    (void)why; ++c->count; c->failed += !valid; return valid;\n}\nstatic uint64_t result_from_checks(struct iface_checks c) {\n    return IFACE_WORD(c.failed ? IFACE_STATUS_FAIL : IFACE_STATUS_PASS,c.count,c.failed);\n}\n#include "kmod/lkl_ifacetest/iface_shared_cases.h"\nstatic void passed(uint64_t r) { assert(((r>>32)&0xffu)==IFACE_STATUS_PASS && (r & 0xffffu)==0 && ((r>>16)&0xffffu)>0); }\nstatic void failed(uint64_t r) { assert(((r>>32)&0xffu)==IFACE_STATUS_FAIL && (r & 0xffffu)>0 && ((r>>16)&0xffffu)>0); }\n\n#include "ps5/iface/families/function_time.h"\nstatic int64_t counter;\nstatic int mode;\nstatic unsigned binary_calls, pause_calls;\nstatic struct ps5_time_callout *live_callback;\nstatic struct ps5_time_callback_owner callback_pool[8];\nstatic unsigned callback_allocated;\nstatic void *timer_alloc(size_t size,struct malloc_type *type,int flags) {\n    assert(size==sizeof(struct ps5_time_callback_owner) && (uintptr_t)type==0x1000 && flags==0x102);\n    assert(callback_allocated<8); return &callback_pool[callback_allocated++];\n}\nstatic unsigned callback_resets, callback_drains, callback_pauses;\nstatic int callback_mode;\nstatic void uptime(struct timespec *out) {\n    struct ps5_time_sample *s=(void *)out; s->tv_sec=mode==6 ? 57 : 50; s->tv_nsec=counter++;\n}\nstatic void wall(struct timespec *out) {\n    struct ps5_time_sample *s=(void *)out; s->tv_sec=1700000000;\n    s->tv_nsec=mode==2 ? 1000000000 : counter++;\n}\nstatic int clock_sample(struct thread *td,int id,struct timespec *out) {\n    struct ps5_time_sample *s=(void *)out; (void)td;\n    if (id==0x7fffffff) return mode==3 ? 0 : 22;\n    if (mode==4) return 22;\n    s->tv_sec=id==0 ? 1700000000 : 50;\n    if (mode==1 && id==4) s->tv_sec+=7; /* real PS5 resume-offset mismatch */\n    s->tv_nsec=counter++;\n    if (mode==5) s->tv_sec+=1; /* plausible bad independent realtime bracket */\n    return 0;\n}\n\nstatic void binary_time(struct bintime *out) {\n    struct ps5_time_binary *s=(void *)out; s->sec=mode==7 ? 0 : 50;\n    s->frac=(binary_calls++ & 1) ? (1ULL<<63) : 0;\n}\nstatic int pause_sample(const char *name,int64_t interval,int64_t precision,int flags) {\n    assert(name && interval>0 && !precision && (flags==0x100 || flags==0x800)); ++pause_calls;\n    if (mode!=8) counter+=mode==10 ? 101000000 : 1000000;\n    return mode==9 ? 0 : 35;\n}\n\nstatic void timer_init(struct callout *p,int mpsafe) {\n    assert(mpsafe==1); live_callback=(void *)p; live_callback->flags=0;\n    live_callback->iflags=callback_mode==4 ? 4 : 0;\n}\nstatic int timer_reset(struct callout *p,int64_t sbt,int64_t precision,\n    void (*fn)(void *),void *arg,int cpu,int flags) {\n    assert((void *)p==(void *)live_callback && fn && arg && cpu==-1 && !precision && !flags);\n    assert(sbt==4294967 || sbt==4294967296LL); ++callback_resets;\n    live_callback->arg=arg; live_callback->fn=fn; live_callback->iflags|=4;\n    return callback_mode==5 ? 1 : 0;\n}\nstatic int timer_stop(struct callout *p,int flags,void (*drain)(void *)) {\n    int pending; assert((void *)p==(void *)live_callback && !drain);\n    assert(flags==0 || flags==1); if (flags==1) ++callback_drains;\n    pending=!!(live_callback->iflags & 4); live_callback->iflags &= ~4;\n    return flags==0 && callback_mode==3 ? 0 : pending;\n}\nstatic int timer_pause(const char *name,int64_t sbt,int64_t precision,int flags) {\n    assert(name && sbt>0 && sbt<=42949672 && !precision && flags==0x100);\n    ++callback_pauses; counter+=1000000;\n    if (callback_mode!=1 && (live_callback->iflags & 4)) {\n        live_callback->iflags &= ~4; live_callback->fn(live_callback->arg);\n        if (callback_mode==2) live_callback->fn(live_callback->arg);\n        if (callback_mode==6) live_callback->flags |= 2;\n    }\n    return 35;\n}\n\nint main(void) {\n    struct ps5_time_ops ops={clock_sample,uptime,wall};\n    passed(ps5_time_clock_case(&ops,NULL));\n    passed(ps5_time_wall_case(&ops,NULL));\n    mode=1; failed(ps5_time_clock_case(&ops,NULL));\n    mode=2; failed(ps5_time_wall_case(&ops,NULL));\n    mode=3; failed(ps5_time_clock_case(&ops,NULL));\n    mode=4; failed(ps5_time_clock_case(&ops,NULL)); failed(ps5_time_wall_case(&ops,NULL));\n    mode=5; failed(ps5_time_wall_case(&ops,NULL));\n\n    mode=0; passed(ps5_time_uptime_case(&ops,binary_time));\n    mode=6; failed(ps5_time_uptime_case(&ops,binary_time));\n    mode=7; failed(ps5_time_uptime_case(&ops,binary_time));\n    mode=0; passed(ps5_time_pause_case(&ops,pause_sample,NULL,4294967,0x800));\n    passed(ps5_time_pause_case(&ops,pause_sample,NULL,4294967,0x100));\n    mode=8; failed(ps5_time_pause_case(&ops,pause_sample,NULL,4294967,0x800));\n    mode=9; failed(ps5_time_pause_case(&ops,pause_sample,NULL,4294967,0x800));\n    mode=10; failed(ps5_time_pause_case(&ops,pause_sample,NULL,4294967,0x800));\n    unsigned previous=pause_calls;\n    failed(ps5_time_pause_case(&ops,pause_sample,NULL,0,0x800));\n    failed(ps5_time_pause_case(&ops,pause_sample,NULL,429496730,0x800));\n    assert(previous==pause_calls);\n\n    struct ps5_time_callout_ops callbacks={timer_init,timer_reset,timer_stop,uptime,timer_pause,timer_alloc,(struct malloc_type *)(uintptr_t)0x1000};\n    callback_mode=0; passed(ps5_time_callout_case(&callbacks,4294967,NULL));\n    assert(callback_pauses && callback_resets==2 && callback_drains==2);\n    callback_pool[0].timer.fn(callback_pool[0].timer.arg); /* Already-fetched late callback. */\n    assert(ps5_iface_callback_count(&callback_pool[0].completion)==2);\n    callback_mode=1; uint64_t timed=ps5_time_callout_case(&callbacks,4294967,NULL);\n    assert(((timed>>32)&0xffu)==IFACE_STATUS_CALLBACK_TIMEOUT && ((timed>>16)&0xffffu)==1);\n    assert(callback_allocated==2);\n    callback_mode=2; failed(ps5_time_callout_case(&callbacks,4294967,NULL));\n    callback_mode=3; failed(ps5_time_callout_case(&callbacks,4294967,NULL));\n    callback_mode=4; failed(ps5_time_callout_case(&callbacks,4294967,NULL));\n    callback_mode=5; failed(ps5_time_callout_case(&callbacks,4294967,NULL));\n    callback_mode=6; failed(ps5_time_callout_case(&callbacks,4294967,NULL)); /* fired, left ACTIVE, drains idle: plain FAIL, no quarantine */\n    assert(callback_allocated==7);\n    unsigned previous_callbacks=callback_resets;\n    failed(ps5_time_callout_case(&callbacks,0,NULL));\n    assert(callback_resets==previous_callbacks);\n__DISPATCH_ASSERTIONS__\n    return 0;\n}\n'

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
                    self.assertEqual(case.get('kernel_callbacks'), ['ps5_time_callout_fire'])
                    self.assertEqual(case.get('callback_rank'), 10)
                    self.assertEqual(case.get('callback_timeout_ms'), 100)
                else:
                    self.assertEqual(case.get('kernel_callbacks'), [])
                self.assertEqual(case.get('runtime_owner'), 'SELF')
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
            for case in vm['cases']:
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
            documents.append(vm)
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
