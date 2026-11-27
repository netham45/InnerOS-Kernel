#!/usr/bin/env python3
"""INIT table validation of KABI capabilities (core/entry/keep.c lkl_tables_validate), compiled from the real source text.

Cases: capabilities 0 needs thread.td_sa (absent -> refused, why "kabi.thread_td_sa"); STACK_SYSCALL_ARGS permits an absent td_sa and a present one; unknown
capability bits are refused ("kabi.capabilities"); fork_req.fr_flags2 is optional (absent accepted with either capability value); a required field
(thread.td_proc) absent is still refused; a pre-v11 version number is refused.  Exit 0 only if every case behaves.  Usage: core_kabi_caps_host.py
"""
import json
import os
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]


def function_block(source, signature):
    start = source.index(signature)
    opening = source.index('{', start)
    depth = 1
    end = opening + 1
    while depth:
        depth += (source[end] == '{') - (source[end] == '}')
        end += 1
    return source[start:end]


HARNESS = r'''
#include <stdio.h>
#include <string.h>
#include "lkl_keep.h"
struct lkl_keep lkl_keep;
#define KABI_STRUCT_LIMIT 65536u
%(fn)s
static struct lkl_kimports imp; static struct lkl_kabi kb;
static void fresh(void)
{
    lkl_u32 *w = (lkl_u32 *)&kb; size_t i;
    memset(&imp, 0x11, sizeof imp); imp.magic = LKL_KIMPORTS_MAGIC; imp.version = LKL_KIMPORTS_VERSION; imp.size = sizeof imp;
    memset(&kb, 0, sizeof kb);
    kb.magic = LKL_KABI_MAGIC; kb.version = LKL_KABI_VERSION; kb.size = sizeof kb;
#define X(s, f) kb.s##_##f = 8;
    LKL_KABI_OFFSETS(X)
    LKL_KABI_OPTIONAL_OFFSETS(X)
#undef X
#define X(s) kb.sizeof_##s = 128;
    LKL_KABI_SIZES(X)
#undef X
    kb.sizeof_sysentvec = 256; kb.sizeof_sysent = 32; kb.k_SYSENT_NARG_SIZE = 4; kb.k_SYSENT_FLAGS_SIZE = 4;
    (void)w; (void)i;
}
static int fails;
static void expect(const char *name, int rc, const char *why)
{
    const char *got = lkl_keep.init_why_str;
    int ok = why ? (rc != 0 && got && !strcmp(got, why)) : rc == 0;
    printf("%%s %%s (rc %%d, why %%s)\n", ok ? "ok  " : "FAIL", name, rc, got ? got : "-");
    if (!ok) fails++;
}
/* a refusal that carries no field name (the version/magic/size checks): rc != 0 and init_why_str still NULL */
static void expect_refused_no_why(const char *name, int rc)
{
    const char *got = lkl_keep.init_why_str;
    int ok = rc != 0 && got == NULL;
    printf("%%s %%s (rc %%d, why %%s)\n", ok ? "ok  " : "FAIL", name, rc, got ? got : "-");
    if (!ok) fails++;
}
int main(void)
{
    fresh(); expect("caps 0, td_sa present", lkl_tables_validate(&imp, &kb), 0);
    fresh(); kb.thread_td_sa = LKL_KABI_ABSENT; expect("caps 0, td_sa ABSENT refused", lkl_tables_validate(&imp, &kb), "kabi.thread_td_sa");
    fresh(); kb.capabilities = LKL_KABI_CAP_STACK_SYSCALL_ARGS; kb.thread_td_sa = LKL_KABI_ABSENT; expect("STACK_SYSCALL_ARGS, td_sa ABSENT", lkl_tables_validate(&imp, &kb), 0);
    fresh(); kb.capabilities = LKL_KABI_CAP_STACK_SYSCALL_ARGS; expect("STACK_SYSCALL_ARGS, td_sa present", lkl_tables_validate(&imp, &kb), 0);
    fresh(); kb.capabilities = 0x2; expect("unknown bit 0x2 refused", lkl_tables_validate(&imp, &kb), "kabi.capabilities");
    fresh(); kb.capabilities = LKL_KABI_CAP_STACK_SYSCALL_ARGS | 0x80000000u; expect("unknown bit 0x80000000 refused", lkl_tables_validate(&imp, &kb), "kabi.capabilities");
    fresh(); kb.fork_req_fr_flags2 = LKL_KABI_ABSENT; expect("caps 0, fr_flags2 ABSENT", lkl_tables_validate(&imp, &kb), 0);
    fresh(); kb.capabilities = LKL_KABI_CAP_STACK_SYSCALL_ARGS; kb.fork_req_fr_flags2 = LKL_KABI_ABSENT; kb.thread_td_sa = LKL_KABI_ABSENT; expect("STACK + both optional ABSENT", lkl_tables_validate(&imp, &kb), 0);
    fresh(); kb.thread_td_proc = LKL_KABI_ABSENT; expect("required td_proc ABSENT refused", lkl_tables_validate(&imp, &kb), "kabi.thread_td_proc");
    fresh(); kb.thread_td_sa = 70000; kb.capabilities = LKL_KABI_CAP_STACK_SYSCALL_ARGS; expect("optional td_sa out of range refused", lkl_tables_validate(&imp, &kb), "kabi.thread_td_sa");
    fresh(); kb.version = 10; expect_refused_no_why("version 10 refused", lkl_tables_validate(&imp, &kb));
    printf("%%s\n", fails ? "core_kabi_caps FAIL" : "core_kabi_caps ok");
    return fails ? 1 : 0;
}
'''


