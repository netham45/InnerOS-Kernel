#!/usr/bin/env python3
"""Build and run tests/core_mem_host.c (core/target/ps5/ps5_mem.h against byte-loop references), plain and under ASan+UBSan, and the mutants that must fail."""
import os, subprocess, sys, tempfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
OUT = os.path.join(ROOT, 'build', 'core-mem-host')
HDR = os.path.join(ROOT, 'core/target/ps5/ps5_mem.h')

MUTANTS = [
    ('memcpy tail off by one', 'lkl_mem_copy_small(d, s, n);            /* the remaining 0..32 bytes', 'lkl_mem_copy_small(d, s, n ? n - 1 : 0);            /* the remaining 0..32 bytes'),
    ('rep path copies one byte short', '__asm__ __volatile__("rep movsb" : "+D"(d), "+S"(s), "+c"(n)', 'n = n - 1; __asm__ __volatile__("rep movsb" : "+D"(d), "+S"(s), "+c"(n)'),
    ('memset big path one byte short', 'unsigned long cnt = n;', 'unsigned long cnt = n - 1;'),
    ('backward move walks forward', 'if ((unsigned long)dest - (unsigned long)src >= n)\n        lkl_mem_copy_fwd', 'if (1)\n        lkl_mem_copy_fwd'),
    ('memset tail missing', '        end -= 32;\n', '        end -= 40;\n'),
    ('small copy stores before loads', 'unsigned long long a0 = *(const lkl_mem_q *)s, a1 = *(const lkl_mem_q *)(s + 8), a2 = *(const lkl_mem_q *)(s + 16), a3 = *(const lkl_mem_q *)(s + 24);\n        unsigned long long b0', 'unsigned long long a0 = *(const lkl_mem_q *)s, a1 = *(const lkl_mem_q *)(s + 8), a2 = *(const lkl_mem_q *)(s + 16), a3 = *(const lkl_mem_q *)(s + 24);\n        *(lkl_mem_q *)d = a0;\n        unsigned long long b0'),
    ('loop threshold writes past', 'while (n > 32) {\n        lkl_mem_copy32(d, s);', 'while (n > 30) {\n        lkl_mem_copy32(d, s);'),
]


def build(extra, header=HDR, out='plain'):
    os.makedirs(OUT, exist_ok=True)
    exe = os.path.join(OUT, 'core_mem_host_' + out)
    cmd = ['gcc', '-std=gnu11', '-O2', '-g', '-Wall', '-Wextra', '-fno-builtin', '-I' + os.path.dirname(header), *extra, os.path.join(ROOT, 'tests/core_mem_host.c'), '-o', exe]
    subprocess.run(cmd, check=True)
    return exe


def run(exe):
    r = subprocess.run([exe], capture_output=True, text=True, timeout=600)
    return r.returncode, r.stdout.strip().splitlines()[-1:] , r.stderr.strip().splitlines()[-3:]


def main():
    ok = True
    for name, extra in (('plain', []), ('asan', ['-fsanitize=address,undefined', '-fno-sanitize=alignment'])):
        rc, out, err = run(build(extra, out=name))
        print(name, rc, out, err)
        ok &= rc == 0
    src = open(HDR).read()
    with tempfile.TemporaryDirectory(dir=OUT) as d:      # the mutant harness itself must build and pass with the UNMODIFIED header (a missing include would make every mutant "killed")
        open(os.path.join(d, 'ps5_mem.h'), 'w').write(src)
        rc, out, err = run(build(['-fsanitize=address'], os.path.join(d, 'ps5_mem.h'), 'unmutated'))
        print('unmutated harness', rc, out)
        ok &= rc == 0
    for i, (name, a, b) in enumerate(MUTANTS):
        if src.count(a) != 1:
            print('MUTANT PATTERN MISSING', name)
            ok = False
            continue
        with tempfile.TemporaryDirectory(dir=OUT) as d:
            open(os.path.join(d, 'ps5_mem.h'), 'w').write(src.replace(a, b))
            try:
                rc, out, err = run(build(['-fsanitize=address'], os.path.join(d, 'ps5_mem.h'), 'mut%d' % i))
            except subprocess.CalledProcessError:
                rc = 99
            killed = rc != 0
            print('mutant', 'killed' if killed else 'SURVIVED', name)
            ok &= killed
    return 0 if ok else 1


if __name__ == '__main__':
    sys.exit(main())
