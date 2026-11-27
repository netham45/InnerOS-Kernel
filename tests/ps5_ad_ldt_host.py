#!/usr/bin/env python3
"""Host test of core/target/ps5/ps5_ad_ldt.c (package ldt): builds it with tests/ps5_ad_ldt_host.c, runs it, then mutation-checks the test.

  baseline   gcc -O1 -std=gnu11 -Wall -Wextra -Werror, runs the model of the Sony entries (exit 0 required).
  blob flags the adapter alone compiles with the blob's freestanding flags and leaves nothing undefined.
  doc        every raw offset of the header appears in docs/ps5_ad/ldt.md.
  image      when ~/ps5_kernel/kernel_1060.bin is readable (read-only and capstone present), the instruction facts of both Sony entries, critical_enter/exit
             and the cpu_switch descriptor writers match (a deviation fails).
  mutation   each deliberate break of the adapter must make the test fail (a surviving mutant fails this script).
Usage: python3 tests/ps5_ad_ldt_host.py [--no-mutation]
"""
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[1]
CC = os.environ.get('CORE_CC', 'gcc')
INC = ['-I' + str(ROOT / d) for d in ('core/include', 'core/entry', 'core/host', 'core/target/ps5', 'kernel/arch/lkl/include')]
FLAGS = ['-O1', '-std=gnu11', '-Wall', '-Wextra', '-Werror', '-DPS5_HOST_TEST=1', '-DLKL_TARGET_PS5=1', *INC]
BLOB = ['-O2', '-std=gnu11', '-ffreestanding', '-fno-builtin', '-fno-tree-loop-distribute-patterns', '-fno-stack-protector', '-fvisibility=hidden', '-fPIC',
        '-mno-red-zone', '-mno-mmx', '-mno-sse', '-mno-sse2', '-mno-avx', '-msoft-float', '-fno-asynchronous-unwind-tables', '-Wall', '-Wextra', '-Werror',
        '-DLKL_TARGET_PS5=1', *INC]
SRC = ROOT / 'core/target/ps5/ps5_ad_ldt.c'
HDR = ROOT / 'core/target/ps5/ps5_ad_ldt.h'
TEST = ROOT / 'tests/ps5_ad_ldt_host.c'
DOC = ROOT / 'docs/ps5_ad/ldt.md'
KERNEL = Path.home() / 'ps5_kernel/kernel_1060.bin'

