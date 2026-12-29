#!/usr/bin/env python3
"""Host test of core/target/ps5/ps5_pasid.c: builds it with tests/ps5_pasid_host.c, runs it, then mutation-checks the test.

  baseline   gcc -O1 -std=gnu11 -Wall -Wextra -Werror (plain and -DLKL_SMP=1), runs the scripted model of Sony's PASID table (exit 0 required).
  blob       the module alone compiles with the blob's freestanding flags and leaves only the firmware-table accessors and the weak per-CPU words undefined.
  image      when ~/ps5_kernel/kernel_1060.bin is readable (read-only): the unbind function, its allocator-state load and bitmap store, the pmap_release call site that gives the registry its field
             offset, and the two bind call sites (vmspace_fork, vmspace_exec) that make every guest vmspace hold a PASID still read the way ps5_pasid.h says.
  mutation   each deliberate break of the module must make the test fail (a surviving mutant fails this script).
Usage: python3 tests/ps5_pasid_host.py [--no-mutation]
"""
import json
import os
from pathlib import Path
import struct
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[1]
CC = os.environ.get('CORE_CC', 'gcc')
INC = ['-I' + str(ROOT / d) for d in ('core/include', 'core/entry', 'core/host', 'core/target/ps5', 'kernel/arch/lkl/include')]
FLAGS = ['-O1', '-std=gnu11', '-Wall', '-Wextra', '-Werror', '-DPS5_HOST_TEST=1', '-DLKL_TARGET_PS5=1', *INC, '-pthread']
BLOB = ['-O2', '-std=gnu11', '-ffreestanding', '-fno-builtin', '-fno-tree-loop-distribute-patterns', '-fno-stack-protector', '-fvisibility=hidden', '-fPIC',
        '-mno-red-zone', '-mno-mmx', '-mno-sse', '-mno-sse2', '-mno-avx', '-msoft-float', '-fno-asynchronous-unwind-tables', '-Wall', '-Wextra', '-Werror',
        '-DLKL_TARGET_PS5=1', *INC]
SRC = ROOT / 'core/target/ps5/ps5_pasid.c'
HDR = ROOT / 'core/target/ps5/ps5_pasid.h'
TEST = ROOT / 'tests/ps5_pasid_host.c'
GEN = ROOT / 'tools/ps5-fw-table-gen.py'
REG = ROOT / 'ps5/fw/registry.json'
KERNEL = Path.home() / 'ps5_kernel/kernel_1060.bin'

# (name, old text, new text): each must make the host test fail.
MUTANTS = [
    ('drop reads the field, never takes it', '__atomic_exchange_n(field, 0u, __ATOMIC_ACQ_REL)', '*field'),
    ('drop unbinds the wrong PASID', '    raw.unbind(pasid);', '    raw.unbind(pasid + 1);'),
    ('drop never unbinds', '    raw.unbind(pasid);\n', ''),
    ('drop unbinds PASID 0', '    if (pasid == 0)\n        return 0;\n', ''),
    ('drop reports nothing', '    return pasid;\n}', '    return 0;\n}'),
    ('drop without the unbind entry guard', 'if (vmspace == 0 || raw.unbind == 0)', 'if (vmspace == 0)'),
    ('drop without the vmspace guard', 'if (vmspace == 0 || raw.unbind == 0)', 'if (raw.unbind == 0)'),
    ('drop reads the pmap at the wrong place', '(char *)vmspace + PS5_PASID_VM_PMAP + PS5_PASID_PMAP_FIELD', '(char *)vmspace + PS5_PASID_PMAP_FIELD'),
    ('free: not bound is not guarded', 'if (raw.text == 0 || words == 0 || words > 8)', 'if (words == 0 || words > 8)'),
    ('free: no pointer check', '    if (!PS5_KPTR_OK(state))\n        return -1;\n', ''),
    ('free: counts the used bits as free', 'return (int)(words * 64 - used);', 'return (int)used;'),
    ('free: counts one word too few', 'for (i = 0; i < words; i++) {', 'for (i = 0; i + 1 < words; i++) {'),
    ('free: counts one word too many', 'for (i = 0; i < words; i++) {', 'for (i = 0; i <= words; i++) {'),
    ('free: wrong word stride', 'state + off + i * 8', 'state + off + i * 4'),
    ('free: wrong bitmap offset', 'state + off + i * 8', 'state + off + 8 + i * 8'),
    ('free: reads the global, not the state it points to', 'v = *(volatile pasid_u64a *)(unsigned long)(state + off + i * 8);', 'v = *(volatile pasid_u64a *)(unsigned long)(raw.text + PS5_PASID_STATE_GLOBAL + off + i * 8);'),
    ('free: counts only the low bits', 'for (; v; v &= v - 1)\n            used++;', 'used += v & 1;'),
    ('bind: wrong text base', '    raw.text = b->text;', '    raw.text = b->data;'),
    ('bind: wrong unbind entry', 'raw.unbind = (void (*)(unsigned))(unsigned long)PS5_PASID_UNBIND_TEXT(b);', 'raw.unbind = (void (*)(unsigned))(unsigned long)(b->text + PS5_PASID_STATE_GLOBAL);'),
    ('bind_raw copies nothing', '    raw = *r;', '    (void)r;'),
]

