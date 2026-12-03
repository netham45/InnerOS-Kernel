#!/usr/bin/env python3
"""Host gate for pinned-source extraction and PS5 firmware registry merging."""
from collections import Counter
import importlib.util
import json
from pathlib import Path
import re
import sys
import subprocess
from functools import cache
import tempfile

ROOT = Path(__file__).resolve().parents[1]
SPEC = importlib.util.spec_from_file_location('ps5_fw_registry', ROOT / 'tools/ps5-fw-registry.py')
registry = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(registry)
FRAGMENT = ROOT / 'ps5/fw/registry.d/core_bound.json'
BASELINE = '62bc541a997d7ccd7a31bf27dc291d261209c683'


@cache
def baseline_source(path):
    """Read the pinned pre-cutover C and ledger independently of the extractor."""
    result = subprocess.run(['git', 'show', f'{BASELINE}:{path}'], cwd=ROOT,
                            check=True, capture_output=True, text=True)
    return tuple(result.stdout.splitlines())


def source_record_checks(records):
    """Independently read C X-macros and literal sites; do not call extractor here."""
    table = baseline_source('core/target/ps5/ps5_bound_table.h')
    expected = {}
    block = None
    counts = Counter()
    for lineno, text in enumerate(table, 1):
        start = re.match(r'#define PS5_BOUND_(KIMPORTS|KABI_OFFSETS|KABI_SIZES|KABI_CONSTS)\(X\)', text)
        if start:
            block = start[1]
            continue
        if block is not None:
            call = re.search(r'\bX\(([^)]+)\)', text)
            if call:
                parts = [part.strip() for part in call[1].split(',')]
                counts[block] += 1
                if block == 'KIMPORTS':
                    rid = 'ps5.data.M_TEMP' if parts[0] == 'm_lkl' else 'kimports.' + parts[0]
                    v = int(parts[2].removesuffix('ull'), 0)
                    kind = 'func' if parts[1] == 'T' else 'data'
                elif block == 'KABI_OFFSETS':
                    rid, v, kind = f'kabi.offset.{parts[0]}.{parts[1]}', int(parts[2], 0), 'off'
                elif block == 'KABI_SIZES':
                    rid, v, kind = 'kabi.size.' + parts[0], int(parts[1], 0), 'size'
                else:
                    rid, v, kind = 'kabi.constant.' + parts[0], int(parts[1], 0), 'const'
                expected[rid] = (kind, v, lineno)
            if not text.rstrip().endswith('\\'):
                block = None
    assert counts == {'KIMPORTS': 107, 'KABI_OFFSETS': 115, 'KABI_SIZES': 15, 'KABI_CONSTS': 21}, counts
    assert len(expected) == 258, len(expected)
    for rid, (kind, value, lineno) in expected.items():
        assert rid in records, rid
        r = records[rid]
        assert (r['kind'], int(r['value'], 16)) == (kind, value), rid
        assert any(c['path'] == 'core/target/ps5/ps5_bound_table.h' and c['line'] == lineno
                   for c in r['consumers']), rid
    stathz = re.search(r'^#define PS5_BOUND_STATHZ\s+(0x[\da-f]+)', '\n'.join(table), re.M)
    assert stathz and records['symbol.stathz']['value'] == stathz[1]
    ledger = json.loads('\n'.join(baseline_source('ps5/iface/ps5_bindings.json')))
    indexed = {r['id']: r for r in ledger['records']}
    for rid, (kind, value, _) in expected.items():
        if rid == 'ps5.data.M_TEMP':
            assert int(ledger['helpers']['M_TEMP']['address'], 16) == value
            assert 'ps5-core-table-gen.py:22-25' in records[rid]['notes']
            continue
        ledger_id = rid.replace('kabi.constant.', 'kabi.constant.')
        field = 'address' if kind in ('func', 'data') else 'offset' if kind == 'off' else 'value'
        assert indexed[ledger_id][field] is not None, rid
        assert int(str(indexed[ledger_id][field]), 0) == value, rid

    # All non-derived values have a source literal at each recorded use site;
    # also enforce genuine path:line consumers and duplicate semantic equality.
    for rid, r in records.items():
        assert r['id'] == rid and r['consumers'], rid
        assert isinstance(r['boot_variant'], bool) and r['origin'] in ('fb', 'sony', 'mixed'), rid
        for c in r['consumers']:
            lines = baseline_source(c['path'])
            assert 1 <= c['line'] <= len(lines), (rid, c)
            line = lines[c['line'] - 1]
            if c['path'].endswith('ps5_abi.h') or (c['path'].endswith('ps5_tables.c') and c['symbol'] != 'PS5_BOUND_STATHZ'):
                assert c['symbol'] in line, (rid, c)
            if r['kind'] in ('cfi_route', 'bytes') or 'PS5_BOUND_' in c['symbol']:
                continue
            # A literal may be decimal in generated X macros, or hex in C.
            val = int(r['value'], 16)
            literals = re.findall(r'(?<![A-Za-z_\d])(?:0x[0-9a-fA-F]+|\d+)(?:[uUlL]+)?', line)
            numbers = {int(re.sub(r'[uUlL]+$', '', s), 0) for s in literals}
            if (rid in expected or c['path'].endswith('ps5_tables.c') or
                    c['path'].endswith('ps5_abi.h') or c['path'].endswith('ps5_stage.c')):
                assert val in numbers or ('PS5_BOUND_STATHZ' in c['symbol']), (rid, c, val)

    abi = '\n'.join(baseline_source('core/target/ps5/ps5_abi.h'))
    for name, rid in {'PS5_TD_PROC': 'kabi.offset.thread.td_proc',
                      'PS5_TD_RETVAL0': 'kabi.offset.thread.td_retval',
                      'PS5_TD_RETVAL1': 'ps5.off.thread.td_retval1',
                      'PS5_PROC_SYSENT': 'kabi.offset.proc.p_sysent',
                      'PS5_SV_FETCH': 'kabi.offset.sysentvec.sv_fetch_syscall_args',
                      'PS5_TEXT_FETCH_RAW': 'ps5.func.fetch_syscall_args',
                      'PS5_TEXT_FETCH_THUNK': 'ps5.func.fetch_syscall_args_thunk',
                      'PS5_RAW_DMEM_UNITS': 'ps5.data.dmem_units',
                      'PS5_RAW_DMEM_AVAILABLE': 'ps5.func.dmem_available',
                      'PS5_RAW_DMAP_PML4_IDX': 'ps5.data.dmap_pml4_idx',
                      'PS5_RAW_DMAP_PDP_IDX': 'ps5.data.dmap_pdp_idx',
                      'PS5_RAW_EH_REGISTER': 'ps5.func.eventhandler_register',
                      'PS5_RAW_EH_FIND': 'ps5.func.eventhandler_find_list',
                      'PS5_RAW_EH_DEREGISTER': 'ps5.func.eventhandler_deregister',
                      'PS5_CFI_TABLE_RAW': 'ps5.cfi.table.syscall',
                      'PS5_CFI_TABLE_LAST': 'ps5.const.cfi_table_last',
                      'PS5_DMEM_UNIT_STRIDE': 'ps5.const.dmem_unit_stride',
                      'PS5_DMEM_NUNITS': 'ps5.const.dmem_nunits'}.items():
        m = re.search(r'^#define\s+' + name + r'\s+(0x[\da-fA-F]+|\d+)', abi, re.M)
        assert m and int(records[rid]['value'], 16) == int(m[1], 0), name

    route_text = '\n'.join(baseline_source('core/target/ps5/ps5_cfi_route.h'))
    routes = re.findall(r'\{(0x[\da-f]+)ULL,\s*(0x[\da-f]+),\s*(0x[\da-f]+)ULL,\s*(0x[\da-f]+)ULL\}', route_text)
    names = 'syscall fetch trap retval sendsig dispatch upcall'.split()
    assert len(routes) == len(names)
    for name, raw in zip(names, routes):
        v = {k: f'0x{int(x, 16):x}' for k, x in zip(('table', 'entries', 'thunk', 'landing'), raw)}
        assert records['ps5.cfi.route.core.' + name]['value'] == v
        relative = (int(raw[3], 16) - int(raw[2], 16) - 5) & 0xffffffff
        want = 'e9' + relative.to_bytes(4, 'little').hex() + 'cccccc'
        assert records['ps5.bytes.cfi_thunk_' + name]['value'] == want
        table_name = 'syscall' if name in ('syscall', 'fetch', 'dispatch') else name
        assert int(records['ps5.cfi.table.' + table_name]['value'], 16) == int(raw[0], 16)
    route_macros = {
        'PS5_ROUTE_KERNEL_PMAP_OFFSET': 'ps5.data.kernel_pmap',
        'PS5_ROUTE_DMAP_PML4_SLOT_OFFSET': 'ps5.data.dmap_pml4_idx',
        'PS5_ROUTE_DMAP_PDPT_SLOT_OFFSET': 'ps5.data.dmap_pdp_idx',
        'PS5_ROUTE_PMAP_ROOT_FIELD': 'ps5.off.pmap.pm_pml4',
        'PS5_ROUTE_PMAP_INVALIDATE_ALL': 'ps5.func.pmap_invalidate_all',
        'PS5_ROUTE_ALL_CORE_INSTRUCTION': 'ps5.func.all_core_instruction',
        'PS5_ROUTE_PFN_MASK': 'ps5.const.pfn_mask',
    }
    for name, rid in route_macros.items():
        macro = re.search(r'^#define\s+' + name + r'\s+(0x[0-9a-fA-F]+|\d+)', route_text, re.M)
        assert macro and int(records[rid]['value'], 16) == int(macro[1], 0), name
    landing_size = int(re.search(r'#define PS5_ROUTE_LANDING_BYTES\s+(\d+)', route_text)[1])
    assert records['ps5.bytes.cfi_landing_stock']['value'] == 'cc' * landing_size
    for name in ('WRITABLE', 'HUGE', 'XOTEXT', 'NX'):
        shift = re.search(r'#define PS5_PAGE_' + name + r'\s+\(1ULL << (\d+)\)', route_text)
        assert shift and int(records['ps5.const.page_' + name.lower()]['value'], 16) == 1 << int(shift[1])
    assert 'ps5.bytes.cfi_landing_prefix' not in records
    assert 'ps5.bytes.cfi_landing_suffix' not in records
    thunk = int(records['ps5.func.fetch_syscall_args_thunk']['value'], 16)
    target = int(records['ps5.func.fetch_syscall_args']['value'], 16)
    assert records['ps5.bytes.stock_fetch_thunk']['value'] == 'e9' + (((target - thunk - 5) & 0xffffffff).to_bytes(4, 'little').hex())

    # The seven hand-decided ABI fields are read from assignments, not from the extractor.
    tables = '\n'.join(baseline_source('core/target/ps5/ps5_tables.c'))
    manual = re.findall(r'abi->(\w+)\s*=\s*(0x[\da-f]+|\d+);', '\n'.join(tables.splitlines()[305:312]))
    assert len(manual) == 7, manual
    for field, raw in manual:
        if field.startswith('sizeof_'):
            rid = 'kabi.size.' + field[7:]
        elif field.startswith('k_'):
            rid = 'ps5.const.' + field[2:]
        else:
            s, member = field.split('_', 1)
            rid = f'kabi.offset.{s}.{member}'
        assert int(records[rid]['value'], 16) == int(raw, 0), rid






