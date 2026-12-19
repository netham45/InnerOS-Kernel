#!/usr/bin/env python3
"""Host test of the PS5 hardware decompression experiment (core/target/ps5/ps5_hwdecomp*.{c,h}, docs/PS5_HWDECOMP.md).

* builds tests/ps5_hwdecomp_host.c (the framing, the size table, the driver and its bounds against a software model of the engine) with the real library source,
* with a SOFTWARE Kraken decoder when one is available: OOZ_LIB = a shared library exporting `int ooz_decompress(const uint8_t *src, size_t n, uint8_t *dst, size_t dn)`, or OOZ_SRC = a checkout of
  github.com/powzix/ooz (GPL, so not vendored here; this builds kraken.cpp, bitknit.cpp and lzna.cpp from it with a Linux shim header).  Without either, only the SHA-256 and framing parts run and the
  test says so;
* compares hd_sha256 of every embedded block with hashlib, and the embedded digests with a fresh software decode;
* checks the console glue's three kernel offsets and their first bytes against kernel_1060.bin when $PS5_KERNEL_1060 (default ~/ps5_kernel/kernel_1060.bin) exists, and that the hooks are in place.
"""
from pathlib import Path
import hashlib
import os
import re
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[1]
SHIM = r'''#pragma once
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <stddef.h>
#include <assert.h>
#include <x86intrin.h>
#include <emmintrin.h>
#include <xmmintrin.h>
typedef uint8_t byte; typedef uint8_t uint8; typedef uint16_t uint16; typedef uint32_t uint32; typedef uint64_t uint64;
typedef int8_t int8; typedef int16_t int16; typedef int32_t int32; typedef int64_t int64;
#define __forceinline inline __attribute__((always_inline))
static inline uint32_t _byteswap_ulong(uint32_t x) { return __builtin_bswap32(x); }
static inline uint16_t _byteswap_ushort(uint16_t x) { return __builtin_bswap16(x); }
static inline uint64_t _byteswap_uint64(uint64_t x) { return __builtin_bswap64(x); }
static inline unsigned char _BitScanReverse(unsigned long *i, unsigned long m) { if (!m) return 0; *i = 31 - __builtin_clz((unsigned)m); return 1; }
static inline unsigned char _BitScanForward(unsigned long *i, unsigned long m) { if (!m) return 0; *i = __builtin_ctz((unsigned)m); return 1; }
#undef _rotl
#define _rotl(x, n) ((uint32_t)(((uint32_t)(x) << ((n) & 31)) | ((uint32_t)(x) >> ((32 - ((n) & 31)) & 31))))
'''
CUT = '// The decompressor will write outside of the target buffer.'


def build_ooz(src: Path, tmp: Path) -> Path:
    text = (src / 'kraken.cpp').read_text(errors='replace')
    assert CUT in text, 'unexpected ooz kraken.cpp (no %r)' % CUT
    (tmp / 'stdafx.h').write_text(SHIM)
    (tmp / 'kraken_core.cpp').write_text(text[:text.index(CUT)])
    for f in ('bitknit.cpp', 'lzna.cpp'):
        (tmp / f).write_text((src / f).read_text(errors='replace'))
    (tmp / 'wrap.cpp').write_text('#include "kraken_core.cpp"\n#include "bitknit.cpp"\n#include "lzna.cpp"\n'
                                  'extern "C" int ooz_decompress(const unsigned char *s, size_t n, unsigned char *d, size_t dn) { return Kraken_Decompress(s, n, d, dn); }\n')
    lib = tmp / 'libooz.so'
    subprocess.run(['g++', '-std=gnu++14', '-O2', '-fpermissive', '-w', '-fPIC', '-shared', '-I' + str(tmp), str(tmp / 'wrap.cpp'), '-o', str(lib)], check=True)
    return lib


