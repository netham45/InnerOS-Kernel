#!/usr/bin/env python3
"""Builds and runs tests/ps5_ad_fpu_host.c (the PS5 fpugetregs/fpusetregs adapters over a Sony model), then mutation-checks the test:
every mutation of the adapter (or of its header constants) must make the build or the run FAIL.  Exit 0 only when the real adapter passes and every
mutant is killed.  Usage: python3 tests/ps5_ad_fpu_host.py [--no-mutation]"""
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[1]
CC = os.environ.get('CORE_CC', 'gcc')
INC = ['-I' + str(ROOT / d) for d in ('core/include', 'core/entry', 'core/host', 'kernel/arch/lkl/include')]
FLAGS = ['-O1', '-std=gnu11', '-Wall', '-Wextra', '-Werror', '-DPS5_HOST_TEST=1', '-DLKL_TARGET_PS5=1']
SRC_C = ROOT / 'core/target/ps5/ps5_ad_fpu.c'
SRC_H = ROOT / 'core/target/ps5/ps5_ad_fpu.h'
TEST = ROOT / 'tests/ps5_ad_fpu_host.c'

# (name, file, old text, new text): each `old` must occur exactly once.
MUTATIONS = [
    ('no MXCSR masking', 'c', 'if ((mx & ~mask) != 0) {', 'if (0) {'),
    ('MXCSR masked at the wrong offset', 'h', '#define PS5_FPU_MXCSR_OFF     0x18u', '#define PS5_FPU_MXCSR_OFF     0x1cu'),
    ('MXCSR mask ignored (all bits kept except 31)', 'c', 'dst[PS5_FPU_MXCSR_OFF + 0] = (ps5_u8)(mx & mask);', 'dst[PS5_FPU_MXCSR_OFF + 0] = (ps5_u8)(mx);'),
    ('caller buffer passed through (no private copy)', 'c', 'raw.fpusetregs(td, dst, xfpustate', 'raw.fpusetregs(td, addr, xfpustate'),
    ('caller buffer masked in place', 'c', 'dst = (ps5_u8 *)img;', 'dst = (ps5_u8 *)addr;'),
    ('no image materialisation before the set', 'c', 'get_rc = raw.fpugetregs(td);\n    rc = raw.fpusetregs', 'get_rc = 0;\n    rc = raw.fpusetregs'),
    ('extension dropped', 'c', 'raw.fpusetregs(td, dst, xfpustate, (ps5_u64)xfpustate_size)', 'raw.fpusetregs(td, dst, 0, 0)'),
    ('extension length not forwarded', 'c', 'raw.fpusetregs(td, dst, xfpustate, (ps5_u64)xfpustate_size)', 'raw.fpusetregs(td, dst, xfpustate, 0x40)'),
    ('xstate_bv pre-check removed', 'c', 'if ((rdle(xfpustate, 8) & ~*raw.xcr0_mask) != 0)', 'if (0)'),
    ('extension length pre-check removed', 'c', 'if ((ps5_u64)*raw.save_cap - PS5_FPU_LEGACY_SIZE < (ps5_u64)xfpustate_size)', 'if (0)'),
    ('short extension pre-check removed', 'c', 'if (xfpustate_size < PS5_FPU_HDR_SIZE)', 'if (0)'),
    ('XSAVE-absent pre-check removed', 'c', 'if (*raw.xsave_enabled == 0)\n            return PS5_FPU_EOPNOTSUPP;', 'if (0)\n            return PS5_FPU_EOPNOTSUPP;'),
    ('XSAVE-absent result wrong', 'h', '#define PS5_FPU_EOPNOTSUPP    45', '#define PS5_FPU_EOPNOTSUPP    22'),
    ('NULL legacy image not refused', 'c', 'if (addr == 0) {', 'if (0) {'),
    ('zero mxcsr mask not refused', 'c', 'if (mask == 0) {', 'if (0) {'),
    ('save-area premise not checked', 'c', 'if ((ps5_u64)s != (ps5_u64)pcb + PS5_FPU_PCB_SAVE) {', 'if (0) {'),
    ('premise checked against the wrong offset', 'h', '#define PS5_FPU_PCB_SAVE      0x1c0u', '#define PS5_FPU_PCB_SAVE      0x1d0u'),
    ('NULL td not refused (user_save)', 'c', 'if (td == 0) {\n        lkl_printf("ps5: fpu user_save', 'if (0) {\n        lkl_printf("ps5: fpu user_save'),
    ('getregs result swallowed', 'c', '    rc = raw.fpugetregs(td);', '    (void)raw.fpugetregs(td);\n    rc = 0;'),
    ('getregs refusal value is a success value', 'h', '#define PS5_FPU_EINVAL        22', '#define PS5_FPU_EINVAL        0x20002'),
    ('getregs does not check the premise', 'c', 'PS5_STAT_INC(stats.get_calls);\n    s = ps5_ad_fpu_user_save(td);\n    if (s == 0) {', 'PS5_STAT_INC(stats.get_calls);\n    s = ps5_ad_fpu_user_save(td);\n    if (0) {'),
    ('pcb offset in td wrong', 'h', '#define PS5_FPU_TD_PCB        0x3f8u', '#define PS5_FPU_TD_PCB        0x400u'),
    ('setregs raw offset wrong', 'h', '#define PS5_AD_FPU_RAW_SETREGS      0x74d0a0ull', '#define PS5_AD_FPU_RAW_SETREGS      0x74d0a8ull'),
    ('getregs raw offset wrong', 'h', '#define PS5_AD_FPU_RAW_GETREGS      0x74ce40ull', '#define PS5_AD_FPU_RAW_GETREGS      0x74ce48ull'),
    ('accessor raw offset wrong', 'h', '#define PS5_AD_FPU_RAW_USER_SAVE_TD 0xa505f0ull', '#define PS5_AD_FPU_RAW_USER_SAVE_TD 0xa50620ull'),
    ('xsave flag data offset wrong', 'h', '#define PS5_AD_FPU_RAW_XSAVE_ENABLED 0x3805b80ull', '#define PS5_AD_FPU_RAW_XSAVE_ENABLED 0x3805b88ull'),
    ('xcr0 data offset wrong', 'h', '#define PS5_AD_FPU_RAW_XCR0_MASK     0x3805b88ull', '#define PS5_AD_FPU_RAW_XCR0_MASK     0x3805b90ull'),
    ('mxcsr mask data offset wrong', 'h', '#define PS5_AD_FPU_RAW_MXCSR_MASK    0x39f5f04ull', '#define PS5_AD_FPU_RAW_MXCSR_MASK    0x39f5f08ull'),
    ('capacity data offset wrong', 'h', '#define PS5_AD_FPU_RAW_SAVE_CAP      0x39f5f08ull', '#define PS5_AD_FPU_RAW_SAVE_CAP      0x39f5f0cull'),
    ('data bound with the text base', 'c', 'raw.xsave_enabled = (const volatile ps5_u32 *)(b->data +', 'raw.xsave_enabled = (const volatile ps5_u32 *)(b->data + 0x10 +'),
    ('install swaps the adapters', 'c', '*(ps5_u64a *)&imp->fpusetregs = (ps5_u64)ps5_ki_fpusetregs;', '*(ps5_u64a *)&imp->fpusetregs = (ps5_u64)ps5_ki_fpugetregs;'),
    ('info reports CPUID-less xcr0 wrong', 'c', 'out->xcr0 = out->xsave ? *raw.xcr0_mask : 0x3ull;', 'out->xcr0 = *raw.xcr0_mask;'),
    ('refused set not counted', 'c', 'PS5_STAT_INC(stats.set_refused);\n        lkl_printf("ps5: fpusetregs refused: legacy', 'lkl_printf("ps5: fpusetregs refused: legacy'),
    ('getter diagnostic suppressed', 'c', 'if (seq)\n        lkl_printf("ps5: fpu %u get', 'if (0)\n        lkl_printf("ps5: fpu %u get'),
    ('setter diagnostic suppressed', 'c', 'if (seq)\n        lkl_printf("ps5: fpu %u set', 'if (0)\n        lkl_printf("ps5: fpu %u set'),
    ('lost live MXCSR repair (console case C)', 'c', 'image_set_mxcsr(s, saved_mx);', 'image_set_mxcsr(s, raw_mx);'),
    ('stale S used instead of owner registers', 'c', 'saved_mx = owned && initialised ? fpu_live_mxcsr() : before;', 'saved_mx = before;'),
    ('native env helper bound at wrong address', 'h', '#define PS5_AD_FPU_RAW_ENV_MXCSR 0xac11d0ull', '#define PS5_AD_FPU_RAW_ENV_MXCSR 0xac11e0ull'),
]


