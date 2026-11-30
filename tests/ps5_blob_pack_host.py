#!/usr/bin/env python3
"""Host tests of the PS5 core container (core/build/ps5_container.py, pack.py --ps5-container).

Offline, no console.  Three layers:
  1. synthetic core images: the packer's segment plan, the loader validator rules (ps5/loader_blob.py = host port of
     phase3_blob_validate) on good and mutated containers, and the extra core rules (relocation targets only in writable
     segments, entries in executable segments, 64 MiB shape);
  2. the same containers against the loader's REAL C validator and the REAL loader option-A permission function
     (tests/ps5_loader_blob_ref.c, tests/ps5_loader_perm_ref.c compiled from the user's tree, read only);
  3. a real packed core (`--container PATH`, default: the newest build/ps5core-*/lkl-core-ps5.blob): header, segments,
     permission runs, shim bytes.  Absent = reported as skipped, never as passed.
Writes a JSON record when given an output path; exit 0 only when everything run passed.
"""
import argparse
import json
import os
from pathlib import Path
import struct
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'core/build'))
sys.path.insert(0, str(ROOT / 'ps5'))
import loader_blob as lb  # noqa: E402
import ps5_container as pc  # noqa: E402

LOADER = Path.home() / 'ps5_module_loader'
PATCH30 = ROOT / 'ps5/loader-patches/standalone-30-segment-permissions.patch'

FAILURES = []
CHECKS = [0]


def check(cond, message):
    CHECKS[0] += 1
    if not cond:
        FAILURES.append(message)
        print('FAIL', message)


def synthetic():
    """A core-shaped image: header+keep (RW) | text (RX) | data+pristine+relocs (RW) | bss."""
    fields = dict(text_off=0x3000, data_off=0x8000, image_size=0xa4c0, bss_off=0xb000, total_size=0xd000)
    blob = bytearray(os.urandom(fields['image_size']))
    # targets in the header/keep page, in .rodata (the Linux const pointer tables: RW in the PS5 layout) and in .data
    relocs = [(0x8010, 'k', 0, 0x1234), (0x8ff8, 'k', 0, 0x20), (0x9000, 'k', 0, 0x30), (0x200, 'k', 0, 0x40), (0x6100, 'k', 0, 0x50)]
    return fields, bytes(blob), relocs


CODE_END = 0x6000       # synthetic page-aligned end of .text


def resign(data):
    data[96:128] = bytes(32)
    data[96:128] = lb.blob_digest(bytes(data))
    return bytes(data)


