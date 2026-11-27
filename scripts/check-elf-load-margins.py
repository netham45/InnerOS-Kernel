#!/usr/bin/env python3
"""Fail if a PT_LOAD of the payload ELF ends within MIN_MARGIN bytes of the next PT_LOAD's start.

PS5 history: M65 linked with the text segment ending 0x30 bytes below LOAD 2 and the payload loader wedged before any code ran; every ELF that had launched
before had >= 624 bytes. payload.ld pads each non-final PT_LOAD to one byte past a page boundary so the distance is MAXPAGESIZE-1 (16383). The check
requires >= 16000 bytes (and non-overlapping, ordered segments).
usage: check-elf-load-margins.py ELF [ELF...]
"""
import struct, sys
MIN_MARGIN = 16000

def loads(path):
    with open(path, 'rb') as f:
        data = f.read(64)
        if data[:4] != b'\x7fELF' or data[4] != 2:
            raise SystemExit(f'{path}: not an ELF64')
        phoff, = struct.unpack_from('<Q', data, 0x20)
        phentsize, phnum = struct.unpack_from('<HH', data, 0x36)
        f.seek(phoff)
        table = f.read(phentsize * phnum)
    out = []
    for i in range(phnum):
        p_type, p_flags, p_offset, p_vaddr, p_paddr, p_filesz, p_memsz, p_align = struct.unpack_from('<IIQQQQQQ', table, i * phentsize)
        if p_type == 1:
            out.append((p_vaddr, p_memsz, p_flags))
    return out

bad = 0
for path in sys.argv[1:]:
    segs = loads(path)
    for a, b in zip(segs, segs[1:]):
        margin = b[0] - (a[0] + a[1])
        status = 'ok' if margin >= MIN_MARGIN else 'FAIL'
        print(f'{path}: LOAD end {a[0] + a[1]:#x} -> next start {b[0]:#x}: margin {margin} {status}')
        if margin < MIN_MARGIN:
            bad += 1
sys.exit(1 if bad else 0)
