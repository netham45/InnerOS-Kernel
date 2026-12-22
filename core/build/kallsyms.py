"""Rebase LKL's compressed kallsyms against the final core link.

Kbuild generates these tables for lkl.o, but the core linker subsequently merges
that object with the host and moves its input sections.  The generated offsets
are constants, not ELF relocations; an unchanged table prints names belonging
to entirely different functions.  Reorder the existing compressed names and
update the offsets, markers and name lookup index without changing their size
or the final link's layout.  The token dictionary remains unchanged.
"""
import bisect
from collections import Counter, defaultdict
import struct


TABLES = ('kallsyms_num_syms', 'kallsyms_names', 'kallsyms_markers',
          'kallsyms_token_table', 'kallsyms_token_index', 'kallsyms_offsets',
          'kallsyms_relative_base', 'kallsyms_seqs_of_names')


def rebase(elf_path, elf):
    symbols = list(elf.symbols())
    defined = {name: value for name, info, section, value, size in symbols if section}
    if 'kallsyms_num_syms' not in defined:
        return False                    # CONFIG_KALLSYMS=n
    if any(name not in defined for name in TABLES):
        raise ValueError('incomplete kallsyms tables in core ELF')

    section = elf.by_name['.rodata']
    data = elf.contents(section)
    start = section['addr']

    def span(name, size):
        offset = defined[name] - start
        if not 0 <= offset <= len(data) - size:
            raise ValueError(f'{name} lies outside the kallsyms section')
        return offset

    n = struct.unpack_from('<I', data, span('kallsyms_num_syms', 4))[0]
    if not 0 < n < 1 << 24:
        raise ValueError('invalid kallsyms symbol count')
    base = struct.unpack_from('<Q', data, span('kallsyms_relative_base', 8))[0]
    names_start = span('kallsyms_names', 1)
    markers_start = span('kallsyms_markers', ((n + 255) // 256) * 4)
    token_start = span('kallsyms_token_table', 1)
    indices = struct.unpack_from('<256H', data, span('kallsyms_token_index', 512))
    offsets_start = span('kallsyms_offsets', n * 4)
    sequences_start = span('kallsyms_seqs_of_names', n * 3)

    def expanded(encoded):
        parts = []
        for code in encoded:
            pos = token_start + indices[code]
            end = data.index(0, pos)
            parts.append(data[pos:end])
        return b''.join(parts).decode('ascii')

    entries = []
    pos = names_start
    for index in range(n):
        old_start = pos
        length = data[pos]
        pos += 1
        if length & 128:
            length = (length & 127) | (data[pos] << 7)
            pos += 1
        pos += length
        if pos > markers_start:
            raise ValueError('kallsyms names exceed their reserved space')
        full_name = expanded(data[old_start + (2 if pos - old_start > length + 1 else 1):pos])
        if not full_name:
            raise ValueError('empty kallsyms name')
        old_addr = base + struct.unpack_from('<I', data, offsets_start + 4 * index)[0]
        entries.append([old_addr, full_name[1:], bytes(data[old_start:pos]), index, None])
    if pos > markers_start or any(data[pos:markers_start]):
        raise ValueError('kallsyms names have unexpected padding')

    candidates = defaultdict(list)
    for name, info, shndx, addr, size in symbols:
        if name and shndx and name in defined:
            candidates[name].append(addr)
    for values in candidates.values():
        values.sort()

    occurrences = Counter(item[1] for item in entries)
    # Names provided only by the LKL intermediate linker may disappear when
    # their empty sections are discarded at the final link.  Keep these
    # harmless boundary aliases, but require every real symbol to resolve.
    # (builtin_fw: CONFIG_FW_LOADER with no firmware built into the image.)
    absent = {name for name in occurrences if name not in candidates}
    optional = {'__start___kcrctab', '__start___kcrctab_gpl',
                '__start___ksymtab', '__start___ksymtab_gpl',
                '__stop___kcrctab', '__stop___kcrctab_gpl',
                '__stop___ksymtab', '__stop___ksymtab_gpl',
                '__start___ex_table', '__stop___ex_table',
                '__start_builtin_fw', '__end_builtin_fw'}
    if absent - optional:
        raise ValueError(f'final core link lost kallsyms: {sorted(absent - optional)[:8]}')

    # Exact one-to-one names anchor the few ambiguous names (e.g. local
    # __func__.1 symbols additionally emitted by the host).  A nearby unique
    # kernel symbol identifies the correct relocated group without relying on
    # a uniform delta between the different output sections.
    anchors = sorted((item[0], candidates[item[1]][0]) for item in entries
                     if len(candidates[item[1]]) == occurrences[item[1]] == 1)
    old_anchors = [old for old, new in anchors]
    groups = defaultdict(list)
    for item in entries:
        groups[item[1]].append(item)
    for name, group in groups.items():
        values = candidates.get(name)
        if not values:
            for item in group:
                item[4] = item[0]
            continue
        if len(values) < len(group):
            raise ValueError(f'final core link lost duplicate kallsyms {name}')
        if len(values) == len(group):
            for item, addr in zip(group, values):
                item[4] = addr
            continue
        available = list(values)
        for item in group:
            index = bisect.bisect_left(old_anchors, item[0])
            if index == len(anchors):
                index -= 1
            elif index and item[0] - old_anchors[index - 1] <= old_anchors[index] - item[0]:
                index -= 1
            expected = item[0] + anchors[index][1] - anchors[index][0]
            choice = min(range(len(available)), key=lambda i: abs(available[i] - expected))
            item[4] = available.pop(choice)

    entries.sort(key=lambda item: (item[4], item[3]))
    names = bytearray()
    markers = []
    for index, item in enumerate(entries):
        if not index % 256:
            markers.append(len(names))
        names.extend(item[2])
    if len(names) != pos - names_start:
        raise ValueError('kallsyms reordering changed its compressed length')
    offsets = bytearray()
    for addr, name, encoded, old_index, final in entries:
        offset = final - base
        if not 0 <= offset <= 0xffffffff:
            raise ValueError(f'kallsyms offset outside core image: {name}')
        offsets.extend(struct.pack('<I', offset))
    by_name = sorted(range(n), key=lambda i: (entries[i][1], entries[i][4], entries[i][3]))
    sequences = b''.join(index.to_bytes(3, 'big') for index in by_name)

    changes = ((names_start, names),
               (markers_start, struct.pack('<%dI' % len(markers), *markers)),
               (offsets_start, offsets), (sequences_start, sequences))
    if all(data[where:where + len(content)] == content for where, content in changes):
        return False
    with open(elf_path, 'r+b') as output:
        for where, content in changes:
            output.seek(section['offset'] + where)
            output.write(content)
    return True
