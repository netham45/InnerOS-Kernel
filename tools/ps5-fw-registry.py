#!/usr/bin/env python3
"""Merge registry fragments; extract core facts from pinned 10.60 baseline sources."""
import argparse
from collections import Counter
import json
from pathlib import Path
import re
import sys
from functools import cache
from ps5_fw_baseline import lines as baseline_lines

ROOT = Path(__file__).resolve().parents[1]
FRAGMENTS = ROOT / 'ps5/fw/registry.d'
OUTPUT = ROOT / 'ps5/fw/registry.json'
HEX = re.compile(r'^0x(?:0|[1-9a-f][0-9a-f]*)$')
KINDS = {'func', 'data', 'off', 'size', 'const', 'bytes', 'cfi_table', 'cfi_route', 'var', 'fw'}
SPACES = {'text', 'data', 'none'}
CORE = 'core/target/ps5/'
ABI_NAMES = ('PS5_TD_PROC PS5_TD_RETVAL0 PS5_TD_RETVAL1 PS5_PROC_SYSENT '
             'PS5_SV_FETCH PS5_TEXT_FETCH_RAW PS5_TEXT_FETCH_THUNK '
             'PS5_RAW_DMEM_UNITS PS5_DMEM_UNIT_STRIDE PS5_DMEM_NUNITS '
             'PS5_RAW_DMEM_AVAILABLE PS5_RAW_DMAP_PML4_IDX PS5_RAW_DMAP_PDP_IDX '
             'PS5_RAW_EH_REGISTER PS5_RAW_EH_FIND PS5_RAW_EH_DEREGISTER '
             'PS5_CFI_TABLE_RAW PS5_CFI_TABLE_LAST').split()
ROUTES = 'syscall fetch trap retval sendsig dispatch upcall'.split()



@cache
def source(path):
    """Read and verify the frozen 10.60 source, independent of Git history."""
    return tuple(baseline_lines(path))


def number(text):
    return int(re.sub(r'(?i)(?:ull|ul|ll|u|l)$', '', text), 0)