def build_run(srcdir, tmp, tag):
    exe = tmp / ('t_' + tag)
    cmd = [CC, *FLAGS, '-I' + str(srcdir), *INC, '-I' + str(ROOT / 'core/target/ps5'), str(srcdir / 'ps5_ad_fpu.c'), str(TEST), '-o', str(exe)]
    build = subprocess.run(cmd, capture_output=True, text=True)
    if build.returncode:
        return 'build', build.stderr
    run = subprocess.run([str(exe)], capture_output=True, text=True, timeout=60)
    return ('pass' if run.returncode == 0 else 'fail'), run.stdout + run.stderr


def main():
    mutate = '--no-mutation' not in sys.argv
    tmp = Path(tempfile.mkdtemp(prefix='ps5adfpu-', dir=ROOT / 'build/ps5core-work'))
    try:
        state, out = build_run(SRC_C.parent, tmp, 'real')
        print('real adapter:', state)
        print(out.strip())
        if state != 'pass':
            return 1
        if not mutate:
            return 0
        survivors = []
        for n, (name, which, old, new) in enumerate(MUTATIONS):
            d = tmp / f'm{n}'
            d.mkdir()
            shutil.copy(SRC_C, d / 'ps5_ad_fpu.c')
            shutil.copy(SRC_H, d / 'ps5_ad_fpu.h')
            f = d / ('ps5_ad_fpu.c' if which == 'c' else 'ps5_ad_fpu.h')
            text = f.read_text()
            if text.count(old) != 1:
                print(f'mutation {n} ({name}): pattern matches {text.count(old)} times')
                return 1
            f.write_text(text.replace(old, new))
            state, _ = build_run(d, tmp, f'm{n}')
            print(f'mutant {n:2d} {name}: {"killed (" + state + ")" if state != "pass" else "SURVIVED"}')
            if state == 'pass':
                survivors.append(name)
        print(f'{len(MUTATIONS) - len(survivors)}/{len(MUTATIONS)} mutants killed')
        return 1 if survivors else 0
    finally:
        shutil.rmtree(tmp, ignore_errors=True)


if __name__ == '__main__':
    sys.exit(main())
