"""Build a shared library of a SOFTWARE Oodle Kraken decoder from a local checkout of powzix/ooz (GPL; never vendored in this repository).

Used by tools/ps5-hwdecomp-samples.py (the expected digests of the sample file) and tests/ps5_hwdecomp_host.py.  The library exports
    int ooz_decompress(const uint8_t *src, size_t src_len, uint8_t *dst, size_t dst_len)     bytes written, -1 on error
Only kraken.cpp, bitknit.cpp and lzna.cpp of the checkout are used, with a Linux shim for its Windows headers.
"""
from pathlib import Path
import subprocess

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
    """Compile <tmp>/libooz.so from the ooz checkout `src`; returns its path."""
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