def extract_core_bound():
    ledger = json.loads('\n'.join(source('ps5/iface/ps5_bindings.json')))
    bindings = {r['id']: r for r in ledger['records']}
    records = {}

    def add(rid, kind, value, path, line, symbol, *, struct=None, origin='fb',
            boot=False, notes=''):
        value = f'0x{value:x}' if isinstance(value, int) else value
        rec = records.get(rid)
        consumer = {'path': path, 'line': line, 'symbol': symbol}
        if rec is None:
            rec = {'id': rid, 'kind': kind, 'space': ('text' if kind in ('func', 'cfi_table', 'cfi_route')
                    else 'data' if kind == 'data' else 'none'), 'value': value,
                   'struct': struct, 'consumers': [], 'origin': origin, 'boot_variant': boot,
                   'notes': notes}
            records[rid] = rec
        elif any(rec[k] != v for k, v in {'kind': kind, 'value': value, 'struct': struct}.items()):
            raise ValueError(f'conflicting source facts for {rid}: {rec["value"]} vs {value}')
        if consumer not in rec['consumers']:
            rec['consumers'].append(consumer)
        return rec

    def checked(rid, value, field):
        r = bindings.get(rid)
        if r and r.get(field) is not None and number(str(r[field])) != value:
            raise ValueError(f'{rid}: C source {value:#x} disagrees with ledger {r[field]}')

    path = CORE + 'ps5_bound_table.h'
    rows = source(path)
    block = None
    counts = Counter()
    for line, text in enumerate(rows, 1):
        m = re.match(r'#define PS5_BOUND_(KIMPORTS|KABI_OFFSETS|KABI_SIZES|KABI_CONSTS)\(X\)', text)
        if m:
            block = m[1]
            continue
        if block:
            m = re.search(r'\bX\(([^)]*)\)', text)
            if m:
                parts = [x.strip() for x in m[1].split(',')]
                counts[block] += 1
                val = number(parts[2] if block in ('KIMPORTS', 'KABI_OFFSETS') else parts[1])
                if block == 'KIMPORTS':
                    field, sp = parts[:2]
                    if field == 'm_lkl':
                        helper = ledger['helpers']['M_TEMP']
                        if number(helper['address']) != val:
                            raise ValueError('m_lkl differs from ledger helper M_TEMP')
                        rid = 'ps5.data.M_TEMP'
                        note = 'm_lkl is the M_TEMP ledger helper, mapped by tools/ps5-core-table-gen.py:22-25,80-82.'
                    else:
                        rid = 'kimports.' + field
                        checked(rid, val, 'address')
                        note = ''
                    add(rid, 'func' if sp == 'T' else 'data', val, path, line, field,
                        notes=note, boot=field in ('ticks', 'mp_ncpus', 'hz'))
                elif block == 'KABI_OFFSETS':
                    s, field = parts[:2]
                    rid = f'kabi.offset.{s}.{field}'
                    checked(rid, val, 'offset')
                    add(rid, 'off', val, path, line, f'{s}.{field}', struct=s)
                elif block == 'KABI_SIZES':
                    s = parts[0]
                    checked('kabi.size.' + s, val, 'value')
                    add('kabi.size.' + s, 'size', val, path, line, s, struct=s)
                else:
                    field = parts[0]
                    rid = 'kabi.constant.' + field
                    checked(rid, val, 'value')
                    add(rid, 'const', val, path, line, field)
            if not text.rstrip().endswith('\\'):
                block = None
        m = re.match(r'#define PS5_BOUND_STATHZ\s+(0x[\da-f]+)ull', text)
        if m:
            val = number(m[1])
            checked('symbol.stathz', val, 'address')
            add('symbol.stathz', 'data', val, path, line, 'PS5_BOUND_STATHZ', boot=True)
    if counts != {'KIMPORTS': 107, 'KABI_OFFSETS': 115, 'KABI_SIZES': 15, 'KABI_CONSTS': 21}:
        raise ValueError(f'unexpected generated table row counts: {dict(counts)}')

    path = CORE + 'ps5_tables.c'
    rows = source(path)
    table_fields = {'tdfind': ('ps5.func.tdfind', 'func'),
                    'raw_kmem_malloc': ('kimports.kmem_malloc', 'func'),
                    'raw_free': ('kimports.free', 'func'),
                    'addr_m_soname': ('symbol.M_SONAME', 'data')}
    for line, text in enumerate(rows, 1):
        for symbol, (rid, kind) in table_fields.items():
            if symbol == 'tdfind':
                m = re.search(r'imp->tdfind\)\s*=\s*raw_to_va\(b,\s*\'T\',\s*(0x[\da-f]+)ull\)', text)
            else:
                m = re.search(r'\b' + symbol + r'\s*=\s*b->(?:text|data)\s*\+\s*(0x[\da-f]+)ull', text)
            if m:
                val = number(m[1])
                if rid in bindings:
                    checked(rid, val, 'address')
                add(rid, kind, val, path, line, symbol)
        m = re.search(r'abi->(\w+)\s*=\s*(0x[\da-f]+|\d+);', text)
        if m and 305 <= line <= 312:
            field, v = m.groups()
            val = number(v)
            if field.startswith('sizeof_'):
                s = field[7:]
                rid, kind, owner = 'kabi.size.' + s, 'size', s
            elif field.startswith('k_'):
                rid, kind, owner = 'ps5.const.' + field[2:], 'const', None
            else:
                s, member = field.split('_', 1)
                rid, kind, owner = f'kabi.offset.{s}.{member}', 'off', s
            checked(rid, val, 'value' if kind != 'off' else 'offset')
            add(rid, kind, val, path, line, field, struct=owner,
                notes='Hand-decided ABI value; see core/target/ps5/ps5_tables.c:305-312.')
    for rid, line, symbol in [('symbol.stathz', 321, 'PS5_BOUND_STATHZ')]:
        add(rid, records[rid]['kind'], records[rid]['value'], path, line, symbol, boot=True)

    path = CORE + 'ps5_abi.h'
    macros = {}
    for line, text in enumerate(source(path), 1):
        m = re.match(r'#define\s+(\w+)\s+(0x[\da-fA-F]+|\d+)(?:[uUlL]+)?(?:\s|$)', text)
        if m:
            macros[m[1]] = (number(m[2]), line)
    missing = set(ABI_NAMES) - macros.keys()
    if missing:
        raise ValueError(f'ABI macros missing: {sorted(missing)}')
    abi_off = {'PS5_TD_PROC': ('thread', 'td_proc'), 'PS5_TD_RETVAL0': ('thread', 'td_retval'),
               'PS5_TD_RETVAL1': ('thread', 'td_retval1'),
               'PS5_PROC_SYSENT': ('proc', 'p_sysent'),
               'PS5_SV_FETCH': ('sysentvec', 'sv_fetch_syscall_args')}
    abi_addr = {'PS5_TEXT_FETCH_RAW': ('ps5.func.fetch_syscall_args', 'func'),
                'PS5_TEXT_FETCH_THUNK': ('ps5.func.fetch_syscall_args_thunk', 'func'),
                'PS5_RAW_DMEM_UNITS': ('ps5.data.dmem_units', 'data'),
                'PS5_RAW_DMEM_AVAILABLE': ('ps5.func.dmem_available', 'func'),
                'PS5_RAW_DMAP_PML4_IDX': ('ps5.data.dmap_pml4_idx', 'data'),
                'PS5_RAW_DMAP_PDP_IDX': ('ps5.data.dmap_pdp_idx', 'data'),
                'PS5_RAW_EH_REGISTER': ('ps5.func.eventhandler_register', 'func'),
                'PS5_RAW_EH_FIND': ('ps5.func.eventhandler_find_list', 'func'),
                'PS5_RAW_EH_DEREGISTER': ('ps5.func.eventhandler_deregister', 'func'),
                'PS5_CFI_TABLE_RAW': ('ps5.cfi.table.syscall', 'cfi_table')}
    for name in ABI_NAMES:
        val, line = macros[name]
        if name in abi_off:
            s, member = abi_off[name]
            rid = f'kabi.offset.{s}.{member}' if member != 'td_retval1' else 'ps5.off.thread.td_retval1'
            if rid in bindings:
                checked(rid, val, 'offset')
            add(rid, 'off', val, path, line, name, struct=s)
        elif name in abi_addr:
            rid, kind = abi_addr[name]
            add(rid, kind, val, path, line, name, origin='sony' if kind == 'cfi_table' or 'dmem' in name.lower() else 'fb',
                boot='DMAP_' in name)
        else:
            add('ps5.const.' + name.removeprefix('PS5_').lower(), 'const', val, path, line, name,
                origin='sony' if 'DMEM_' in name or 'CFI_' in name else 'fb')

    path = CORE + 'ps5_cfi_route.h'
    rows = source(path)
    for line, text in enumerate(rows, 1):
        m = re.search(r'^\s*\{(0x[\da-f]+)ULL,\s*(0x[\da-f]+),\s*(0x[\da-f]+)ULL,\s*(0x[\da-f]+)ULL\}', text)
        if m:
            n = sum(r['kind'] == 'cfi_route' for r in records.values())
            if n >= len(ROUTES):
                raise ValueError('extra core CFI route')
            values = dict(zip(('table', 'entries', 'thunk', 'landing'),
                              (f'0x{number(x):x}' for x in m.groups())))
            add('ps5.cfi.route.core.' + ROUTES[n], 'cfi_route', values,
                path, line, 'ps5_cfi_route_specs[' + str(n) + ']', origin='sony')
            table_name = ('syscall' if n in (0, 1, 5) else ROUTES[n])
            add('ps5.cfi.table.' + table_name, 'cfi_table', number(m[1]),
                path, line, 'ps5_cfi_route_specs[' + str(n) + '].table_base', origin='sony')
        m = re.match(r'#define\s+(PS5_PAGE_(?:WRITABLE|HUGE|XOTEXT|NX))\s+\(1ULL\s*<<\s*(\d+)\)', text)
        if m:
            add('ps5.const.' + m[1].removeprefix('PS5_').lower(), 'const',
                1 << int(m[2]), path, line, m[1],
                origin='sony' if m[1] == 'PS5_PAGE_XOTEXT' else 'fb')
        m = re.match(r'#define\s+(PS5_ROUTE_(?:KERNEL_PMAP_OFFSET|DMAP_PML4_SLOT_OFFSET|DMAP_PDPT_SLOT_OFFSET|PMAP_ROOT_FIELD|PMAP_INVALIDATE_ALL|ALL_CORE_INSTRUCTION|PFN_MASK))\s+(0x[\da-f]+|\d+)', text)
        if m:
            name, val = m[1], number(m[2])
            if name == 'PS5_ROUTE_KERNEL_PMAP_OFFSET':
                rid, kind = 'ps5.data.kernel_pmap', 'data'
            elif name in ('PS5_ROUTE_DMAP_PML4_SLOT_OFFSET', 'PS5_ROUTE_DMAP_PDPT_SLOT_OFFSET'):
                rid, kind = ('ps5.data.dmap_pml4_idx' if 'PML4' in name else 'ps5.data.dmap_pdp_idx'), 'data'
            elif name == 'PS5_ROUTE_PMAP_INVALIDATE_ALL':
                rid, kind = 'ps5.func.pmap_invalidate_all', 'func'
            elif name == 'PS5_ROUTE_ALL_CORE_INSTRUCTION':
                rid, kind = 'ps5.func.all_core_instruction', 'func'
            elif name == 'PS5_ROUTE_PMAP_ROOT_FIELD':
                rid, kind = 'ps5.off.pmap.pm_pml4', 'off'
            else:
                rid, kind = 'ps5.const.' + name.removeprefix('PS5_ROUTE_').lower(), 'const'
            add(rid, kind, val, path, line, name, struct='pmap' if kind == 'off' else None,
                origin='sony' if kind == 'const' else 'fb', boot='DMAP_' in name)
    if sum(r['kind'] == 'cfi_route' for r in records.values()) != len(ROUTES):
        raise ValueError('missing core CFI routes')
    landing_macro = next((number(m[1]) for text in rows if
                          (m := re.match(r'#define PS5_ROUTE_LANDING_BYTES\s+(\d+)u', text))), None)
    if landing_macro is None:
        raise ValueError('PS5_ROUTE_LANDING_BYTES missing')
    landing_size = landing_macro
    add('ps5.bytes.cfi_landing_stock', 'bytes', 'cc' * landing_size, path,
        next(i for i, s in enumerate(rows, 1) if 'out[i] = 0xcc;' in s),
        'ps5_route_landing_bytes', origin='sony',
        notes='Stock free landing is PS5_ROUTE_LANDING_BYTES int3 bytes; checked by ps5_cfi_route_install.')
    for name in ROUTES:
        rid = 'ps5.cfi.route.core.' + name
        v = records[rid]['value']
        rel = (int(v['landing'], 16) - int(v['thunk'], 16) - 5) & 0xffffffff
        encoded = 'e9' + rel.to_bytes(4, 'little').hex() + 'cccccc'
        add('ps5.bytes.cfi_thunk_' + name, 'bytes', encoded, path, 179,
            'ps5_cfi_route_install', origin='sony',
            notes=f'Calculated from {rid} thunk and landing; e9 rel32 cc cc cc.')
    path = CORE + 'ps5_cfi.c'
    for line, text in enumerate(source(path), 1):
        if 'if (env->rd8(b->text + sp->thunk_offset) != 0xe9)' in text:
            for name in ROUTES:
                rid = 'ps5.bytes.cfi_thunk_' + name
                add(rid, 'bytes', records[rid]['value'], path, line, 'ps5_cfi_verify_landing', origin='sony')

    path = CORE + 'ps5_stage.c'
    rows = source(path)
    # Only expressions in the diagnostic regions, not sampling limits or log-format labels.
    data_names = {'0x3a15fb8': 'dmem_pool_global_0', '0x3a1c0b8': 'dmem_pool_global_1',
                  '0x3a1c0c0': 'dmem_pool_global_2', '0x3a1c208': 'dmem_pool_global_3',
                  '0x33e96a0': 'vm_counters', '0x3579a10': 'vm_domains',
                  '0x39afd90': 'pt_pool'}
    def diag(rid, kind, match, line, symbol, *, struct=None):
        add(rid, kind, number(match), path, line, symbol, struct=struct, origin='sony')
    for field in ('start', 'end', 'type'):
        match = re.search(field + r' \+(0x[0-9a-f]+)', rows[425])
        if not match:
            raise ValueError(f'DMEMWALK {field} offset missing')
        diag('ps5.off.dmem_node.' + field, 'off', match[1], 426,
             'dmem_node.' + field, struct='dmem_node')
    for line, text in enumerate(rows, 1):
        if not (373 <= line <= 385 or 425 <= line <= 495):
            continue
        for literal, name in data_names.items():
            if line >= 373 and re.search(r'\btext\s*\+\s*' + literal + r'ull', text):
                diag('ps5.data.' + name, 'data', literal, line, name)
        if line in (379, 381, 383, 436, 473, 474, 476, 478, 480, 481, 483, 486, 494):
            # Site-specific field/stride names, each value taken from the expression.
            names = {
                379: [('dmem_unit.areas', r'u \+ (0x[\da-f]+)')],
                381: [('dmem_unit.root', r'u \+ (0x[\da-f]+)')],
                383: [('dmem_unit.area_offset', r'u \+ (0x98)'), ('dmem_unit.area_pa', r'u \+ (0xa0)'),
                      ('dmem_unit.area_len', r'u \+ (0xa8)'), ('dmem_unit.area_stride', r'i \* (0x[\da-f]+)')],
                436: [('dmem_unit.root', r'u \+ (0x[\da-f]+)')],
                473: [('vm_counters.stride', r'd \* (0x[\da-f]+)')],
                474: [('vm_domains.stride', r'd \* (0x[\da-f]+)'), ('vm_domains.valid', r'\+ (0x8b4)')],
                476: [('vm_domains.stride', r'd \* (0x[\da-f]+)')],
                478: [('vm_counters.free', r'b \+ (0x80)'), ('vm_domains.array', r'dom \+ (0x10)')],
                480: [('vm_counters.reserve', r'b \+ (0x74)'), ('vm_counters.free', r'b \+ (0x80)'),
                      ('vm_counters.plus94', r'b \+ (0x94)')],
                481: [('vm_counters.thresh', r'b \+ (0x9c)')],
                483: [('vm_domains.array', r'dom \+ (0x10)'), ('vm_domains.valid', r'dom \+ (0x8b4)'),
                      ('vm_domains.id', r'dom \+ (0x8b8)'), ('vm_domains.flags', r'dom \+ (0x8bc)')],
                486: [('pt_pool.stride', r'd \* (0x[\da-f]+)')],
                494: [('pt_pool.free_raw', r'\+ (0x5c)'), ('pt_pool.capacity_raw', r'\+ (0x50)')]}
            for name, pattern in names[line]:
                m = re.search(pattern, text)
                if not m:
                    raise ValueError(f'{path}:{line}: missing diagnostic {name}')
                owner, field = name.split('.')
                diag('ps5.off.' + owner + '.' + field, 'off', m[1], line, name, struct=owner)
    for line, text in enumerate(rows, 1):
        if line == 103:
            m = re.search(r't\[0\] != (0x[\da-f]+)', text)
            if not m:
                raise ValueError('missing stock fetch opcode')
            thunk = int(records['ps5.func.fetch_syscall_args_thunk']['value'], 16)
            target = int(records['ps5.func.fetch_syscall_args']['value'], 16)
            encoded = f'{number(m[1]):02x}' + ((target - thunk - 5) & 0xffffffff).to_bytes(4, 'little').hex()
            add('ps5.bytes.stock_fetch_thunk', 'bytes', encoded, path, line,
                'fetch_slot_ok', origin='sony', notes='e9 rel32 from PS5_TEXT_FETCH_THUNK to PS5_TEXT_FETCH_RAW.')
    for r in records.values():
        r['consumers'].sort(key=lambda c: (c['path'], c['line'], c['symbol']))
    return {'schema': 1, 'area': 'core_bound', 'records': sorted(records.values(), key=lambda r: r['id'])}