# (name, which file, old text, new text): each `old` must occur exactly once.
MUTANTS = [
    ('alloc raw offset', 'h', '#define PS5_LDT_RAW_ALLOC       0x4b9390ull', '#define PS5_LDT_RAW_ALLOC       0x4b9391ull'),
    ('store raw offset', 'h', '#define PS5_LDT_RAW_STORE       0x4b9620ull', '#define PS5_LDT_RAW_STORE       0x4b9628ull'),
    ('dt_lock offset', 'h', '#define PS5_LDT_RAW_DT_LOCK     0x3a1c2f0ull', '#define PS5_LDT_RAW_DT_LOCK     0x3a1c2f8ull'),
    ('max_ldt offset', 'h', '#define PS5_LDT_RAW_MAX_LDT     0x1aa2018ull', '#define PS5_LDT_RAW_MAX_LDT     0x1aa201cull'),
    ('mutex swap', 'c', 'raw.mtx_lock = (void (*)(void *, int, const char *, int))(b->text + PS5_LDT_RAW_MTX_LOCK);', 'raw.mtx_lock = (void (*)(void *, int, const char *, int))(b->text + PS5_LDT_RAW_MTX_UNLOCK);'),
    ('td->proc offset', 'h', '#define PS5_LDT_TD_PROC         0x8u', '#define PS5_LDT_TD_PROC         0x10u'),
    ('pcb flag value', 'h', '#define PS5_LDT_PCBF_FULL_IRET  1u', '#define PS5_LDT_PCBF_FULL_IRET  2u'),
    ('pcb flags offset', 'h', '#define PS5_LDT_PCB_FLAGS       0x100u', '#define PS5_LDT_PCB_FLAGS       0x104u'),
    ('no FULL_IRET', 'c', '    __atomic_fetch_or((ps5_u32 *)((char *)pcb + PS5_LDT_PCB_FLAGS), PS5_LDT_PCBF_FULL_IRET, __ATOMIC_SEQ_CST);', '    (void)pcb;'),
    ('no range check on start', 'c', 'start >= max || num > max - start', 'num > max - start'),
    ('no range check on num', 'c', '|| num > max - start', '|| 0'),
    ('empty range accepted', 'c', 'descs == 0 || num == 0 ||', 'descs == 0 ||'),
    ('stale max (not the live value)', 'c', '    max = (ps5_u32)*raw.max_ldt;', '    max = 1024;'),
    ('system types accepted', 'c', '    if (type < 16)\n        return PS5_LDT_EACCES;', '    if (0)\n        return PS5_LDT_EACCES;'),
    ('system-null checked for DPL', 'c', '    if (type == 0)\n        return 0;', '    if (0)\n        return 0;'),
    ('conforming code may be not present', 'c', '    if (type >= 28 && p == 0)', '    if (0)'),
    ('conforming threshold off by one', 'c', 'if (type >= 28 && p == 0)', 'if (type >= 29 && p == 0)'),
    ('DPL not checked', 'c', '    if (p != 0 && dpl != 3)', '    if (0)'),
    ('DPL checked when not present', 'c', '    if (p != 0 && dpl != 3)', '    if (dpl != 3)'),
    ('validation loop stops early', 'c', '    for (i = 0; i < num; i++)\n        if ((err = check(descs[i])) != 0) {', '    for (i = 0; i + 1 < num; i++)\n        if ((err = check(descs[i])) != 0) {'),
    ('no dt_lock', 'c', '    raw.mtx_lock(raw.dt_lock, 0, 0, 0);\n', ''),
    ('dt_lock leaked on alloc failure', 'c', '    if (raw.alloc(proc, 0) == 0) {                          /* dt_lock is held again on return, also on failure */\n        raw.mtx_unlock(raw.dt_lock, 0, 0, 0);', '    if (raw.alloc(proc, 0) == 0) {\n'),
    ('alloc forced', 'c', 'raw.alloc(proc, 0)', 'raw.alloc(proc, 1)'),
    ('alloc failure not ENOMEM', 'c', '        return PS5_LDT_ENOMEM;', '        return 0;'),
    ('null fix-up dropped', 'c', '                chunk[k] &= ~(1ull << 47);', '                (void)k;'),
    ('null fix-up on every entry', 'c', '            if (((chunk[k] >> 40) & 0x1f) == 0)\n', '            if (1)\n'),
    ('chunk start wrong', 'c', 'raw.store(td, (int)(start + i), (int)n, chunk)', 'raw.store(td, (int)start, (int)n, chunk)'),
    ('chunk size wrong', 'h', '#define PS5_LDT_CHUNK           64u', '#define PS5_LDT_CHUNK           63u'),
    ('chunk copy from the wrong index', 'c', 'chunk[k] = descs[i + k];', 'chunk[k] = descs[k];'),
    ('store error ignored', 'c', '        if (err != 0)\n            break;', '        err = 0;'),
    ('unlock missing', 'c', '    raw.mtx_unlock(raw.dt_lock, 0, 0, 0);\n    return err;', '    return err;'),
    ('install ignores the alloc prologue', 'c', 'if (prologue_ok((const void *)raw.alloc, alloc_pro) &&', 'if (1 &&'),
    ('install ignores the store prologue', 'c', '&& prologue_ok((const void *)raw.store, store_pro))', '&& 1)'),
    ('prologue check one byte short', 'c', 'for (i = 0; i < PS5_LDT_PROLOGUE_LEN; i++)', 'for (i = 0; i + 1 < PS5_LDT_PROLOGUE_LEN; i++)'),
    ('EACCES value', 'h', '#define PS5_LDT_EACCES          13', '#define PS5_LDT_EACCES          1'),
    ('EINVAL value', 'h', '#define PS5_LDT_EINVAL          22', '#define PS5_LDT_EINVAL          21'),
]