# (address, expected bytes): what ps5_pasid.h says about the image
ANCHORS = [
    (0x5201f0, '554889e541574156'),                     # sie_iommu_unbind_pasid prologue
    (0x5201fb, '4c8b25eed6ec02'),                        # mov r12, [rip + ...]: the allocator state pointer (0x33ed8f0)
    (0x520202, '4189fe'),                                # mov r14d, edi: the PASID argument
    (0x52026a, '492184cc48090600'),                      # and [r12 + rcx*8 + 0x60948], rax: clears the bit in the bitmap
    (0x8e42b0, '554889e5415741564154534889fb'),          # pmap_release prologue
    (0x8e42be, '8bbf7c020000'),                          # mov edi, [rdi + 0x27c]: the pmap's PASID field
    (0x8e42c4, '85ff7405e823bfc3ff'),                    # test edi, edi; je +5; call 0x5201f0
    (0x31dada, '488db364050000'),                        # vmspace_fork: lea rsi, [rbx + 0x564]
    (0x31dae4, 'e8d7242000'),                            # vmspace_fork: call sie_iommu_bind_pasid (0x51ffc0)
    (0x31f2da, '4881c664050000'),                        # vmspace_exec: add rsi, 0x564
    (0x31f2e1, 'e8da0c2000'),                            # vmspace_exec: call sie_iommu_bind_pasid
]


def run(cmd, **kw):
    return subprocess.run(cmd, capture_output=True, text=True, **kw)


def build_and_run(tmp, src_text, hdr_text, name, *flags):
    """Build the test over (possibly mutated) copies of the module; returns (build_ok, run_rc, output)."""
    d = tmp / name
    d.mkdir()
    (d / 'ps5_pasid.c').write_text(src_text)
    (d / 'ps5_pasid.h').write_text(hdr_text)
    exe = d / 'test'
    cmd = [CC, '-I' + str(d), *FLAGS, *flags, str(d / 'ps5_pasid.c'), str(TEST), str(ROOT / 'core/target/ps5/ps5_fw.c'), '-o', str(exe)]
    b = run(cmd)
    if b.returncode:
        return False, None, b.stderr
    r = run([str(exe), str(tmp / 'golden.bin')], timeout=120)
    return True, r.returncode, r.stdout + r.stderr


def check_blob(tmp):
    obj = tmp / 'blob.o'
    b = run([CC, *BLOB, '-c', str(SRC), '-o', str(obj)])
    if b.returncode:
        return ['blob-flag build failed: ' + b.stderr]
    nm = run(['nm', '-u', str(obj)]).stdout.split()
    undefined = set(x for x in nm if x not in ('U', 'w'))
    return [] if undefined == set(['_GLOBAL_OFFSET_TABLE_', 'ps5_fw_scalars', 'ps5_fw_text', 'ps5_risk']) else ['undefined symbols in the blob build: %s' % sorted(undefined)]