def merge(directory, corpus):
    golden = next(i for i in corpus['images'] if i['golden'])
    limits = {'text': (0, int(golden['text_end'], 16)),
              'data': (int(golden['data_start'], 16), golden['size'])}
    records = {}
    areas = Counter()
    for path in sorted(directory.glob('*.json')):
        fragment = json.loads(path.read_text())
        if fragment.get('schema') != 1 or fragment.get('area') != path.stem or not isinstance(fragment.get('records'), list):
            raise ValueError(f'{path}: invalid fragment header')
        for r in fragment['records']:
            rid = r['id']
            kind, space, value = r['kind'], r['space'], r['value']
            if not isinstance(rid, str) or not rid or kind not in KINDS or space not in SPACES:
                raise ValueError(f'{path}: invalid id/kind/space: {rid!r}')
            expected_space = ('text' if kind in ('func', 'cfi_table', 'cfi_route') else
                              'data' if kind == 'data' else 'none')
            if space != expected_space:
                raise ValueError(f'{path}: {rid}: wrong space')
            if kind == 'cfi_route':
                if (not isinstance(value, dict) or set(value) != {'table', 'entries', 'thunk', 'landing'}
                        or any(not isinstance(v, str) or not HEX.fullmatch(v) for v in value.values())):
                    raise ValueError(f'{path}: {rid}: malformed route')
            elif kind == 'var':
                if type(value) is not int or value < 0:
                    raise ValueError(f'{path}: {rid}: malformed variant')
            elif kind == 'bytes':
                if not isinstance(value, str) or not re.fullmatch(r'(?:[0-9a-f]{2})+', value):
                    raise ValueError(f'{path}: {rid}: malformed bytes')
            elif not isinstance(value, str) or not HEX.fullmatch(value):
                raise ValueError(f'{path}: {rid}: malformed value')
            if kind in ('func', 'data'):
                lo, hi = limits[space]
                if not lo <= int(value, 16) < hi:
                    raise ValueError(f'{path}: {rid} outside {space} envelope: {value}')
            if r.get('struct') is not None and not isinstance(r['struct'], str):
                raise ValueError(f'{path}: {rid}: invalid struct')
            if kind == 'off' and not r.get('struct'):
                raise ValueError(f'{path}: {rid}: offset lacks struct')
            # "optional" names the feature that is switched off when the ID does not resolve on a firmware; every other ID is mandatory.
            if 'optional' in r and (not isinstance(r['optional'], str) or not r['optional'] or kind not in ('func', 'data', 'off', 'size', 'const')):
                raise ValueError(f'{path}: {rid}: invalid optional')
            if r.get('origin') not in ('fb', 'sony', 'mixed') or type(r.get('boot_variant')) is not bool or not isinstance(r.get('notes'), str):
                raise ValueError(f'{path}: {rid}: invalid metadata')
            consumers = r.get('consumers')
            if not isinstance(consumers, list) or not consumers or any(not isinstance(c, dict) or
                    set(c) != {'path', 'line', 'symbol'} or not isinstance(c['path'], str) or
                    type(c['line']) is not int or c['line'] <= 0 or not isinstance(c['symbol'], str)
                    for c in consumers):
                raise ValueError(f'{path}: {rid}: invalid consumers')
            aliases = r.get('aliases', [])
            if (not isinstance(aliases, list) or any(not isinstance(a, str) or not a or a == rid
                    for a in aliases) or len(set(aliases)) != len(aliases)):
                raise ValueError(f'{path}: {rid}: invalid aliases')
            priority = {'kimports': 0, 'kabi': 1, 'symbol': 2, 'ps5': 3, 'loader': 4,
                        'hook': 5, 'inline': 5, 'helpers': 6}
            if any(priority.get(a.split('.', 1)[0], 99) < priority.get(rid.split('.', 1)[0], 99)
                   for a in aliases):
                raise ValueError(f'{path}: {rid}: alias outranks canonical ID')
            areas[fragment['area']] += 1
            if rid not in records:
                records[rid] = dict(r, consumers=list(consumers))
            else:
                old = records[rid]
                if any(old[k] != r[k] for k in ('kind', 'space', 'value', 'struct')) or old.get('optional') != r.get('optional'):
                    raise ValueError(f'{path}: conflicting duplicate {rid}')
                if old['origin'] != r['origin']:
                    old['origin'] = 'mixed'
                old['boot_variant'] |= r['boot_variant']
                for consumer in consumers:
                    if consumer not in old['consumers']:
                        old['consumers'].append(consumer)
                if r['notes'] and r['notes'] not in old['notes']:
                    old['notes'] = ' '.join(s for s in (old['notes'], r['notes']) if s)
                if aliases:
                    old['aliases'] = sorted(set(old.get('aliases', [])) | set(aliases))
    alias_owner = {}
    for rid, r in records.items():
        for alias in r.get('aliases', []):
            if alias in records:
                raise ValueError(f'{rid}: alias {alias} is also a record ID')
            other = alias_owner.setdefault(alias, rid)
            if other != rid:
                raise ValueError(f'{rid}: alias {alias} already belongs to {other}')
    for r in records.values():
        r['consumers'].sort(key=lambda c: (c['path'], c['line'], c['symbol']))
    result = {'schema': 1, 'records': sorted(records.values(), key=lambda r: r['id'])}
    return result, Counter(r['kind'] for r in records.values()), Counter(r['origin'] for r in records.values()), areas


