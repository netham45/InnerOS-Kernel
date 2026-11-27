"""Minimal, dependency-free ELF64 little-endian metadata for the core tools."""
import struct
from pathlib import Path


class ELF:
    def __init__(self, path):
        self.data = Path(path).read_bytes()
        if self.data[:7] != b'\x7fELF\x02\x01\x01':
            raise ValueError('expected little-endian ELF64')
        h = struct.unpack_from('<16sHHIQQQIHHHHHH', self.data)
        self.type, self.machine = h[1:3]
        if self.machine != 62:
            raise ValueError('expected x86-64 ELF')
        self.sections = []
        for i in range(h[12]):
            s = struct.unpack_from('<IIQQQQIIQQ', self.data, h[6] + i * h[11])
            self.sections.append(dict(zip(('name_index', 'type', 'flags', 'addr', 'offset', 'size', 'link', 'info', 'align', 'entsize'), s)))
        names = self.contents(self.sections[h[13]])
        for s in self.sections:
            s['name'] = self.string(names, s['name_index'])
        self.by_name = {s['name']: s for s in self.sections}

    @staticmethod
    def string(data, offset):
        return data[offset:data.index(0, offset)].decode('ascii')

    def contents(self, section):
        return self.data[section['offset']:section['offset'] + section['size']]

    def symbols(self):
        for s in self.sections:
            if s['type'] != 2:  # SHT_SYMTAB (not the duplicate DYNSYM)
                continue
            names = self.contents(self.sections[s['link']])
            for p in range(s['offset'], s['offset'] + s['size'], s['entsize']):
                name, info, other, shndx, value, size = struct.unpack_from('<IBBHQQ', self.data, p)
                yield self.string(names, name), info, shndx, value, size

    def relocations(self):
        for s in self.sections:
            if s['type'] == 9:
                raise ValueError('REL relocations unsupported; expected RELA')
            if s['type'] != 4:
                continue
            for p in range(s['offset'], s['offset'] + s['size'], s['entsize']):
                offset, info, addend = struct.unpack_from('<QQq', self.data, p)
                yield offset, info & 0xffffffff, info >> 32, addend