# production build (PS5_LDT_VERIFY_PROLOGUE=0, text mapped PROT_NONE in the test): each of these must fail it
PROD_MUTANTS = [
    ('production default reads the text', 'h', '#define PS5_LDT_VERIFY_PROLOGUE 0', '#define PS5_LDT_VERIFY_PROLOGUE 1'),
    ('production install leaves the slot NULL', 'c', '{\n    *(ps5_u64a *)&imp->ldt_set = (ps5_u64)ps5_ki_ldt_set;\n}\n#endif', '{\n    (void)imp;\n}\n#endif'),
]

# (raw address, "mnemonic operands" as capstone prints them)
FACTS = [
    (0x4b9390, 'push rbp'), (0x4b93a8, 'mov r15d, esi'), (0x4b93be, 'lea r12, [rip + 0x3562f2b]'), (0x4b93ce, 'call 0x4ef1d0'), (0x4b93f0, 'movsxd rsi, dword ptr [rip + 0x15e8c21]'),
    (0x4b9415, 'movsxd rax, dword ptr [rip + 0x15e8bfc]'), (0x4b943f, 'call 0x4eec40'), (0x4b9444, 'mov r12, qword ptr [rbx + 0xb48]'), (0x4b944b, 'test r15d, r15d'),
    (0x4b94fa, 'mov qword ptr [rbx + 0xb48], r14'), (0x4b9501, 'mov rax, qword ptr gs:[0]'), (0x4b950a, 'cmp qword ptr [rax + 8], rbx'), (0x4b9510, 'call 0x6bd160'),
    (0x4b9515, 'mov rax, qword ptr gs:[0x7c8]'), (0x4b9525, 'mov qword ptr [rax], rcx'), (0x4b952c, 'mov ax, 0x58'), (0x4b9530, 'lldt ax'), (0x4b9533, 'call 0x6bd180'),
    (0x4b9541, 'mov r14, qword ptr [rbx + 0xb48]'), (0x4b9548, 'test r14, r14'),
    (0x4b9620, 'push rbp'), (0x4b9624, 'mov rax, qword ptr [rdi + 8]'), (0x4b9639, 'mov rax, qword ptr [rax + 0xb48]'), (0x4b9640, 'add rsi, qword ptr [rax]'),
    (0x4b9643, 'call 0x28ed50'), (0x4b9648, 'xor eax, eax'),
]
# data facts: (raw offset, bytes)
DATA = [(0x1aa2018, bytes.fromhex('00040000')), (0x3a1c2f0, bytes.fromhex('0400000000000000'))]


def build_run(srcdir, tmp, tag, verify=True):
    """verify=True: the test-only prologue gate (-DPS5_LDT_VERIFY_PROLOGUE=1); False: no define = exactly what the blob build compiles (install unconditional, Sony text never read)."""
    exe = tmp / tag
    cmd = [CC, *FLAGS, *(['-DPS5_LDT_VERIFY_PROLOGUE=1'] if verify else []), '-I' + str(srcdir), str(srcdir / 'ps5_ad_ldt.c'), str(TEST), '-o', str(exe)]
    build = subprocess.run(cmd, capture_output=True, text=True)
    if build.returncode:
        return 'build', build.stderr
    run = subprocess.run([str(exe)], capture_output=True, text=True, timeout=60)
    return ('pass' if run.returncode == 0 else 'fail'), run.stdout + run.stderr


def image_check(kernel):
    try:
        import capstone
    except ImportError:
        print('image: SKIP (capstone missing)')
        return []
    data = Path(kernel).read_bytes()
    md = capstone.Cs(capstone.CS_ARCH_X86, capstone.CS_MODE_64)
    bad = []
    for addr, want in FACTS:
        got = '?'
        for i in md.disasm(data[addr:addr + 16], addr):
            got = f'{i.mnemonic} {i.op_str}'.strip()
            break
        if got != want:
            bad.append(f'{addr:#x}: {got!r}, expected {want!r}')
    for off, want in DATA:
        if data[off:off + len(want)] != want:
            bad.append(f'data {off:#x}: {data[off:off + len(want)].hex()}, expected {want.hex()}')
    for a, want in ((0x4b9390, '554889e541574156'), (0x4b9620, '554889e5488b4708')):
        if data[a:a + 8] != bytes.fromhex(want):
            bad.append(f'{a:#x}: prologue bytes differ from the header')
    return bad