def main():
    with tempfile.TemporaryDirectory() as t:
        tmp = Path(t)
        lib = os.environ.get('OOZ_LIB')
        if not lib and os.environ.get('OOZ_SRC'):
            lib = str(build_ooz(Path(os.environ['OOZ_SRC']), tmp))
        exe = tmp / 'hwdecomp'
        subprocess.run(['gcc', '-std=gnu11', '-O1', '-g', '-Wall', '-Wextra', '-Werror', '-Wno-unused-parameter', '-Icore/target/ps5_hwdecomp', '-Icore/target/ps5', 'tests/ps5_hwdecomp_host.c', '-o', str(exe), '-ldl'],
                       check=True, cwd=ROOT)
        # the console glue compiles (host build of the PS5 target, as tests/ps5_shim_host.py) and refers to nothing the core does not provide
        glue_inc = ['-I' + str(ROOT / d) for d in ('tests', 'core/include', 'core/entry', 'core/host', 'core/vec', 'core/mm', 'core/net', 'core/proc', 'core/console', 'core/frame',
                                                  'core/bridge', 'core/dev', 'kernel/arch/lkl/include', 'core/target/ps5')]
        obj = tmp / 'glue.o'
        subprocess.run(['gcc', '-O1', '-g', '-std=gnu11', '-fno-builtin', '-fno-stack-protector', '-fvisibility=hidden', '-no-pie', '-DLKL_CORE_TEST=0', '-DLKL_TARGET_PS5=1', '-DLKL_PS5_I386=1',
                        '-DPS5_HOST_TEST=1', '-Wall', '-Wextra', '-Werror', '-Wno-unused-parameter', '-Wno-missing-field-initializers', *glue_inc, '-c', 'core/target/ps5/ps5_hwdecomp.c',
                        '-o', str(obj)], check=True, cwd=ROOT)
        undefined = {l.split()[-1] for l in subprocess.run(['nm', str(obj)], check=True, capture_output=True, text=True).stdout.splitlines() if ' U ' in l}
        assert undefined == {'hd_experiment', 'lkl_core_host_ops', 'lkl_core_imports', 'lkl_host_wait_ms', 'lkl_keep', 'lkl_printf', 'ps5_fw'}, undefined
        lib_obj = tmp / 'lib.o'
        subprocess.run(['gcc', '-O1', '-std=gnu11', '-fno-builtin', '-fno-stack-protector', '-fvisibility=hidden', '-Wall', '-Wextra', '-Werror', '-Icore/target/ps5_hwdecomp', '-c', 'core/target/ps5_hwdecomp/ps5_hwdecomp_lib.c',
                        '-o', str(lib_obj)], check=True, cwd=ROOT)
        undefined = {l.split()[-1] for l in subprocess.run(['nm', str(lib_obj)], check=True, capture_output=True, text=True).stdout.splitlines() if ' U ' in l}
        assert not undefined, 'the library must need no libc: %s' % undefined
        run = subprocess.run([str(exe)] + ([lib] if lib else []), capture_output=True, text=True)
        assert run.returncode == 0, run.stderr + run.stdout
        out = run.stdout
        assert 'hwdecomp host: OK' in out, out
        if not lib:
            print('NOTE: no software Kraken decoder (set OOZ_LIB or OOZ_SRC): the engine model and the digest check did not run')
        # hd_sha256 against hashlib, on the embedded blocks themselves
        samples = (ROOT / 'core/target/ps5_hwdecomp/ps5_hwdecomp_samples.h').read_text()
        blocks = re.findall(r'static const hd_u8 hd_sample(\d+)_block\[(\d+)\] = \{(.*?)\n\};', samples, re.S)
        assert len(blocks) == 4, 'expected four embedded samples'
        want = {int(n): hashlib.sha256(bytes(int(x, 16) for x in re.findall(r'0x([0-9a-f]{2})', body))).hexdigest() for n, _, body in blocks}
        got = {int(m.group(1)): m.group(2) for m in re.finditer(r'blocksha (\d+) ([0-9a-f]{64})', out)}
        assert got == want, (got, want)

    # the console glue: the offsets and the first bytes of each function are kernel_1060.bin's
    glue = (ROOT / 'core/target/ps5/ps5_hwdecomp.c').read_text()
    kern = Path(os.environ.get('PS5_KERNEL_1060', str(Path.home() / 'ps5_kernel/kernel_1060.bin')))
    offs = {m.group(1): int(m.group(2), 16) for m in re.finditer(r'#define (HW_OFF_\w+)\s+(0x[0-9a-f]+)u', glue)}
    assert set(offs) == {'HW_OFF_KBLOCKS', 'HW_OFF_BLOCK', 'HW_OFF_WAIT'}, offs
    protos = re.findall(r'\{ (HW_OFF_\w+),\s+\{([^}]*)\} \}', glue)
    assert len(protos) == 3, protos
    if kern.exists():
        with kern.open('rb') as f:
            for name, body in protos:
                data = bytes(int(x, 16) for x in re.findall(r'0x([0-9a-f]{2})', body))
                f.seek(offs[name])
                assert f.read(len(data)) == data, '%s prologue is not the one of kernel_1060.bin' % name
    else:
        print('NOTE: %s not present: the kernel offsets were not compared with the image' % kern)
    assert 'ps5_hwdecomp_boot();' in (ROOT / 'core/entry/ctl.c').read_text()
    assert 'ps5_hwdecomp_bind(&bases);' in (ROOT / 'core/target/ps5/ps5_stage.c').read_text()
    mk = (ROOT / 'core/build/core.mk').read_text()
    assert 'core/target/ps5/ps5_hwdecomp.c' in mk and 'core/target/ps5_hwdecomp/ps5_hwdecomp_lib.c' in mk
    # off unless asked, one thread, bounded, never freed after a timeout
    assert 'lkl_core_user_option("ps5_hwdecomp", 0)' in glue
    assert 'if (hw.region && !res.leaked)' in glue
    print('ps5_hwdecomp_host: passed')


main()