def duplicate_facts(registry):
    """List equal address identities and same-struct layout slots for semantic review."""
    found = {}
    for r in registry['records']:
        if r['kind'] in ('func', 'data', 'cfi_table', 'cfi_route'):
            owner = r['space']
        elif r['kind'] in ('off', 'size'):
            owner = r['struct']
        else:
            continue
        key = (r['kind'], owner, json.dumps(r['value'], sort_keys=True))
        found.setdefault(key, []).append(r['id'])
    return [(kind, owner, json.loads(value), ids) for (kind, owner, value), ids in
            sorted(found.items()) if len(ids) > 1]


def validate_distinct_groups(registry, directory):
    """Equal addresses and same-struct offsets need one ID or an exact exception."""
    path = directory / 'distinct_facts.json'
    exceptions = json.loads(path.read_text()) if path.exists() else {'distinct': []}
    if not isinstance(exceptions.get('distinct'), list):
        raise ValueError(f'{path}: distinct must be a list')
    approved = {}
    for entry in exceptions['distinct']:
        if not isinstance(entry, dict) or set(entry) != {'ids', 'reason'}:
            raise ValueError(f'{path}: malformed distinct-fact exception')
        ids, reason = entry['ids'], entry['reason']
        if (not isinstance(ids, list) or len(ids) < 2 or any(not isinstance(i, str) for i in ids)
                or ids != sorted(set(ids)) or not isinstance(reason, str)
                or not reason.strip() or '\n' in reason):
            raise ValueError(f'{path}: invalid distinct-fact ids or reason')
        key = tuple(ids)
        if key in approved:
            raise ValueError(f'{path}: repeated exception {ids}')
        approved[key] = reason
    duplicate_groups = {tuple(sorted(ids)) for _, _, _, ids in duplicate_facts(registry)}
    unexplained = duplicate_groups - approved.keys()
    stale = approved.keys() - duplicate_groups
    if unexplained:
        raise ValueError(f'equal facts without distinct-fact reason: {sorted(unexplained)}')
    if stale:
        raise ValueError(f'{path}: stale distinct-fact exception: {sorted(stale)}')


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument('--check', action='store_true', help='verify generated registry matches fragments')
    ap.add_argument('--extract-core-bound', action='store_true', help='regenerate core_bound.json from pinned baseline')
    ap.add_argument('--dupes', action='store_true', help='report equal addresses/layout slots under different IDs without writing')
    args = ap.parse_args()
    try:
        if args.extract_core_bound:
            output = FRAGMENTS / 'core_bound.json'
            extracted = (json.dumps(extract_core_bound(), indent=2) + '\n').encode()
            if args.check:
                if not output.exists() or output.read_bytes() != extracted:
                    raise ValueError(f'{output}: stale core extraction')
            else:
                output.write_bytes(extracted)
        registry, kinds, origins, areas = merge(FRAGMENTS, json.loads((ROOT / 'ps5/fw/corpus.json').read_text()))
        content = json.dumps(registry, indent=2) + '\n'
        if args.check:
            validate_distinct_groups(registry, FRAGMENTS)
        if args.check:
            if not OUTPUT.exists() or OUTPUT.read_text() != content:
                raise ValueError(f'{OUTPUT}: stale merged registry')
        elif not args.dupes:
            OUTPUT.write_text(content)
        if args.dupes:
            duplicates = duplicate_facts(registry)
            print(f'duplicate fact groups: {len(duplicates)}')
            for kind, owner, value, ids in duplicates:
                print(f'{kind}/{owner} {value}: ' + ', '.join(ids))
        for label, count in (('kind', kinds), ('origin', origins), ('area', areas)):
            print(label + ': ' + ', '.join(f'{k}={count[k]}' for k in sorted(count)))
        return 0
    except (OSError, ValueError, KeyError, TypeError, json.JSONDecodeError) as error:
        print(f'ps5-fw-registry: {error}', file=sys.stderr)
        return 1


if __name__ == '__main__':
    sys.exit(main())
