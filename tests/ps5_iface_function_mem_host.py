#!/usr/bin/env python3
"""Offline function_mem contract checks; never connects to or claims a PS5 run."""
import copy
import importlib.util
import json
import re
from pathlib import Path
import subprocess
import tempfile
import unittest
from ps5_iface_fw_fixture import golden_preamble

ROOT = Path(__file__).resolve().parents[1]
FAMILY = 'function_mem'


class FamilyHostTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.document = json.loads((ROOT / f'ps5/iface/cases/{FAMILY}.json').read_text())
        table = json.loads((ROOT / 'ps5/iface/ps5_bindings.json').read_text())
        cls.records = {r['id']: r for r in table['records']}
        cls.records.update({'helpers.' + name: dict(record, id='helpers.' + name, runnable_index=None)
                            for name, record in table['helpers'].items()})
        cls.ids = json.loads((ROOT / 'tests/fixtures/ps5-family-split-1.json').read_text())['families'][FAMILY]['ids']
        spec = importlib.util.spec_from_file_location(
            'family_catalog', ROOT / 'tools/lkl-ifacetest/ps5_catalog.py')
        cls.catalog = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(cls.catalog)

    def declarations(self, document, records=None):
        with tempfile.TemporaryDirectory(prefix=f'ps5-{FAMILY}-manifest-') as tmp:
            (Path(tmp) / f'{FAMILY}.json').write_text(json.dumps(document))
            return self.catalog._family_cases(Path(tmp), records or self.records,
                                              list(self.records))

    def test_exact_assignment_and_ownership(self):
        cases = self.document['cases']
        self.assertEqual(self.document['family'], FAMILY)
        self.assertEqual(self.document['firmware'], '10.60')
        self.assertEqual([c['id'] for c in cases], self.ids)
        self.assertEqual(len({c['id'] for c in cases}), len(self.ids))
        declarations = self.declarations(self.document)
        for case in cases:
            record = self.records[case['id']]
            self.assertEqual(case['kind'], record['kind'])
            self.assertEqual(record['status'], 'proven')
            for key in ('address', 'address_space', 'function', 'prototype', 'offset', 'value'):
                if record.get(key) is not None:
                    self.assertEqual(case['binding'][key], record[key])
            for key in ('native_fixture', 'invariant', 'setup', 'cleanup'):
                self.assertTrue(case[key].strip())
            self.assertTrue((ROOT / case['native_fixture'].split(':', 1)[0]).is_file())
            if record.get('exec_forbidden'):
                self.assertEqual(case['execution'], 'NOT_IMPLEMENTED')
                self.assertEqual(declarations[case['id']]['kind'], 'family_forbidden')
                continue
            if case['execution'] == 'NOT_IMPLEMENTED':
                self.assertTrue(case['reason'].strip())
                self.assertTrue(case['prerequisite_ids'])
                for prerequisite in case['prerequisite_ids']:
                    self.assertEqual(self.records[prerequisite]['status'], 'unproven')
                    self.assertIn(prerequisite, case['reason'])
                self.assertIsNone(declarations[case['id']])
            else:
                self.assertIn(case['execution'], ('call', 'live_object'))
                self.assertIsNotNone(declarations[case['id']])
                if case['kernel_callbacks']:
                    self.assertEqual(case['phase'], 'callback')
                    self.assertEqual(case['callback_rank'], 60)
                    self.assertEqual(case['callback_timeout_ms'], 256)
                    self.assertEqual(case['kernel_callbacks'], ['ps5_mem_external_release'])
                    self.assertTrue(record.get('callback_phase'))
                else:
                    self.assertEqual(case['kernel_callbacks'], [])
                self.assertEqual(case['runtime_owner'], 'SELF')
                for support in case.get('supporting_bindings', []):
                    self.assertEqual(self.records[support]['status'], 'proven')

    def test_bad_binding_rejected(self):
        changed = copy.deepcopy(self.document)
        case = changed['cases'][0]
        key = 'address' if case['binding'].get('address') else 'offset'
        original = case['binding'][key]
        case['binding'][key] = hex(int(original, 16) + 16) if key == 'address' else original + 8
        with self.assertRaisesRegex(ValueError, 'differs from typed'):
            self.declarations(changed)

    def test_exec_forbidden_rejected(self):
        changed = copy.deepcopy(self.document)
        case = next((c for c in changed['cases'] if c['execution'] == 'call'), changed['cases'][0])
        case['execution'] = 'call' if case['binding'].get('address') else 'live_object'
        case['macro'] = 'PS5_CASE_HOST_FORBIDDEN_PROBE'
        records = copy.deepcopy(self.records)
        records[case['id']]['exec_forbidden'] = True
        with self.assertRaisesRegex(ValueError, 'execution-forbidden'):
            self.declarations(changed, records)

    def test_unproven_support_rejected(self):
        case = next(c for c in self.document['cases']
                    if c['execution'] in ('call', 'live_object') and c.get('supporting_bindings'))
        records = copy.deepcopy(self.records)
        records[case['supporting_bindings'][0]]['status'] = 'unproven'
        with self.assertRaisesRegex(ValueError, 'unproven or execution-forbidden supporting dependency'):
            self.declarations(self.document, records)

    def test_unphased_module_callback_rejected(self):
        changed = copy.deepcopy(self.document)
        case = next(c for c in changed['cases'] if c['kernel_callbacks'])
        case.pop('phase')
        with self.assertRaises(ValueError):
            self.declarations(changed)

    def test_callback_requires_typed_gate(self):
        changed = copy.deepcopy(self.records)
        changed['kimports.m_freem']['callback_phase'] = False
        with self.assertRaises(ValueError):
            self.declarations(self.document, changed)

    def test_family_c_body(self):
        source = r"""
#include <assert.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#define IFACE_STATUS_PASS 1u
#define IFACE_STATUS_FAIL 2u
#define IFACE_STATUS_NOT_IMPLEMENTED 3u
#define IFACE_STATUS_CALLBACK_TIMEOUT 4u
#define IFACE_WORD(s,c,f) (((uint64_t)(s)<<32)|((uint64_t)(c)<<16)|(f))
struct iface_checks { unsigned count, failed; };
static void iface_observe(void *td, uint64_t value) __attribute__((unused)); static void iface_observe(void *td, uint64_t value) { (void)td; (void)value; } static int iface_check(struct iface_checks *ctx, int valid, const char *message)
{
    (void)message;
    ++ctx->count;
    ctx->failed += !valid;
    return valid;
}
static uint64_t result_from_checks(struct iface_checks ctx)
{
    return IFACE_WORD(ctx.failed ? IFACE_STATUS_FAIL : IFACE_STATUS_PASS,
                      ctx.count, ctx.failed);
}
#include "kmod/lkl_ifacetest/iface_shared_cases.h"
__CASE_MACROS__
#include "ps5/iface/families/function_mem.h"

#include <sys/random.h>
static void host_random(void *buffer, unsigned int count, int reseed)
{
    (void)reseed;
    assert(getrandom(buffer, count, 0) == (long)count);
}
static void bad_constant(void *buffer, unsigned int count, int reseed)
{
    (void)reseed;
    memset(buffer, 0x5a, count);
}
static void bad_guard(void *buffer, unsigned int count, int reseed)
{
    host_random(buffer, count, reseed);
    ((uint8_t *)buffer)[-1] = 0;
}
static void host_zero(void *buffer, size_t count)
{
    memset(buffer, 0, count);
}
static void bad_zero(void *buffer, size_t count)
{
    memset(buffer, 0, count - 1);
}

static struct ucred *released_credential;
static unsigned credential_releases;
static void host_credential_release(struct ucred *held)
{
    released_credential = held;
    ++credential_releases;
}

static unsigned host_mbuf_mode, host_null_frees, host_pause_calls, host_ordinary_frees, host_inits;
static struct ps5_mem_mbuf *host_second;
static struct ps5_mem_mbuf_owner *host_pinned_owner;
static struct ps5_mem_mbuf_owner *host_pinned_owners[8];
static unsigned host_pinned_count, host_unpublished_frees;

static int host_pause(const char *name, int64_t duration, int64_t precision, int flags)
{
    (void)name; (void)duration; (void)precision; (void)flags;
    ++host_pause_calls;
    return 0;
}

static int host_external_init(void *buffer, uint32_t length, struct ps5_mem_mbuf *mbuf)
{
    uint8_t *raw = (uint8_t *)mbuf;
    ++host_inits;
    assert(buffer != NULL && length == PS5_BINDING_HELPERS_MBUF_EXT_SUPPORTED_SIZE_VALUE && length != 16);
    *(uint32_t *)(raw + PS5_BINDING_HELPERS_MBUF_M_FLAGS_FIELD_OFFSET) |=
        PS5_BINDING_HELPERS_MBUF_EXT_FLAG_VALUE;
    *(uint32_t *)(raw + PS5_BINDING_HELPERS_MBUF_EXT_TYPE_FLAGS_FIELD_OFFSET) = 0x101;
    *(uint32_t *)(raw + PS5_BINDING_HELPERS_MBUF_EXT_REFCNT_FIELD_OFFSET) =
        host_mbuf_mode == 8 ? 2 : 1;
    *(void **)(raw + PS5_BINDING_HELPERS_MBUF_M_DATA_FIELD_OFFSET) =
        host_mbuf_mode == 5 ? (uint8_t *)buffer + 1 : buffer;
    return host_mbuf_mode == 6 || (host_mbuf_mode == 7 && host_inits == 2);
}

static void host_mbuf_free(struct ps5_mem_mbuf *m)
{
    if (!m) {
        ++host_null_frees;
        return;
    }
    while (m) {
        uint8_t *raw = (uint8_t *)m;
        struct ps5_mem_mbuf *next =
            *(struct ps5_mem_mbuf **)(raw + PS5_BINDING_HELPERS_MBUF_NEXT_FIELD_OFFSET);
        void (*handler)(struct ps5_mem_mbuf *, void *, void *) =
            *(void (**)(struct ps5_mem_mbuf *, void *, void *))
            (raw + PS5_BINDING_HELPERS_MBUF_EXT_FREE_FIELD_OFFSET);
        void *arg1 = *(void **)(raw + PS5_BINDING_HELPERS_MBUF_EXT_ARG1_FIELD_OFFSET);
        void *arg2 = *(void **)(raw + PS5_BINDING_HELPERS_MBUF_EXT_ARG2_FIELD_OFFSET);
        uint32_t flags = *(uint32_t *)(raw + PS5_BINDING_HELPERS_MBUF_EXT_TYPE_FLAGS_FIELD_OFFSET);
        uint32_t mbuf_flags = *(uint32_t *)(raw + PS5_BINDING_HELPERS_MBUF_M_FLAGS_FIELD_OFFSET);
        if (!(mbuf_flags & PS5_BINDING_HELPERS_MBUF_EXT_FLAG_VALUE)) {
            assert(handler == NULL);
            ++host_ordinary_frees;
        } else {
            assert((flags & 0xff) == PS5_BINDING_HELPERS_MBUF_EXT_MOD_TYPE_VALUE);
            assert(*(uint32_t *)(raw + PS5_BINDING_HELPERS_MBUF_EXT_REFCNT_FIELD_OFFSET) == 1);
            assert(handler == ps5_mem_external_release && arg1 == arg2);
            if (host_mbuf_mode == 4 && m != host_second)
                ((struct ps5_mem_external *)arg1)->bytes[0] ^= 1;
            if (host_mbuf_mode != 1 || m != host_second) {
                handler(host_mbuf_mode == 2 && m == host_second ? NULL : m, arg1, arg2);
                if (host_mbuf_mode == 3 && m == host_second)
                    handler(m, arg1, arg2);
            }
        }
        free(m);
        m = next;
    }
}

static uint64_t host_mbuf_case(unsigned mode)
{
    struct ps5_mem_mbuf_owner *owner = calloc(1, sizeof(*owner));
    struct ps5_mem_mbuf *first = calloc(1, 0x100);
    struct ps5_mem_mbuf *second = calloc(1, 0x100);
    uint64_t result, text_base =
        (uint64_t)(uintptr_t)host_pause - PS5_BINDING_KIMPORTS_PAUSE_SBT_TEXT_OFFSET;
    assert(owner && first && second && sizeof(*owner) <= 256);
    for (unsigned n = 0; n < 2; ++n) {
        owner->ext[n].bytes = calloc(1, PS5_BINDING_HELPERS_MBUF_EXT_SUPPORTED_SIZE_VALUE);
        assert(owner->ext[n].bytes);
    }
    owner->free_thunk = (uint64_t)(uintptr_t)ps5_mem_external_release;
    host_mbuf_mode = mode;
    host_second = second;
    host_pause_calls = host_null_frees = host_ordinary_frees = host_inits = 0;
    result = ps5_mem_mbuf_run(owner, first, second, host_external_init,
                              host_mbuf_free, text_base);
    if (mode == 1)
        assert(host_pause_calls == 256 && host_null_frees == 0 && host_ordinary_frees == 0);
    else
        assert(host_pause_calls == 0 &&
               host_null_frees == (mode < 5 ? 1u : 0u));
    assert(host_ordinary_frees == (mode == 5 || mode == 6 || mode == 8 ? 2u :
                                   mode == 7 ? 1u : 0u));
    if (owner->ext[0].armed || owner->ext[1].armed) {
        assert(host_pinned_count < 8);
        host_pinned_owners[host_pinned_count++] = owner;
        if (mode == 1)
            host_pinned_owner = owner;
    } else {
        free(owner->ext[0].bytes);
        free(owner->ext[1].bytes);
        free(owner);
        ++host_unpublished_frees;
    }
    return result;
}

static void host_preexisting_external_guard(void)
{
    uint64_t storage[0x100 / sizeof(uint64_t)] = {0};
    struct ps5_mem_external entry = {0};
    uint8_t *raw = (uint8_t *)storage;
    uint32_t *flags = (uint32_t *)(raw + PS5_BINDING_HELPERS_MBUF_M_FLAGS_FIELD_OFFSET);
    *flags = PS5_BINDING_HELPERS_MBUF_EXT_FLAG_VALUE;
    host_inits = 0;
    assert(!ps5_mem_mbuf_attach((struct ps5_mem_mbuf *)storage, &entry,
                                 (uint64_t)(uintptr_t)ps5_mem_external_release, host_external_init));
    assert(host_inits == 0 && *flags == PS5_BINDING_HELPERS_MBUF_EXT_FLAG_VALUE);
}

int main(void)
{
    struct iface_checks checks = {0, 0};
    uint8_t *owned = calloc(1, PS5_VM_PAGE_SIZE);
    uint64_t pte[4];
    assert(owned != NULL);
    ps5_vm_pattern(&checks, owned, PS5_VM_PAGE_SIZE, 1);
    assert(checks.count == 2 && checks.failed == 0);
    checks.count = checks.failed = 0;
    ps5_vm_pattern(&checks, owned, PS5_VM_PAGE_SIZE, 1);
    assert(checks.count == 2 && checks.failed == 1);
    free(owned);
    for (unsigned n = 0; n < 4; ++n) pte[n] = 0x8000u + n * 0x1000u + 3;
    assert(ps5_vm_pte_group(pte, 0x8000, 1));
    pte[2] ^= 0x1000;
    assert(!ps5_vm_pte_group(pte, 0x8000, 1));
    pte[2] ^= 0x1000;
    for (unsigned n = 0; n < 4; ++n) pte[n] &= ~2ULL;
    assert(ps5_vm_pte_group(pte, 0x8000, 2));
    assert(!ps5_vm_pte_group(pte, 0x8000, 1));
    for (unsigned n = 0; n < 4; ++n) pte[n] = 0;
    assert(ps5_vm_pte_group(pte, 0x8000, 0));
    pte[3] = 1;
    assert(!ps5_vm_pte_group(pte, 0x8000, 0));
    assert(ps5_vm_pte_address(0xffff800000004000ULL, 0) == NULL);
    assert(ps5_vm_pte_address(0xffff800000004000ULL, 0x100) != NULL);
    (void)ps5_iface_function_vm;

    assert(ps5_iface_function_mem_random(host_random) == IFACE_WORD(IFACE_STATUS_PASS, 3, 0));
    assert(ps5_iface_function_mem_random(bad_constant) == IFACE_WORD(IFACE_STATUS_FAIL, 3, 1));
    assert(ps5_iface_function_mem_random(bad_guard) == IFACE_WORD(IFACE_STATUS_FAIL, 3, 1));
    assert(ps5_iface_function_mem_random(NULL) == IFACE_WORD(IFACE_STATUS_FAIL, 1, 1));
    assert(ps5_mem_bytes_fixture(memset, host_zero) == IFACE_WORD(IFACE_STATUS_PASS, 5, 0));
    assert(ps5_mem_bytes_fixture(memset, bad_zero) == IFACE_WORD(IFACE_STATUS_FAIL, 5, 1));
    struct ucred *credential = (struct ucred *)(uintptr_t)0xffff800000004000ULL;
    struct ucred *other = (struct ucred *)(uintptr_t)0xffff800000008000ULL;
    checks = (struct iface_checks){0, 0};
    assert(!ps5_mem_release_credential(&checks, credential, other,
                                       host_credential_release));
    assert(checks.failed == 1 && credential_releases == 1 &&
           released_credential == other);
    checks = (struct iface_checks){0, 0};
    assert(ps5_mem_release_credential(&checks, credential, credential,
                                      host_credential_release));
    assert(checks.failed == 0 && credential_releases == 2 &&
           released_credential == credential);
    host_preexisting_external_guard();
    assert(host_mbuf_case(0) == IFACE_WORD(IFACE_STATUS_PASS, 518, 0));
    assert(host_mbuf_case(1) == IFACE_WORD(IFACE_STATUS_CALLBACK_TIMEOUT, 1, 1));
    assert(host_pinned_owner && ps5_iface_callback_count(&host_pinned_owner->ext[0].completion) == 1);
    assert(host_pinned_count == 2);
    assert(host_mbuf_case(2) == IFACE_WORD(IFACE_STATUS_FAIL, 518, 1));
    assert(host_mbuf_case(3) == IFACE_WORD(IFACE_STATUS_FAIL, 518, 2));
    assert(host_mbuf_case(4) == IFACE_WORD(IFACE_STATUS_FAIL, 518, 1));
    assert(host_mbuf_case(5) == IFACE_WORD(IFACE_STATUS_FAIL, 1, 1));
    assert(host_mbuf_case(6) == IFACE_WORD(IFACE_STATUS_FAIL, 1, 1));
    assert(host_mbuf_case(7) == IFACE_WORD(IFACE_STATUS_FAIL, 1, 1));
    assert(host_mbuf_case(8) == IFACE_WORD(IFACE_STATUS_FAIL, 1, 1));
    assert(host_pinned_count == 6 && host_unpublished_frees == 3);
    assert(host_pinned_owners[0]->ext[0].armed &&
           host_pinned_owners[0]->ext[1].armed &&
           host_pinned_owners[5]->ext[0].armed &&
           !host_pinned_owners[5]->ext[1].armed);
__CASE_ASSERTIONS__
    return 0;
}
"""
        with tempfile.TemporaryDirectory(prefix=f'ps5-{FAMILY}-c-') as tmp:
            path = Path(tmp) / 'family.c'
            executable = Path(tmp) / 'family-host'
            macros, supports = [], set()
            for related in ('function_mem', 'function_vm', 'layout_vm'):
                for case in json.loads((ROOT / f'ps5/iface/cases/{related}.json').read_text())['cases']:
                    if case['execution'] not in ('call', 'live_object'):
                        continue
                    macro = case['macro']
                    record = self.records[case['id']]
                    macros.append(f"#define {macro}_INDEX {record['runnable_index']}u")
                    if record['address']:
                        macros.append(f"#define {macro}_{record['address_space'].upper()}_OFFSET {record['address']}u")
                    if record['offset'] is not None:
                        macros.append(f"#define {macro}_FIELD_OFFSET {record['offset']}u")
                    supports.update(case.get('supporting_bindings', []))
            for ident in sorted(supports):
                record = self.records[ident]
                macro = 'PS5_BINDING_' + re.sub('[^A-Z0-9]', '_', ident.upper())
                if record.get('address'):
                    macros.append(f"#define {macro}_{record['address_space'].upper()}_OFFSET {record['address']}u")
                if record.get('offset') is not None:
                    macros.append(f"#define {macro}_FIELD_OFFSET {record['offset']}u")
                if record.get('value') is not None:
                    macros.append(f"#define {macro}_VALUE {record['value']}u")
            assertions = []
            for case in self.document['cases']:
                index = self.records[case['id']]['runnable_index']
                status = 'NOT_IMPLEMENTED' if case['execution'] == 'NOT_IMPLEMENTED' else 'FAIL'
                count = 0 if status == 'NOT_IMPLEMENTED' else 1
                assertions.append(f'    assert(ps5_iface_{FAMILY}({index}u, NULL, NULL) == IFACE_WORD(IFACE_STATUS_{status}, {count}, 1));')
            assertions.append(f'    assert(ps5_iface_{FAMILY}(~0u, NULL, NULL) == IFACE_WORD(IFACE_STATUS_NOT_IMPLEMENTED, 0, 1));')
            source = source.replace('__CASE_MACROS__', '\n'.join(macros))
            source = source.replace('__CASE_ASSERTIONS__', '\n'.join(assertions))
            path.write_text(golden_preamble() + source)
            subprocess.run(['cc', '-std=c11', '-Wall', '-Wextra', '-Werror',
                            '-I', str(ROOT), str(path), '-o', str(executable)], check=True)
            subprocess.run([str(executable)], check=True)


if __name__ == '__main__':
    unittest.main(verbosity=2)