def test_plan_and_validator():
    fields, blob, relocs = synthetic()
    segs = pc.segments(fields, CODE_END)
    check(segs == [(0, 0x3000, 0x3000, 3), (0x3000, 0x3000, 0x3000, 5), (0x6000, 0x5000, 0x5000, 3), (0xb000, 0, 0x2000, 3)],
          f'segment plan {segs}')
    # FreeBSD-layout image (no code_end): the text range stays one RX segment and a relocation into it is reported
    flat = pc.build(blob, fields, 0x3010, 0x3020)
    check(any('outside the writable' in e for e in pc.check(flat, blob, fields, relocs, 0x3010, 0x3020)),
          'a rodata relocation under an RX text range was not reported')
    check(all(p not in (7, 6) for _o, _f, _m, p in segs), 'a segment is W+X or lacks R')
    container = pc.build(blob, fields, 0x3010, 0x3020, code_end=CODE_END)
    code, view = lb.validate(container)
    check(code == 0, f'good container refused: {lb.NAMES.get(code)}')
    check(len(container) == pc.IMAGE_BYTES == view['image_size'] == view['file_size'], 'not the 64 MiB shape')
    check(pc.check(container, blob, fields, relocs, 0x3010, 0x3020, code_end=CODE_END) == [], 'packer self-check of a good container')
    check(view['init_offset'] == 0x3010 and view['dispatch_offset'] == 0x3020, 'entry offsets')
    for s, v in zip(segs, view['segments']):
        check((v['image_offset'], v['file_size'], v['memory_size'], v['permissions']) == s, f'segment table {v} vs {s}')
        check(v['file_offset'] == pc.FILE_IMAGE_OFFSET + s[0] and v['alignment'] == 4096, 'segment file offset/alignment')
    # tail: image bytes after the core are zero, file is the container metadata page + image bytes
    check(container[pc.FILE_IMAGE_OFFSET + fields['total_size']:] == bytes(len(container) - pc.FILE_IMAGE_OFFSET - fields['total_size']),
          'padding is not zero')

    # core rules beyond the loader's validator
    bad_reloc = pc.check(container, blob, fields, relocs + [(0x4000, 'k', 0, 8)], 0x3010, 0x3020, code_end=CODE_END)
    check(any('outside the writable' in e for e in bad_reloc), 'a relocation into the RX text segment was accepted')
    bad_entry = pc.check(container, blob, fields, relocs, 0x100, 0x3020, code_end=CODE_END)
    check(any('differ' in e or 'executable' in e for e in bad_entry), 'an init entry inside the RW header was accepted')
    try:
        pc.build(blob, dict(fields, text_off=0x3010), 0x3010, 0x3020)
        check(False, 'unaligned text_off accepted')
    except ValueError:
        check(True, '')
    try:
        pc.build(blob[:-1], fields, 0x3010, 0x3020)
        check(False, 'short blob accepted')
    except ValueError:
        check(True, '')

    # every validator error class on mutations of the good container (all of -1 .. -11)
    def mutate(offset, value, fmt):
        data = bytearray(container)
        struct.pack_into(fmt, data, offset, value)
        return resign(data)

    cases = {
        lb.TRUNCATED: container[:100],
        lb.MAGIC_ERROR: b'XXXXXXXX' + container[8:],
        lb.VERSION_ERROR: mutate(10, 2, '<H'),
        lb.SIZE_ERROR: mutate(16, 12345, '<Q'),
        lb.CAP_ERROR: mutate(32, 1, '<Q'),
        lb.TABLE_ERROR: mutate(48, 9, '<I'),
        lb.SEGMENT_ERROR: mutate(128 + 8, 0x3010, '<Q'),            # image_offset not aligned to `alignment`
        lb.ENTRY_ERROR: mutate(72, 0x100, '<Q'),                    # init inside the RW header
        lb.DIGEST_ERROR: container[:-1] + bytes([container[-1] ^ 1]),
    }
    syscalls_offset = struct.unpack_from('<Q', container, 64)[0]
    cases[lb.SYSCALL_ERROR] = mutate(syscalls_offset, 501, '<I')
    data = bytearray(container)             # two segments share the 4 KiB leaf at 0x2000 with different permissions
    lb.SEGMENT.pack_into(data, 128, pc.FILE_IMAGE_OFFSET, 0, 0x2800, 0x2800, 16, 3)
    lb.SEGMENT.pack_into(data, 128 + 44, pc.FILE_IMAGE_OFFSET + 0x2800, 0x2800, 0x5000, 0x5000, 16, 5)
    cases[lb.LEAF_CONFLICT] = resign(data)
    for want, data in cases.items():
        got = lb.validate(data)[0]
        check(got == want, f'mutation for {lb.NAMES[want]} gave {lb.NAMES.get(got)}')
    return container


def build_refs(tmp):
    """Compile the loader's REAL validator and the REAL option-A permission function from the user's tree (read only)."""
    if not (LOADER / 'phase3_module1060.c').is_file():
        return None
    text = PATCH30.read_text()
    start = text.index('diff --git a/loader_segment_perms1060.inc')
    end = text.index('diff --git a/phase3_runtime1060.c')
    inc = [line[1:] for line in text[start:end].splitlines() if line.startswith('+') and not line.startswith('+++')]
    (tmp / 'loader_segment_perms1060.inc').write_text('\n'.join(inc) + '\n')
    sources = [str(LOADER / s) for s in ('phase3_module1060.c', 'phase2_router1060.c', 'firmware_profile1060.c')]
    common = ['cc', '-std=c11', '-Wall', '-Werror', '-Wno-unused-variable', '-I' + str(LOADER / 'include'), '-I' + str(tmp)]
    for name, main in (('blob_ref', 'ps5_loader_blob_ref.c'), ('perm_ref', 'ps5_loader_perm_ref.c')):
        subprocess.run([*common, '-o', str(tmp / name), str(ROOT / 'tests' / main), *sources], check=True, capture_output=True, text=True)
    return tmp / 'blob_ref', tmp / 'perm_ref'


