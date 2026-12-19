#!/usr/bin/env python3
"""Host test of the PS5 hardware decompression experiment (core/target/ps5/ps5_hwdecomp*.{c,h}, docs/PS5_HWDECOMP.md).

* builds tests/ps5_hwdecomp_host.c (the framing, the size table, the driver and its bounds against a software model of the engine) with the real library source,
* with a SOFTWARE Kraken decoder and the user's LOCAL sample file when both are available (the engine model, the digests of the samples): PS5_HWDECOMP_SAMPLES = the file tools/ps5-hwdecomp-samples.py made from the
  user's own installed game (NEVER committed: no game data is in this repository), and OOZ_LIB = a shared library exporting `int ooz_decompress(const uint8_t *src, size_t n, uint8_t *dst, size_t dn)`, or
  OOZ_SRC = a checkout of github.com/powzix/ooz (GPL, so not vendored; tools/ps5_hwdecomp_ooz.py builds it).  Without them only what needs neither runs (SHA-256, framing, the sample file parser, on synthetic
  blocks) and the test says the engine model was skipped;
* compares hd_sha256 of every block of the sample file with hashlib;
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
sys.path.insert(0, str(ROOT / 'tools'))
from ps5_hwdecomp_ooz import build_ooz  # noqa: E402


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
        assert undefined == {'hd_experiment', 'hd_samples_parse', 'lkl_core_host_ops', 'lkl_core_imports', 'lkl_core_kabi', 'lkl_host_wait_ms', 'lkl_keep', 'lkl_printf', 'ps5_fw'}, undefined
        lib_obj = tmp / 'lib.o'
        subprocess.run(['gcc', '-O1', '-std=gnu11', '-fno-builtin', '-fno-stack-protector', '-fvisibility=hidden', '-Wall', '-Wextra', '-Werror', '-Icore/target/ps5_hwdecomp', '-c', 'core/target/ps5_hwdecomp/ps5_hwdecomp_lib.c',
                        '-o', str(lib_obj)], check=True, cwd=ROOT)
        undefined = {l.split()[-1] for l in subprocess.run(['nm', str(lib_obj)], check=True, capture_output=True, text=True).stdout.splitlines() if ' U ' in l}
        assert not undefined, 'the library must need no libc: %s' % undefined
        samples_path = os.environ.get('PS5_HWDECOMP_SAMPLES', '')
        run = subprocess.run([str(exe), lib or '', samples_path], capture_output=True, text=True)
        assert run.returncode == 0, run.stderr + run.stdout
        out = run.stdout
        assert 'hwdecomp host: OK' in out, out
        if not (lib and samples_path):
            print('NOTE: the engine model was SKIPPED (set PS5_HWDECOMP_SAMPLES to a local sample file and OOZ_LIB or OOZ_SRC to a software Kraken decoder)')
        if samples_path:
            # hd_sha256 against hashlib on the blocks of the local file, parsed here independently of the C parser
            raw = Path(samples_path).read_bytes()
            count = int.from_bytes(raw[8:12], 'little')
            off = 16 + 48 * count
            want = {}
            for k in range(count):
                blen = int.from_bytes(raw[16 + 48 * k:20 + 48 * k], 'little')
                want[k] = hashlib.sha256(raw[off:off + blen]).hexdigest()
                off += blen
            assert off == len(raw)
            got = {int(m.group(1)): m.group(2) for m in re.finditer(r'blocksha (\d+) ([0-9a-f]{64})', run.stdout)}
            assert got == want, (got, want)

    # no game data in the repository: the experiment reads the user's own local file at run time
    assert not (ROOT / 'core/target/ps5_hwdecomp/ps5_hwdecomp_samples.h').exists()
    tracked = subprocess.run(['git', 'ls-files', 'core/target/ps5_hwdecomp', 'tools', 'tests', 'docs'], cwd=ROOT, capture_output=True, text=True).stdout.split()
    for rel in tracked:
        f = ROOT / rel
        if f.is_file() and 'hwdecomp' in rel:
            assert not f.read_bytes().startswith(b'HWDS0001'), '%s is a sample file: game data must not be committed' % rel
            assert f.stat().st_size < 200000, '%s is large: no game data in this repository' % rel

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
