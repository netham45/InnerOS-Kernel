#!/usr/bin/env python3
"""Host test of core/target/ps5/ps5_ad_gdt.c (package gdt): builds it with tests/ps5_ad_gdt_host.c, runs it, then mutation-checks the test.

  baseline   gcc -O1 -std=gnu11 -Wall -Wextra -Werror, runs the model of the Sony entries (exit 0 required).
  blob flags the adapter alone compiles with the blob's freestanding flags and leaves nothing undefined.
  doc        every raw offset of the header appears in docs/ps5_ad/gdt.md.
  image      when ~/ps5_kernel/kernel_1060.bin is readable (read-only and capstone present), the instruction facts of both Sony entries, critical_enter/exit
             and the cpu_switch descriptor writers match (a deviation fails).
  mutation   each deliberate break of the adapter must make the test fail (a surviving mutant fails this script).
Usage: python3 tests/ps5_ad_gdt_host.py [--no-mutation]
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
SRC = ROOT / 'core/target/ps5/ps5_ad_gdt.c'
HDR = ROOT / 'core/target/ps5/ps5_ad_gdt.h'
TEST = ROOT / 'tests/ps5_ad_gdt_host.c'
DOC = ROOT / 'docs/ps5_ad/gdt.md'
KERNEL = Path.home() / 'ps5_kernel/kernel_1060.bin'

# (name, which file, old text, new text): each `old` must occur exactly once.
MUTANTS = [
    ('fsbase raw offset', 'h', '#define PS5_GDT_RAW_UPDATE_FSBASE 0x4b8cf0ull', '#define PS5_GDT_RAW_UPDATE_FSBASE 0x4b8c80ull'),
    ('gsbase raw offset', 'h', '#define PS5_GDT_RAW_UPDATE_GSBASE 0x4b8c80ull', '#define PS5_GDT_RAW_UPDATE_GSBASE 0x4b8cf1ull'),
    ('bind swaps fs/gs', 'c', 'raw.update_fsbase = (void (*)(void *, ps5_u32))(b->text + PS5_GDT_RAW_UPDATE_FSBASE);', 'raw.update_fsbase = (void (*)(void *, ps5_u32))(b->text + PS5_GDT_RAW_UPDATE_GSBASE);'),
    ('fs adapter calls the gs entry', 'c', '    PS5_STAT_INC(stats.fs_calls);\n    raw.update_fsbase(td, base);', '    PS5_STAT_INC(stats.fs_calls);\n    raw.update_gsbase(td, base);'),
    ('gs adapter calls the fs entry', 'c', '    PS5_STAT_INC(stats.gs_calls);\n    raw.update_gsbase(td, base);', '    PS5_STAT_INC(stats.gs_calls);\n    raw.update_fsbase(td, base);'),
    ('fs adapter drops the base', 'c', 'raw.update_fsbase(td, base);', 'raw.update_fsbase(td, base >> 1);'),
    ('gs adapter changes the base', 'c', 'raw.update_gsbase(td, base);', 'raw.update_gsbase(td, base + 1);'),
    ('fs NULL thread not refused', 'c', '    if (td == 0) {\n        PS5_STAT_INC(stats.refused);\n        return;\n    }\n    PS5_STAT_INC(stats.fs_calls);', '    PS5_STAT_INC(stats.fs_calls);'),
    ('gs NULL thread not refused', 'c', '    if (td == 0) {\n        PS5_STAT_INC(stats.refused);\n        return;\n    }\n    PS5_STAT_INC(stats.gs_calls);', '    PS5_STAT_INC(stats.gs_calls);'),
    ('refusal not counted', 'c', '        PS5_STAT_INC(stats.refused);\n        return;\n    }\n    PS5_STAT_INC(stats.fs_calls);', '        return;\n    }\n    PS5_STAT_INC(stats.fs_calls);'),
    ('install ignores the fs prologue', 'c', 'if (prologue_ok((const void *)raw.update_fsbase))', 'if (1)'),
    ('install ignores the gs prologue', 'c', 'if (prologue_ok((const void *)raw.update_gsbase))', 'if (1)'),
    ('prologue check one byte short', 'c', 'for (i = 0; i < PS5_GDT_PROLOGUE_LEN; i++)', 'for (i = 0; i < PS5_GDT_PROLOGUE_LEN - 1; i++)'),
    ('prologue byte wrong', 'h', '0x48, 0x39, 0xf8, 0x74, 0x01 }', '0x48, 0x39, 0xf8, 0x75, 0x01 }'),
    ('install swaps the slots', 'c', '    if (prologue_ok((const void *)raw.update_fsbase))\n        *(ps5_u64a *)&imp->update_gdt_fsbase = (ps5_u64)ps5_ki_update_gdt_fsbase;', '    if (prologue_ok((const void *)raw.update_fsbase))\n        *(ps5_u64a *)&imp->update_gdt_fsbase = (ps5_u64)ps5_ki_update_gdt_gsbase;'),
]

# production build (PS5_GDT_VERIFY_PROLOGUE=0, text mapped PROT_NONE in the test): each of these must fail it
PROD_MUTANTS = [
    ('production default reads the text', 'h', '#define PS5_GDT_VERIFY_PROLOGUE 0', '#define PS5_GDT_VERIFY_PROLOGUE 1'),
    ('production install swaps the slots', 'c', '    PS5_STAT_SET(stats.prologue_mismatch, 0);\n    *(ps5_u64a *)&imp->update_gdt_fsbase = (ps5_u64)ps5_ki_update_gdt_fsbase;', '    PS5_STAT_SET(stats.prologue_mismatch, 0);\n    *(ps5_u64a *)&imp->update_gdt_fsbase = (ps5_u64)ps5_ki_update_gdt_gsbase;'),
    ('production install drops the gs slot', 'c', '    *(ps5_u64a *)&imp->update_gdt_gsbase = (ps5_u64)ps5_ki_update_gdt_gsbase;\n}\n#endif', '}\n#endif'),
]

# (raw address, "mnemonic operands" as capstone prints them)
FACTS = []
for base, desc in ((0x4b8cf0, 0x7b8), (0x4b8c80, 0x7c0)):
    FACTS += [(base, 'mov rax, qword ptr gs:[0]'), (base + 9, 'cmp rax, rdi'), (base + 12, 'je %#x' % (base + 15)), (base + 14, 'ret'),
              (base + 15, 'push rbp'), (base + 16, 'mov rbp, rsp'), (base + 19, 'push rbx'), (base + 20, 'push rax'),
              (base + 21, 'mov rax, qword ptr [rdi + 0x3f8]'), (base + 28, 'or dword ptr [rax + 0x100], 1'), (base + 35, 'mov ebx, esi'),
              (base + 37, 'call 0x6bd160'), (base + 42, 'mov rax, qword ptr gs:[%#x]' % desc),
              (base + 51, 'movabs rdx, 0xffff000000ffff'), (base + 61, 'and rdx, qword ptr [rax]'), (base + 64, 'mov ecx, ebx'), (base + 66, 'shr ebx, 0x18'),
              (base + 69, 'and ecx, 0xffffff'), (base + 75, 'shl rbx, 0x38'), (base + 79, 'shl rcx, 0x10'), (base + 83, 'or rdx, rcx'), (base + 86, 'or rbx, rdx'),
              (base + 89, 'mov qword ptr [rax], rbx'), (base + 92, 'add rsp, 8'), (base + 96, 'pop rbx'), (base + 97, 'pop rbp'), (base + 98, 'jmp 0x6bd180')]
FACTS += [(0x6bd160, 'push rbp'), (0x6bd164, 'mov rax, qword ptr gs:[0]'), (0x6bd16d, 'inc dword ptr [rax + 0x47c]'),
          # cpu_switch writes the same two descriptors from pcb_fsbase / pcb_gsbase
          (0x24b4c7, 'mov eax, dword ptr [r8 + 0x40]'), (0x24b4cb, 'mov rdx, qword ptr gs:[0x7b8]'), (0x24b4e4, 'mov eax, dword ptr [r8 + 0x48]'),
          (0x24b4e8, 'mov rdx, qword ptr gs:[0x7c0]')]


def build_run(srcdir, tmp, tag, verify=True):
    """verify=True: the test-only prologue gate (-DPS5_GDT_VERIFY_PROLOGUE=1); False: no define = exactly what the blob build compiles (install unconditional, Sony text never read)."""
    exe = tmp / tag
    cmd = [CC, *FLAGS, *(['-DPS5_GDT_VERIFY_PROLOGUE=1'] if verify else []), '-I' + str(srcdir), str(srcdir / 'ps5_ad_gdt.c'), str(TEST), '-o', str(exe)]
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
    pro = bytes.fromhex('65488b0425000000004839f87401')
    for a in (0x4b8cf0, 0x4b8c80):
        if data[a:a + 14] != pro:
            bad.append(f'{a:#x}: prologue bytes differ from PS5_GDT_PROLOGUE_BYTES')
    return bad


def main():
    mutate = '--no-mutation' not in sys.argv
    tmp = Path(tempfile.mkdtemp(prefix='ps5adgdt-'))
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
        for off in ('0x4b8cf0', '0x4b8c80'):
            if off not in doc or off not in hdr:
                print(f'doc: {off} missing from the header or docs/ps5_ad/gdt.md')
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
                chunk = bytearray(KERNEL.read_bytes()[:0xd00000])
                try:
                    import capstone  # noqa: F401
                    for addr in (0x4b8d1a + 5, 0x4b8cca, 0x4b8cb3 + 4, 0x4b8c9c + 4, 0x4b8cf0 + 13):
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
            shutil.copy(SRC, d / 'ps5_ad_gdt.c')
            shutil.copy(HDR, d / 'ps5_ad_gdt.h')
            f = d / ('ps5_ad_gdt.c' if which == 'c' else 'ps5_ad_gdt.h')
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
            shutil.copy(SRC, d / 'ps5_ad_gdt.c')
            shutil.copy(HDR, d / 'ps5_ad_gdt.h')
            f = d / ('ps5_ad_gdt.c' if which == 'c' else 'ps5_ad_gdt.h')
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