def c_validate(ref, path):
    out = subprocess.run([str(ref), str(path)], capture_output=True, text=True)
    return out.stdout.split() if out.returncode == 0 else None


def c_runs(ref, path):
    out = subprocess.run([str(ref), str(path)], capture_output=True, text=True)
    if out.returncode:
        return None
    return [(int(a), int(b), c) for a, b, c in (line.split() for line in out.stdout.splitlines())]


def test_against_c(container, fields, relocs, tmp, refs):
    path = tmp / 'synthetic.blob'
    path.write_bytes(container)
    got = c_validate(refs[0], path)
    check(got is not None and got[0] == '0', f'the loader C validator refuses the synthetic container: {got}')
    code, view = lb.validate(container)
    code_size, state_size, pages, journal = lb.prealloc_layout(view['image_size'])
    check(got and [int(x) for x in got[1:]] == [code_size, state_size, pages, journal], 'prealloc layout differs from the loader C')
    runs = c_runs(refs[1], path)
    # synthetic layout: header RW | code RX | rodata+data RW | bss RW | rest RO (R + NX)
    want = [(0, 3, 'RW'), (3, 3, 'RX'), (6, 7, 'RW'), (13, view['image_size'] // 4096 - 13, 'RO')]
    check(runs == want, f'option-A permission runs {runs} != {want}')
    # every relocation target page and the writable state pages are RW; no executable page is ever writable
    rw_pages = {p for first, n, c in runs if c == 'RW' for p in range(first, first + n)}
    check(all((off >> 12) in rw_pages for off, _k, _s, _a in relocs), 'a relocation target lies on a non-writable leaf')


def test_real(path, tmp, refs):
    container = path.read_bytes()
    code, view = lb.validate(container)
    check(code == 0, f'real container refused by the validator port: {lb.NAMES.get(code)}')
    if code:
        return None
    check(len(container) == pc.IMAGE_BYTES, 'real container is not 64 MiB')
    segs = view['segments']
    check([s['permissions'] for s in segs] in ([3, 5, 3, 3], [3, 5, 3]), f"segment permissions {[s['permissions'] for s in segs]}")
    header = container[pc.FILE_IMAGE_OFFSET:pc.FILE_IMAGE_OFFSET + 0x130]
    check(header[:8] == b'LKLCORE\0', 'core header magic')
    align, total, text_off, data_off = (struct.unpack_from('<Q', header, o)[0] for o in (48, 40, 56, 72))
    check(align == 4096, f'header.align {align}')
    reloc_off, reloc_count = struct.unpack_from('<QQ', header, 112)
    image_size = struct.unpack_from('<Q', header, 32)[0]
    fields = dict(text_off=text_off, data_off=data_off, image_size=image_size,
                  bss_off=struct.unpack_from('<Q', header, 96)[0], total_size=total)
    code_end = segs[1]['image_offset'] + segs[1]['memory_size']
    check(pc.segments(fields, code_end) == [(s['image_offset'], s['file_size'], s['memory_size'], s['permissions']) for s in segs],
          'segment table does not match the core header')
    relocs = [struct.unpack_from('<QQ', container, pc.FILE_IMAGE_OFFSET + reloc_off + 16 * i) for i in range(reloc_count)]
    check(pc.check_relocations(pc.segments(fields, code_end), [(o, 8, 0, a) for o, a in relocs]) == [],
          'relocation targets outside the writable segments')
    check(segs[1]['permissions'] == 5 and segs[1]['file_offset'] + segs[1]['file_size'] <= len(container), 'code segment')
    log_off, log_size = struct.unpack_from('<QQ', header, 192)
    check(0 < log_size <= 1 << 20 and log_off + log_size <= image_size + (total - image_size),
          'log ring outside the image (the loader read-out would refuse it)')
    elf_path = path.with_name('lkl-core.elf')
    if elf_path.is_file():
        from elf import ELF
        syms = {n: v for n, _i, sh, v, _s in ELF(elf_path).symbols() if sh}
        init, dispatch = syms['ps5_init'], syms['ps5_dispatch']
        check(view['init_offset'] == init and view['dispatch_offset'] == dispatch, 'container entries differ from the ELF symbols')
        check(any(s['permissions'] & 4 and s['image_offset'] <= init < s['image_offset'] + s['memory_size'] and
                  s['image_offset'] <= dispatch < s['image_offset'] + s['memory_size'] for s in segs), 'shims not in the RX segment')
        # the shim bytes in the container are exactly the assembled entry_ps5.S of this build mode
        stages = '1' if (path.with_name('lkl-core.map').is_file() and 'ps5_stage_main' in path.with_name('lkl-core.map').read_text()) else '0'
        obj = tmp / 'entry_ps5.o'
        subprocess.run(['cc', '-c', '-x', 'assembler-with-cpp', '-DPS5_CORE_STAGES=' + stages, '-I' + str(ROOT / 'core/target/ps5'),
                        str(ROOT / 'core/target/ps5/entry_ps5.S'), '-o', str(obj)], check=True, capture_output=True)
        raw = tmp / 'entry_ps5.bin'
        subprocess.run(['objcopy', '-O', 'binary', '-j', '.text', str(obj), str(raw)], check=True)
        want = raw.read_bytes()
        got_bytes = container[pc.FILE_IMAGE_OFFSET + init:pc.FILE_IMAGE_OFFSET + init + len(want)]
        gap = dispatch - init                       # ps5_init .. padding .. ps5_dispatch (padding bytes are the assembler's/linker's nops)
        if stages == '0':
            check(got_bytes[:3] == want[:3] and got_bytes[gap:] == want[gap:] and gap == 0x10,
                  'M1 shim bytes in the container differ from the assembled entry_ps5.S')
        else:
            # staged shims carry rel32 fields into C (the ps5_sealed reference and the stage/fini jmps; their displacements depend on the final layout): every byte outside those
            # fields must be exactly the assembled bytes, and each field must resolve to the relocation's symbol in the linked ELF
            rel = subprocess.run(['readelf', '-rW', str(obj)], check=True, capture_output=True, text=True).stdout
            fields = []
            for line in rel.splitlines():
                parts = line.split()
                if len(parts) >= 5 and parts[2] in ('R_X86_64_PC32', 'R_X86_64_PLT32'):
                    fields.append((int(parts[0], 16), parts[4], int(parts[5] + parts[6] if len(parts) > 6 and parts[5] in '+-' else '0', 0) if len(parts) > 6 else 0))
            masked = {i for off, _n, _a in fields for i in range(off, off + 4)}
            check(len(got_bytes) == len(want) and all(a == b for i, (a, b) in enumerate(zip(got_bytes, want)) if i not in masked),
                  'staged shim bytes differ outside the relocated rel32 fields')
            check(len(fields) >= 2 and all(name in syms and (int.from_bytes(got_bytes[off:off + 4], 'little', signed=True) + init + off - add) == syms[name]
                                           for off, name, add in fields), 'a staged shim rel32 does not resolve to its symbol')
    if refs:
        got = c_validate(refs[0], path)
        check(got is not None and got[0] == '0', f'loader C validator refuses the real container: {got}')
        runs = c_runs(refs[1], path)
        rw = {p for first, n, c in runs for p in range(first, first + n) if c == 'RW'}
        check(all((o >> 12) in rw for o, _a in relocs), 'a core relocation target is not on an RW leaf')
        check(all(((log_off + i) >> 12) in rw for i in range(0, log_size, 4096)), 'the log ring is not on RW leaves')
        check(not any(p in rw for p in range(text_off >> 12, code_end >> 12)), 'a code page is writable')
        check(all(p in rw for p in range(code_end >> 12, (image_size + 4095) >> 12)), 'a rodata/data page is not writable')
    return dict(sha256=__import__('hashlib').sha256(container).hexdigest(), segments=segs, header_align=align,
                text_off=text_off, data_off=data_off, total_size=total, log_off=log_off, log_size=log_size)


def test_link_scripts():
    """blob-ps5.lds is blob.lds plus exactly the page-aligned code end."""
    import difflib
    a = (ROOT / 'core/build/blob.lds').read_text().splitlines()
    b = (ROOT / 'core/build/blob-ps5.lds').read_text().splitlines()
    added = [l[2:].strip() for l in difflib.ndiff(a, b) if l.startswith('+ ')]
    removed = [l for l in difflib.ndiff(a, b) if l.startswith('- ')]
    check(not removed, 'blob-ps5.lds removes lines of blob.lds')
    code = [l for l in added if not l.startswith(('/*', '*'))]
    check(code == ['LKL_PS5_CODE_END = DEFINED(__lkl_smp_blob) ? 0x1000000 : 0xC00000;', '__core_text_used = .;',
                   'ASSERT(__core_text_used <= LKL_PS5_CODE_END, "PS5 core: .text outgrew the fixed code region LKL_PS5_CODE_END (core/build/blob-ps5.lds)")',
                   '. = LKL_PS5_CODE_END;', '__core_code_end = .;'], f'blob-ps5.lds differs from blob.lds by more than the fixed code end: {code}')


def test_fixed_code_region(tmp):
    """The RX/RW boundary is fixed within each build profile; oversize links fail."""
    import subprocess
    lds = ROOT / 'core/build/blob-ps5.lds'

    def link(text_bytes, smp):
        src = tmp / f'fixed{text_bytes}.S'
        src.write_text(f'.section .lkl_header,"a"\n.globl lkl_blob_header\nlkl_blob_header: .quad 0\n.text\n.globl lkl_ctl_entry\nlkl_ctl_entry: ret\n.skip {text_bytes}\n'
                       '.section .rodata,"a"\n.quad 1\n.data\n.quad 2\n')
        obj = tmp / f'fixed{text_bytes}.o'
        elf = tmp / f'fixed{text_bytes}.elf'
        a = subprocess.run(['gcc', '-c', str(src), '-o', str(obj)], capture_output=True, text=True)
        if a.returncode:
            return None, a.stderr
        opts = ['--defsym=__lkl_smp_blob=1'] if smp else []
        r = subprocess.run(['ld', *opts, '-T', str(lds), '-o', str(elf), str(obj)], capture_output=True, text=True)
        if r.returncode:
            return None, r.stderr
        nm = subprocess.run(['nm', str(elf)], capture_output=True, text=True).stdout
        return {l.split()[2]: int(l.split()[0], 16) for l in nm.splitlines() if len(l.split()) == 3}, ''

    for smp, boundary in ((False, 0xC00000), (True, 0x1000000)):
        for size in (4096, 10 * 1024 * 1024, boundary - 256 * 1024):
            syms, err = link(size, smp)
            check(syms is not None and syms['__core_code_end'] == boundary,
                  f'code end is not the fixed {boundary:#x} for a {size} byte text: {err or syms}')
        syms, err = link(boundary, smp)
        check(syms is None and ('outgrew' in err or 'backwards' in err),
              f'oversized .text did not fail the link: {err[-200:]}')


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument('--container', type=Path)
    parser.add_argument('output', nargs='?', type=Path)
    args = parser.parse_args()
    record = {'test': 'ps5_blob_pack_host', 'real_container': 'skipped: none built'}
    with tempfile.TemporaryDirectory(prefix='ps5-pack-host-') as t:
        tmp = Path(t)
        test_link_scripts()
        test_fixed_code_region(tmp)
        container = test_plan_and_validator()
        refs = build_refs(tmp)
        record['loader_c_reference'] = 'used' if refs else 'skipped: user loader tree not installed'
        if refs:
            fields, _blob, relocs = synthetic()
            test_against_c(container, fields, relocs, tmp, refs)
        candidates = sorted(ROOT.glob('build/ps5core-*/lkl-core-ps5.blob'), key=lambda p: p.stat().st_mtime)
        path = args.container or (candidates[-1] if candidates else None)
        if path and path.is_file():
            record['real_container'] = dict(path=str(path), **(test_real(path, tmp, refs) or {}))
    record.update(checks=CHECKS[0], failures=FAILURES)
    print(f"ps5_blob_pack_host: {CHECKS[0]} checks, {len(FAILURES)} failures; real container: "
          f"{record['real_container'] if isinstance(record['real_container'], str) else record['real_container']['path']}")
    if args.output:
        args.output.write_text(json.dumps(record, indent=2, default=str) + '\n')
    return 1 if FAILURES else 0


if __name__ == '__main__':
    sys.exit(main())