def main():
    mutate = '--no-mutation' not in sys.argv
    tmp = Path(tempfile.mkdtemp(prefix='ps5adldt-'))
    try:
        state, out = build_run(SRC.parent, tmp, 'real')
        print('real adapter:', state)
        print(out.strip())
        if state != 'pass':
            return 1
        state, out = build_run(SRC.parent, tmp, 'prod', verify=False)
        print('production adapter (no text read):', state)
        print(out.strip())
        if state != 'pass':
            return 1
        b = subprocess.run([CC, *BLOB, '-c', str(SRC), '-o', str(tmp / 'blob.o')], capture_output=True, text=True)
        if b.returncode:
            print('blob flags: build FAILED\n' + b.stderr)
            return 1
        und = subprocess.run(['nm', '-u', str(tmp / 'blob.o')], capture_output=True, text=True).stdout.split()
        und = [s for s in und if s not in ('U',)]
        print('blob flags: undefined symbols:', und or 'none')
        if und:
            return 1
        doc = DOC.read_text()
        hdr = HDR.read_text()
        for off in ('0x4b9390', '0x4b9620', '0x3a1c2f0', '0x1aa2018'):
            if off not in doc or off not in hdr:
                print(f'doc: {off} missing from the header or docs/ps5_ad/ldt.md')
                return 1
        print('doc: raw offsets present')
        if KERNEL.exists():
            bad = image_check(KERNEL)
            for x in bad:
                print('image deviation:', x)
            print(f'image: {len(FACTS)} instruction facts + 2 prologues, {len(bad)} deviations')
            if bad:
                return 1
            if mutate:
                chunk = bytearray(KERNEL.read_bytes())
                try:
                    import capstone  # noqa: F401
                    for addr in (0x4b9530, 0x4b9444 + 3, 0x4b9640 + 1, 0x4b9390 + 5, 0x1aa2018):
                        m = bytearray(chunk)
                        m[addr] ^= 0x01
                        mp = tmp / 'img.bin'
                        mp.write_bytes(bytes(m))
                        if not image_check(mp):
                            print(f'image byte {addr:#x} flip SURVIVED')
                            return 1
                    print('image: 5 byte flips killed')
                except ImportError:
                    pass
        else:
            print('image: SKIP (no kernel_1060.bin)')
        if not mutate:
            return 0
        survivors = []
        for n, (name, which, old, new) in enumerate(MUTANTS):
            d = tmp / f'm{n}'
            d.mkdir()
            shutil.copy(SRC, d / 'ps5_ad_ldt.c')
            shutil.copy(HDR, d / 'ps5_ad_ldt.h')
            f = d / ('ps5_ad_ldt.c' if which == 'c' else 'ps5_ad_ldt.h')
            text = f.read_text()
            if text.count(old) != 1:
                print(f'mutation {n} ({name}): pattern matches {text.count(old)} times')
                return 1
            f.write_text(text.replace(old, new))
            state, _ = build_run(d, tmp, f'exe{n}')
            print(f'mutant {n:2d} {name}: {"killed (" + state + ")" if state != "pass" else "SURVIVED"}')
            if state == 'pass':
                survivors.append(name)
        for n, (name, which, old, new) in enumerate(PROD_MUTANTS):
            d = tmp / f'p{n}'
            d.mkdir()
            shutil.copy(SRC, d / 'ps5_ad_ldt.c')
            shutil.copy(HDR, d / 'ps5_ad_ldt.h')
            f = d / ('ps5_ad_ldt.c' if which == 'c' else 'ps5_ad_ldt.h')
            text = f.read_text()
            if text.count(old) != 1:
                print(f'production mutation {n} ({name}): pattern matches {text.count(old)} times')
                return 1
            f.write_text(text.replace(old, new))
            state, _ = build_run(d, tmp, f'pexe{n}', verify=False)
            print(f'prod mutant {n} {name}: {"killed (" + state + ")" if state != "pass" else "SURVIVED"}')
            if state == 'pass':
                survivors.append(name)
        total = len(MUTANTS) + len(PROD_MUTANTS)
        print(f'{total - len(survivors)}/{total} mutants killed')
        return 1 if survivors else 0
    finally:
        shutil.rmtree(tmp, ignore_errors=True)


if __name__ == '__main__':
    sys.exit(main())