def registry_values():
    return {r['id']: int(r['value'], 16) for r in json.loads(REG.read_text())['records'] if isinstance(r['value'], str) and r['value'].startswith('0x')}


def check_image():
    if not KERNEL.exists():
        return [], 'skipped (no kernel image)'
    errs = []
    img = KERNEL.read_bytes()
    for a, want in ANCHORS:
        got = img[a:a + len(want) // 2].hex()
        if got != want:
            errs.append('%#x reads %s, expected %s' % (a, got, want))
    v = registry_values()
    # rip-relative operand of the allocator-state load, and the call targets, re-derived from the image bytes
    state = 0x5201fb + 7 + struct.unpack_from('<i', img, 0x5201fe)[0]
    if state != v['ps5.data.el_g_pasid_state']:
        errs.append('allocator state global is %#x in the image, %#x in the registry' % (state, v['ps5.data.el_g_pasid_state']))
    if 0x8e42c8 + 5 + struct.unpack_from('<i', img, 0x8e42c9)[0] != v['ps5.func.pasid_unbind']:
        errs.append('pmap_release does not call the registry unbind entry')
    if struct.unpack_from('<I', img, 0x8e42c0)[0] != v['ps5.off.pasid.pmap']:
        errs.append('pmap field offset differs from the registry')
    if struct.unpack_from('<I', img, 0x52026e)[0] != v['ps5.off.pasid.bitmap']:
        errs.append('bitmap offset differs from the registry')
    if struct.unpack_from('<I', img, 0x31dadd)[0] != 0x564 or 0x564 != v['kabi.offset.vmspace.vm_pmap'] + v['ps5.off.pasid.pmap']:
        errs.append('vmspace pasid slot (vm + 0x564) is not vm_pmap + the pmap field offset')
    for site in (0x31dae4, 0x31f2e1):
        if site + 5 + struct.unpack_from('<i', img, site + 1)[0] != 0x51ffc0:
            errs.append('bind call at %#x does not call sie_iommu_bind_pasid' % site)
    return errs, 'checked %d byte anchors, 5 derived operands' % len(ANCHORS)


def main():
    mutate = '--no-mutation' not in sys.argv[1:]
    src = SRC.read_text()
    hdr = HDR.read_text()
    errors = []
    with tempfile.TemporaryDirectory() as t:
        golden = Path(t) / 'golden.bin'
        generated = run([sys.executable, str(GEN), '--check', '--registry', str(REG), '--golden-table', str(golden)])
        if generated.returncode:
            raise AssertionError(generated.stderr)
        tmp = Path(t)
        ok, rc, out = build_and_run(tmp, src, hdr, 'base')
        print(out.strip())
        if not ok or rc != 0:
            errors.append('baseline failed (build_ok=%s rc=%s)' % (ok, rc))
        ok, rc, out = build_and_run(tmp, src, hdr, 'smp', '-DLKL_SMP=1')
        print(out.strip())
        if not ok or rc != 0:
            errors.append('SMP baseline failed (build_ok=%s rc=%s)' % (ok, rc))
        errors += check_blob(tmp)
        ierr, note = check_image()
        errors += ierr
        print('image cross-check: ' + note)
        if mutate and not errors:
            survived = []
            for i, (name, old, new) in enumerate(MUTANTS):
                if src.count(old) != 1:
                    errors.append('mutant %r: pattern occurs %d times' % (name, src.count(old)))
                    continue
                ok, rc, out = build_and_run(tmp, src.replace(old, new), hdr, 'm%d' % i)
                killed = ok and rc != 0          # a mutant that merely fails to compile proves nothing about the test
                print('mutant %-58s %s' % (name, 'killed' if killed else ('BUILD ERROR' if not ok else 'SURVIVED')))
                if not killed:
                    survived.append(name)
            if survived:
                errors.append('surviving mutants: %s' % survived)
            else:
                print('%d/%d mutants killed' % (len(MUTANTS), len(MUTANTS)))
    for e in errors:
        print('ERROR: ' + e)
    print('PASS' if not errors else 'FAIL')
    return 1 if errors else 0


if __name__ == '__main__':
    sys.exit(main())