def build_and_run(source, tmp):
    """compile the harness around the lkl_tables_validate text of `source` and run it: (compile rc, run rc, compile stderr, run stdout)"""
    fn = function_block(source, 'int lkl_tables_validate(const struct lkl_kimports *imp, const struct lkl_kabi *kb)')
    c = Path(tmp) / 'h.c'
    c.write_text(HARNESS % dict(fn=fn))
    exe = Path(tmp) / 'h'
    cc = subprocess.run([os.environ.get('CC', 'cc'), '-std=gnu11', '-O1', '-Wall', '-Wextra', '-Werror', '-Wno-unused-function',
                         '-I' + str(ROOT / 'core/include'), '-I' + str(ROOT / 'core/entry'), '-I' + str(ROOT / 'core/host'), str(c), '-o', str(exe)],
                        capture_output=True, text=True)
    if cc.returncode:
        return cc.returncode, None, cc.stderr, ''
    run = subprocess.run([str(exe)], capture_output=True, text=True)
    return 0, run.returncode, '', run.stdout


# private source mutants of the guards under test: (name, text to replace, replacement); every one must make the harness exit non-zero
MUTANTS = [
    ('version guard dropped', 'kb->version != LKL_KABI_VERSION ||', '0 ||'),
    ('unknown capability bits accepted', 'if (kb->capabilities & ~LKL_KABI_CAP_ALL)', 'if (0)'),
    ('absent td_sa accepted without the capability', 'if (!(kb->capabilities & LKL_KABI_CAP_STACK_SYSCALL_ARGS) && kb->thread_td_sa == LKL_KABI_ABSENT)', 'if (0)'),
    ('absent td_sa refused even with the capability', 'if (!(kb->capabilities & LKL_KABI_CAP_STACK_SYSCALL_ARGS) && kb->thread_td_sa == LKL_KABI_ABSENT)', 'if (kb->thread_td_sa == LKL_KABI_ABSENT)'),
    ('required offsets not checked', 'if (kb->s##_##f == LKL_KABI_ABSENT || kb->s##_##f >= KABI_STRUCT_LIMIT)', 'if (0)'),
]


def main():
    mutant_check = '--mutant-check' in sys.argv[1:]
    source = (ROOT / 'core/entry/keep.c').read_text()
    with tempfile.TemporaryDirectory(prefix='lkl-kabi-caps-') as tmp:
        crc, rrc, err, out = build_and_run(source, tmp)
        print(json.dumps(dict(phase='compile', exit_status=crc, stderr=err[-1500:])))
        if crc:
            return crc
        sys.stdout.write(out)
        print(json.dumps(dict(phase='run', exit_status=rrc)))
        if not mutant_check:
            return rrc
        if rrc:
            return rrc                       # the unmutated source must pass before mutants mean anything
        survivors = 0
        for name, old, new in MUTANTS:
            if source.count(old) < 1:
                print(json.dumps(dict(mutant=name, status='PATTERN_NOT_FOUND')))
                survivors += 1
                continue
            crc, rrc, err, out = build_and_run(source.replace(old, new, 1), tmp)
            status = 'BUILD_FAILED' if crc else ('killed' if rrc else 'SURVIVED')
            if status != 'killed':
                survivors += 1
            print(json.dumps(dict(mutant=name, status=status, exit_status=rrc)))
        print(json.dumps(dict(mutants=len(MUTANTS), survivors=survivors)))
        return 1 if survivors else 0


if __name__ == '__main__':
    raise SystemExit(main())