def run():
    raw = FRAGMENT.read_bytes()
    fresh = (json.dumps(registry.extract_core_bound(), indent=2) + '\n').encode()
    assert raw == fresh, 'core_bound.json differs byte-for-byte from pinned-source extraction'
    fragment = json.loads(raw)
    assert fragment['schema'] == 1 and fragment['area'] == 'core_bound'
    records = {r['id']: r for r in fragment['records']}
    assert len(records) == len(fragment['records']), 'duplicate fragment IDs'
    source_record_checks(records)
    sample = records['kimports.copyin']
    duplicate = dict(sample, id='ps5.func.copyin_alias')
    assert len(registry.duplicate_facts({'records': [sample, duplicate]})) == 1
    corpus = json.loads((ROOT / 'ps5/fw/corpus.json').read_text())
    merged, kinds, origins, areas = registry.merge(ROOT / 'ps5/fw/registry.d', corpus)
    registry.validate_distinct_groups(merged, ROOT / 'ps5/fw/registry.d')
    assert json.loads((ROOT / 'ps5/fw/registry.json').read_text()) == merged, 'stale generated registry'
    assert areas['core_bound'] == len(records)
    assert len(merged['records']) <= sum(areas.values())
    golden = next(i for i in corpus['images'] if i['golden'])
    for r in merged['records']:
        if r['kind'] in ('func', 'data'):
            v = int(r['value'], 16)
            lo, hi = (0, int(golden['text_end'], 16)) if r['kind'] == 'func' else (int(golden['data_start'], 16), golden['size'])
            assert lo <= v < hi, r['id']
    record_ids = {r['id'] for r in merged['records']}
    alias_owners = {}
    for r in merged['records']:
        for alias in r.get('aliases', []):
            assert alias not in record_ids
            assert alias_owners.setdefault(alias, r['id']) == r['id'], alias
    with tempfile.TemporaryDirectory() as temp:
        folder = Path(temp)
        fixture = {'schema': 1, 'area': 'core_bound',
                   'records': [records['kimports.copyin'], records['kimports.copyout']]}
        (folder / FRAGMENT.name).write_text(json.dumps(fixture))
        duplicate = dict(records['kimports.copyin'])
        duplicate['value'] = '0x1'
        (folder / 'conflict.json').write_text(json.dumps({'schema': 1, 'area': 'conflict', 'records': [duplicate]}))
        try:
            registry.merge(folder, corpus)
        except ValueError as error:
            assert 'conflicting duplicate' in str(error), error
        else:
            raise AssertionError('conflicting duplicate was accepted')
        (folder / 'conflict.json').unlink()
        alias_record = dict(records['kimports.copyin'], aliases=['helpers.test_copyin'])
        (folder / 'alias.json').write_text(json.dumps({'schema': 1, 'area': 'alias', 'records': [alias_record]}))
        union, _, _, _ = registry.merge(folder, corpus)
        mapped = {r['id']: r for r in union['records']}
        assert mapped['kimports.copyin']['aliases'] == ['helpers.test_copyin']
        alias_record['aliases'] = ['kimports.copyout']
        (folder / 'alias.json').write_text(json.dumps({'schema': 1, 'area': 'alias', 'records': [alias_record]}))
        try:
            registry.merge(folder, corpus)
        except ValueError as error:
            assert 'also a record ID' in str(error), error
        else:
            raise AssertionError('record ID also accepted as alias')
        (folder / 'alias.json').unlink()
        duplicate = dict(records['kimports.copyin'], id='ps5.func.copyin_distinct')
        (folder / 'equal.json').write_text(json.dumps({'schema': 1, 'area': 'equal', 'records': [duplicate]}))
        equal, _, _, _ = registry.merge(folder, corpus)
        try:
            registry.validate_distinct_groups(equal, folder)
        except ValueError as error:
            assert 'without distinct-fact reason' in str(error), error
        else:
            raise AssertionError('unjustified duplicate address identity accepted')
        distinct = {'schema': 1, 'area': 'distinct_facts', 'records': [],
                    'distinct': [{'ids': ['kimports.copyin', 'ps5.func.copyin_distinct'],
                                  'reason': 'Synthetic independently named test facts.'}]}
        (folder / 'distinct_facts.json').write_text(json.dumps(distinct))
        registry.validate_distinct_groups(equal, folder)
    print('PASS pinned-source extraction, registry merge, envelopes, conflict rejection')
    print('kind:', ', '.join(f'{k}={v}' for k, v in sorted(kinds.items())))
    print('origin:', ', '.join(f'{k}={v}' for k, v in sorted(origins.items())))
    print('area:', ', '.join(f'{k}={v}' for k, v in sorted(areas.items())))


if __name__ == '__main__':
    try:
        run()
    except (AssertionError, ValueError, KeyError, OSError) as error:
        print(f'FAIL ps5_fw_registry_host: {error}', file=sys.stderr)
        sys.exit(1)
