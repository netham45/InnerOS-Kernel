#!/usr/bin/env python3
"""Render the actual core/loader FreeBSD boundary as Markdown and machine-readable JSON.

The source scanner is tools/bsd_iface_extract.py.  KPI citations and native 11.4
values are evidence, not substitutes for source extraction.  No PS5 target is run.
"""

import argparse
import hashlib
import importlib.util
import json
import re
import sys
from collections import Counter
from pathlib import Path

import bsd_iface_extract

ROOT = Path(__file__).resolve().parents[1]
CATEGORIES = (
    'kimports', 'kabi_offset', 'kabi_size', 'kabi_constant', 'symbol',
    'inline', 'loader', 'hook',
)
AREA = {
    'core/entry/': 'control syscall / core state machine',
    'core/host/': 'LKL host callback / worker',
    'core/vec/': 'FreeBSD syscall, trap or signal vector',
    'core/proc/': 'native endpoint / reaper',
    'core/mm/': 'Linux page projection / fault',
    'core/net/': 'socket / upcall',
    'core/dev/': 'device / fd transport',
    'core/frame/': 'Linux physical frame backing',
    'core/console/': 'console / ring',
    'kmod/': 'native loader (not the portable blob)',
}
NATIVE_ABSENT = {
    'sysentvec.sv_onexit': {'11.4'},
    'sysentvec.sv_ontdexit': {'11.4'},
    'sysentvec.sv_onexec': {'11.4'},
    'syscall_args.narg': {'14.4'},
    'syscall_args.original_code': {'11.4'},
    'proc.p_handler': {'11.4', '14.4'},
}
LOCK_WORDS = re.compile(r'\b(?:lock|unlock|sx_[xs]|mtx_|critical_|lease|onfault|witness|interrupt|spl)\w*\b', re.I)
ERROR_WORDS = re.compile(r'\b(?:error|err|ENOMEM|EINVAL|EFAULT|EBUSY|ENOSYS|NULL|fail|returns?)\b', re.I)


def checker_module(root):
    spec = importlib.util.spec_from_file_location('ps5_table_check', root / 'tools/ps5-table-check.py')
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def split_md_row(line):
    """Split a Markdown row, retaining pipes inside backtick-quoted C expressions."""
    fields, field, ticks = [], [], False
    for ch in line.strip().strip('|'):
        if ch == '`':
            ticks = not ticks
        if ch == '|' and not ticks:
            fields.append(''.join(field).strip())
            field = []
        else:
            field.append(ch)
    fields.append(''.join(field).strip())
    return fields


def kpi_evidence(root):
    rows, hooks = {}, {}
    section = None
    for line_number, line in enumerate((root / 'docs/KERNEL_LKL_KPI.md').read_text().splitlines(), 1):
        if line.startswith('## '):
            section = line[3:]
        if line.startswith('### Vector hook signatures'):
            section = 'vector_hooks'
        if not line.startswith('| `'):
            continue
        columns = split_md_row(line)
        name = columns[0].strip('`')
        if section and section.startswith('1. Import table') and len(columns) >= 7:
            rows[name] = {
                'native_symbol': columns[1].strip('`'),
                'group': columns[2],
                'native_11': columns[3],
                'native_14': columns[4],
                'adapter_14': columns[5],
                'notes': ' | '.join(columns[6:]),
                'source': f'docs/KERNEL_LKL_KPI.md:{line_number}',
            }
        if section == 'vector_hooks' and len(columns) >= 4:
            hooks[name] = {
                'signature': columns[1], 'native_11': columns[2],
                'native_14': columns[3], 'source': f'docs/KERNEL_LKL_KPI.md:{line_number}',
            }
    return rows, hooks


def audit_contract(entries, header):
    """No new table import/offset/size/constant can silently evade the inventory."""
    ids = [entry['id'] for entry in entries]
    if len(ids) != len(set(ids)):
        raise ValueError('duplicate interface IDs: ' + ', '.join(sorted(n for n, count in Counter(ids).items() if count > 1)))
    names = set(ids)
    expected = {
        *(f'kimports.{name}' for name in header['kimports_required'] + header['kimports_optional'] + header['kimports_loader']),
        *(f'kabi.offset.{struct}.{field}' for struct, field in header['kabi_offsets'] + header['kabi_optional']),
        *(f'kabi.size.{name}' for name in header['kabi_sizes']),
        *(f'kabi.constant.{name}' for name in header['kabi_consts']),
    }
    actual = {id_ for id_ in names if id_.startswith(('kimports.', 'kabi.'))}
    missing, stale = sorted(expected - actual), sorted(actual - expected)
    if missing or stale:
        raise ValueError(f'uninventoried header interfaces: missing={missing}; stale={stale}')
    bad = sorted(entry['id'] for entry in entries if entry.get('category') not in CATEGORIES)
    if bad:
        raise ValueError(f'unknown categories: {bad}')
    for entry in entries:
        if not isinstance(entry.get('declaration'), dict) or not isinstance(entry.get('sites'), list):
            raise ValueError(f"{entry['id']}: missing declaration/sites source evidence")
        if entry['category'] == 'kimports' and entry.get('required') != (
                entry['name'] in header['kimports_required']):
            raise ValueError(f"{entry['id']}: required/optional conflicts with header")
        if entry['category'] == 'kabi_offset' and entry.get('required') != (
                tuple(entry['name'].split('.', 1)) in header['kabi_offsets']):
            raise ValueError(f"{entry['id']}: offset optionality conflicts with header")


def native_availability(entry, template, kpi):
    category, name = entry['category'], entry['name']
    if category == 'kabi_offset':
        native = template['kabi']['offsets'].get(name)
        status = {}
        for tier in ('11.4', '14.4'):
            if tier in NATIVE_ABSENT.get(name, ()):
                status[tier] = 'absent (optional; LKL_KABI_ABSENT)'
            elif tier == '11.4' and native in (None, 0xffffffff):
                status[tier] = 'absent in native 11.4 table (check optionality)'
            elif tier == '11.4':
                status[tier] = f'present; native 11.4 offset {native} (template)'
            else:
                status[tier] = 'present in native 14.4 loader table (value computed from headers)'
        return status
    if category == 'kabi_size':
        n = template['kabi']['sizes'].get(name)
        return {'11.4': f'present; native sizeof={n} (template)',
                '14.4': 'present; native sizeof from loader headers'}
    if category == 'kabi_constant':
        n = template['kabi']['consts'].get(name)
        return {'11.4': f'present; native value {n} (template)',
                '14.4': 'present; native value from loader headers'}
    if category == 'kimports':
        row = kpi.get(name)
        if row:
            native_11 = ('adapter; ' if 'no such function' in row['native_11'] else 'present; ') + row['native_11']
            native_14 = 'present; ' + row['native_14']
            if row['adapter_14'].strip().lower() != 'no':
                native_14 += '; adapter: ' + row['adapter_14']
            return {'11.4': native_11, '14.4': native_14}
        if name in template['kimports']:
            provider = any(site['role'] == 'provider' and site['path'].startswith('kmod/')
                           for site in entry['sites'])
            return {'11.4': 'present in native 11.4 table (template)',
                    '14.4': 'provided by native loader (source site)' if provider else
                    'native 14.4 provider not established by source evidence'}
    hook_name = 'sy_call_t' if name == 'sysent.sy_call' else name.rsplit('.', 1)[-1]
    if category == 'hook' and hook_name in kpi:
        return {'11.4': kpi[hook_name]['native_11'], '14.4': kpi[hook_name]['native_14']}
    native_sites = any(site['path'].startswith('kmod/') for site in entry['sites'])
    declared = entry['declaration'].get('path', '').startswith('kmod/')
    status = ('referenced by native loader source; tier-specific branch and linked-symbol availability require site review'
              if native_sites or declared else 'not established by native source evidence for this tier')
    return {'11.4': status, '14.4': status}


def ps5_status(entry, header, checker):
    category, name = entry['category'], entry['name']
    if category == 'kimports':
        required = name in header['kimports_required']
        return {'checker_key': 'kimports.' + name,
                'coverage': 'required address / bounds' if required else 'optional address / bounds',
                'status': 'PS5 dump not supplied; untested',
                'loader_supplied': name in header['loader_supplied']}
    if category == 'kabi_offset':
        required = tuple(name.split('.', 1)) in header['kabi_offsets']
        known = checker.KNOWN_PS5.get(name)
        return {'checker_key': 'kabi.offsets.' + name,
                'coverage': 'required offset / bounds / alignment' if required else 'optional offset / bounds / alignment',
                'status': 'known PS5 expected value; unverified against dump' if known is not None else 'PS5 dump not supplied; untested',
                'known_expected': f'0x{known:x}' if known is not None else None}
    if category in ('kabi_size', 'kabi_constant'):
        key = 'sizes' if category == 'kabi_size' else 'consts'
        return {'checker_key': f'kabi.{key}.{name}',
                'coverage': 'required size bounds' if key == 'sizes' else 'required constant range',
                'status': 'PS5 dump not supplied; untested'}
    if category == 'hook' and name.startswith(('sysentvec.', 'sysent.')):
        return {'checker_key': 'kabi.offsets.' + name,
                'coverage': 'hook field offset is checked; callback implementation and dispatch are not',
                'status': 'PS5 dump not supplied; hook behavior not tested'}
    return {'checker_key': None, 'coverage': 'not checked by ps5-table-check.py',
            'status': 'requires source review / native validation; no PS5 run'}


def context_and_contract(entry, root, notes):
    contexts, lock_sites, error_sites = set(), [], []
    cache = {}
    for site in entry['sites']:
        path = site['path']
        for prefix, label in AREA.items():
            if path.startswith(prefix):
                contexts.add(label)
        if path not in cache:
            try:
                cache[path] = (root / path).read_text().splitlines()
            except (OSError, UnicodeDecodeError):
                cache[path] = []
        lines = cache[path]
        try:
            index = int(site['line']) - 1
        except (TypeError, ValueError):
            continue
        if 0 <= index < len(lines):
            for offset in (-3, -2, -1, 0, 1, 2, 3):
                i = index + offset
                if not 0 <= i < len(lines):
                    continue
                text = lines[i].strip()
                if LOCK_WORDS.search(text):
                    lock_sites.append(f'{path}:{i + 1}: {text}')
                if ERROR_WORDS.search(text) and (offset == 0 or '=' in text or 'return' in text):
                    error_sites.append(f'{path}:{i + 1}: {text}')
    def unique(items):
        return list(dict.fromkeys(items))
    return {
        'call_contexts': sorted(contexts) or ['no classified core/loader call site; inspect sites'],
        'locking_and_lease': {'source_evidence': unique(lock_sites),
                              'rule': 'Linux kernel atomics/locks require the single CPU lease; documented lease-free helpers may use compiler atomics only (docs/KERNEL_LKL_KPI.md §Host-called Linux helpers and the CPU lease). A BSD call has no presumed lease or lock state without cited site evidence.',
                              'scope': 'local source excerpts only; not proof of a lock held across a call'},
        'error_contract': {'return_type_or_signature': entry.get('signature') or entry['declaration'].get('text', ''),
                           'source_evidence': unique(error_sites),
                           'notes': notes or entry.get('source_contract', '') or 'No per-call errno/NULL contract stated in source; inspect the cited call sites.'},
    }


def short_name(entry):
    """Stable readable test selector; content hash is only a collision suffix."""
    if entry['category'] != 'inline':
        return entry['category'] + '.' + entry['name']
    declaration = entry['declaration']
    path = declaration['path']
    native_marker = '/vendor/freebsd-src/sys/'
    if native_marker in path:
        path = 'native/' + path.split(native_marker, 1)[1]
    elif 'build/ifacetest-headers-11/' in path:
        path = 'native11/' + path.split('build/ifacetest-headers-11/', 1)[1]
    else:
        path = path.removeprefix('core/')
    path = path.removesuffix('.c').removesuffix('.h').replace('/', '.')
    site = entry['sites'][0] if entry['sites'] else {}
    function = site.get('function')
    if function:
        name = function
    else:
        text = declaration.get('text', '')
        match = re.search(r'(?:sizeof|__builtin_offsetof|offsetof)\s*\(\s*(?:struct\s+)?([A-Za-z_]\w*)', text)
        name = 'layout.' + match[1] if match else entry['id'].split('.')[-2]
    kind = '.gs' if '%%gs:' in declaration.get('text', '') else ''
    return 'inline.' + path + '.' + name + kind


def assign_short_names(entries):
    bases = [short_name(entry) for entry in entries]
    counts = Counter(bases)
    for entry, base in zip(entries, bases):
        name = base
        if counts[base] > 1:
            name += '.' + hashlib.sha256(entry['id'].encode()).hexdigest()[:6]
        if len(name) >= 64:
            # Keep the readable native/source prefix while honoring the fixed
            # ioctl ABI; the semantic ID makes the shortened selector unique.
            name = name[:51] + '.' + hashlib.sha256(entry['id'].encode()).hexdigest()[:10]
        entry['short_name'] = name
    names = [entry['short_name'] for entry in entries]
    if len(names) != len(set(names)):
        raise ValueError('duplicate interface short name')


def build(root, elf=None):
    checker = checker_module(root)
    header = checker.parse_headers(root / 'core/include')
    source = bsd_iface_extract.extract(root)
    diagnostics = source.get('diagnostics', {})
    errors = [item for issues in diagnostics.values() for item in issues
              if isinstance(item, dict) and item.get('severity') == 'error']
    if errors:
        raise ValueError(f'extractor reports unresolved source interface(s): {errors}')
    entries = source['entries']
    audit_contract(entries, header)
    template = json.loads((root / 'tools/ps5-table-check.template-11.4.json').read_text())
    kpi, hooks = kpi_evidence(root)
    enriched = []
    for raw in entries:
        entry = dict(raw)
        if entry['category'] in ('kabi_size', 'kabi_constant'):
            entry['required'] = True
        if entry['category'] == 'kimports':
            entry['interface_kind'] = ('function' if '(*' in entry.get('signature', '')
                                       else 'data symbol / global address')
        name = entry['name']
        hook_name = 'sy_call_t' if name == 'sysent.sy_call' else name.rsplit('.', 1)[-1]
        kpi_row = kpi.get(name) if entry['category'] == 'kimports' else hooks.get(hook_name)
        entry['native'] = native_availability(entry, template, kpi if entry['category'] != 'hook' else hooks)
        entry['ps5_table_check'] = ps5_status(entry, header, checker)
        entry.update(context_and_contract(entry, root, kpi_row['notes'] if kpi_row and 'notes' in kpi_row else ''))
        if kpi_row:
            entry['kpi_reference'] = kpi_row
        if entry['category'] == 'kabi_offset':
            struct, field = name.split('.', 1)
            pointer = field in checker.POINTER_FIELDS.get(struct, ())
            entry['field_access'] = sorted({site['role'] for site in entry['sites']
                                            if site['role'] in ('reader', 'writer')})
            entry['invariant'] = ('Optional ABSENT allowed; ' if not entry['required']
                                  else 'Required, ABSENT forbidden; ') + (
                'offset < sizeof(struct), if supplied; <= 0xffff; '
                + ('8-byte pointer alignment required' if pointer else
                   'native field layout and width must match the loader table'))
        enriched.append(entry)
    enriched.sort(key=lambda e: (CATEGORIES.index(e['category']), e['id']))
    assign_short_names(enriched)
    totals = dict(sorted(Counter(entry['category'] for entry in enriched).items()))
    data_fields = [entry['id'] for entry in enriched if entry['category'] == 'kimports' and
                   '(*' not in entry.get('signature', '')]
    elf_evidence = {'status': 'not_supplied', 'reason': 'no source-matched ELF was pinned'}
    if elf is not None:
        path = elf.resolve()
        elf_evidence = {'status': 'explicit_binary', 'path': str(path),
                        'sha256': hashlib.sha256(path.read_bytes()).hexdigest(),
                        'evidence': bsd_iface_extract.extract_elf(path),
                        'source_match': 'not established by ELF scan alone'}
    loader_sources = sorted((root / 'kmod/lkl_loader').glob('*.c'))
    cdev_tokens = sorted({match.group(0) for path in loader_sources
                          for match in re.finditer(r'\b(?:make_dev|destroy_dev|d_ioctl|cdevsw)\b',
                                                   checker.strip_comments(path.read_text()))})
    loader_cdev = {'source': [str(path.relative_to(root)) for path in loader_sources],
                   'observed_tokens': cdev_tokens,
                   'status': 'cdev/ioctl loader KPI present; see source entries' if cdev_tokens else
                             'no cdev creation or d_ioctl handler in native loader; bootstrap uses syscall_helper_register'}
    return {'schema_version': 1,
            'provenance': {'method': 'tools/bsd_iface_extract.py + header macros + native KPI citations',
                           'source_sha256': source['source_sha256'],
                           'auxiliary_source_sha256': {
                               path: hashlib.sha256((root / path).read_bytes()).hexdigest()
                               for path in ('tools/bsd-iface-inventory.py',
                                            'tools/bsd_iface_extract.py',
                                            'tools/ps5-table-check.py',
                                            'tools/ps5-table-check.template-11.4.json',
                                            'docs/KERNEL_LKL_KPI.md')},
                           'native_11_table': 'tools/ps5-table-check.template-11.4.json',
                           'native_kpi': 'docs/KERNEL_LKL_KPI.md',
                           'ps5_check': 'tools/ps5-table-check.py',
                           'ps5_dump_available': False},
            'versions': {'kimports': header['kimports_version'], 'kabi': header['kabi_version']},
            'runnable_ids': sorted(entry['id'] for entry in
                                   runnable_entries({'entries': enriched})),
            'totals': totals,
            'extractor_coverage': source.get('coverage', {}),
            'diagnostics': diagnostics,
            'loader_cdev': loader_cdev,
            'elf': elf_evidence,
            'data_kimports': data_fields,
            'entries': enriched}


def markdown(inventory):
    totals = inventory['totals']
    out = ['# BSD interface inventory (source-derived)', '',
           'Generated by `python3 tools/bsd-iface-inventory.py`; the companion JSON contains **every**',
           'declaration, core/loader use site, native-tier provenance and per-interface checker status.',
           'Regenerate the JSON, this page and the interface test catalog after changing the interface. No PS5 test or table dump is claimed.',
           'Native qualification is separate from source availability: `artifacts/bsd-interface-v162-join.json` binds each new or revised ID to executing 11.4 and 14.4 ledger rows. `tests/bsd_iface_inventory_host.py` requires positive checks, zero native/child/command exit statuses and the original command stdout row; a pending proof fails the gate.', '',
           f"KIMPORTS version {inventory['versions']['kimports']}; KABI version {inventory['versions']['kabi']}.", '',
           '## Category totals', '', '| Category | Entries |', '|---|---:|']
    out += [f'| {category} | {totals.get(category, 0)} |' for category in CATEGORIES]
    out += [f"| KIMPORTS data-pointer subset (also counted in kimports) | {len(inventory['data_kimports'])} |", '',
            '### Data symbols and globals carried by KIMPORTS', '',
            ', '.join('`' + name + '`' for name in inventory['data_kimports']) + '.', '',
            f"Source files hashed: {len(inventory['provenance']['source_sha256'])}; ELF evidence: {inventory['elf']['status']}.", '',
            'Extractor coverage: ' + inventory['extractor_coverage'].get('method', 'not recorded') +
            '; preprocessing: ' + inventory['extractor_coverage'].get('preprocessor', 'not recorded') + '.', '',
            '## Evidence and safety boundary', '',
            '- Required/optional imports and offsets follow the current header X-macros. Native 11.4 offsets/sizes/constants are from the committed real native loader table. Native 14.4 values are filled by its loader from native headers; no numeric 14.4 table is assumed.',
            '- Each entry includes native-tier availability and the **PS5 checker coverage versus actual result**. The checker has no real PS5 dump here; except two already documented expected offsets, PS5 values are unknown. A covered field is not a passed field.',
            '- Context/lock/lease and error evidence are source excerpts, not a proof that a lock is held or a call cannot sleep. Interface test design must respect the per-entry source contracts and verify any unproven assumption.',
            '- `symbol`, `inline`, `loader` and `hook` entries outside the two tables have no PS5 table-checker coverage: they must be reviewed separately.', '']
    out.extend(('Native loader cdev/ioctl check: ' + inventory['loader_cdev']['status'] +
                ' (`' + '`, `'.join(inventory['loader_cdev']['source']) + '`). '
                '`kern_ioctl` in KIMPORTS is a guest socket ioctl, not a loader cdev handler.', ''))
    labels = {
        'kimports': 'KIMPORTS functions and data pointers', 'kabi_offset': 'KABI field offsets',
        'kabi_size': 'KABI structure sizes', 'kabi_constant': 'KABI constants',
        'symbol': 'Direct data symbols and global references', 'inline': 'Native inline/macro and layout assumptions',
        'loader': 'Native loader, module, cdev, ioctl and unload KPIs',
        'hook': 'Syscall-vector, trap and signal hooks',
    }
    def one_line(value):
        return ' '.join(str(value).split())

    for category in CATEGORIES:
        out.extend((f'## {labels[category]}', ''))
        for entry in inventory['entries']:
            if entry['category'] != category:
                continue
            out.extend((f"### `{entry['id']}`", ''))
            decl, native, checker = (entry['declaration'], entry['native'],
                                     entry['ps5_table_check'])
            out.append(f"- Declaration: `{decl.get('path', '?')}:{decl.get('line', '?')}` — `{one_line(decl.get('text', ''))}`.")
            out.append(f"- Short test name: `{entry['short_name']}`.")
            if entry.get('signature'):
                out.append(f"- Signature: `{one_line(entry['signature'])}`; native header: `{entry.get('header') or 'not established'}`.")
            if 'required' in entry:
                out.append('- Loader table: **' + ('required' if entry['required'] else 'optional / ABSENT allowed') + '**.')
            if entry.get('source_contract'):
                out.append('- Source contract: ' + one_line(entry['source_contract']))
            if entry.get('invariant'):
                out.append('- Field access: ' + (', '.join(entry['field_access']) or 'no direct core field access') +
                           '; invariant: ' + entry['invariant'] + '.')
            out.extend(('- Native 11.4: ' + one_line(native['11.4']),
                        '- Native 14.4: ' + one_line(native['14.4'])))
            check_text = checker['coverage'] + '; ' + checker['status']
            if checker.get('known_expected'):
                check_text += '; documented expectation ' + checker['known_expected']
            out.append('- PS5 table checker: ' + check_text + '.')
            out.append('- Context: ' + ', '.join(entry['call_contexts']) + '.')
            if entry['sites']:
                out.append('- Source call/access/provider sites:')
                for site in entry['sites']:
                    function = f" in {site['function']}" if site.get('function') else ''
                    out.append(f"  - `{site['path']}:{site['line']}` {site['role']}{function}: `{one_line(site['expression'])}`")
            else:
                out.append('- Source call/access/provider sites: declaration-only (no use found).')
            lock = entry['locking_and_lease']
            out.append('- Lock and CPU lease: ' + one_line(lock['rule']))
            if lock['source_evidence']:
                out.append('  - Nearby source evidence: ' + '; '.join(
                    '`' + one_line(x) + '`' for x in lock['source_evidence']))
            error = entry['error_contract']
            out.append('- Return/error contract: ' + one_line(error['notes']) +
                       '; declared return/signature `' + one_line(error['return_type_or_signature']) + '`.')
            if error['source_evidence']:
                out.append('  - Nearby error-handling evidence: ' + '; '.join(
                    '`' + one_line(x) + '`' for x in error['source_evidence']))
            out.append('')
    out.extend(('## Regeneration and host guard', '',
                'Run `python3 tools/bsd-iface-inventory.py` to write this page, the companion JSON and the C test catalog.',
                '`python3 tests/bsd_iface_inventory_host.py` checks a freshly extracted inventory against both',
                'tracked outputs and verifies that a newly introduced header import cannot escape the coverage audit.', ''))
    out.extend(('## Native interface unit runner', '',
                'The default-off `kmod/lkl_ifacetest` module builds inside the matching FreeBSD tier with',
                '`make -C kmod/lkl_ifacetest LKL_CORE_TEST=1`; build the CLI and native cancellation',
                'driver with `make -C tools/lkl-ifacetest all iface-regress`.',
                'Load explicitly with `kldload ./kmod/lkl_ifacetest/lkl_ifacetest.ko`.',
                'The three blob entry/fault cases additionally require a sealed test blob at',
                '`/boot/modules/lkl-core.bin` and a loader built with `LKL_CORE_TEST=1` and',
                '`LKL_LOADER_TEST_ACCESS=1` installed at `/boot/modules/lkl_loader.ko`.',
                'Each owns a fresh loader load/unload; foreign loaded state is never reset or reused.',
                'The root-only `/dev/lkl_ifacetest` accepts the versioned `IFACE_IOCTL_RUN` protocol.',
                '`lkl-ifacetest list`, `run INVENTORY_ID`, `run SHORT_NAME`, `run --category CATEGORY`',
                'and `run --all` select the generated catalog. `--tier`, `--jsonl` and `--timeout-ms`',
                '(1–5000 ms) annotate records, select output and bound each child.',
                'Use a new JSONL filename for every attempt; never overwrite failed evidence.',
                'Exit 0 means all selected tests passed, 1 means a failed or NOT_IMPLEMENTED test, and 2 means',
                'usage, selector or device/output preconditions failed. JSONL includes the inventory ID,',
                'stable short name, backend, status, observed errno, check counts, real child exit/signal,',
                'and `drain_status`, `drain_errno`, `drain_timeout_ms` for the owned-token drain attempt.',
                '',
                'Each native test runs in a dedicated CLI child. Potentially blocking native operations',
                'use an owned supervisor or reaped child: the CLI wait is interruptible/deadline-bounded,',
                'but an already executing native WAITOK/VFS operation is never claimed forcibly unwound.',
                'Async cleanup retains its result, control token and module ownership until real retirement;',
                'unload refuses while jobs, native destructors or vector leases remain.',
                'Before another case, the CLI proves its previous token and child drained, requesting',
                'cancellation if needed and sleeping between STATUS checks (no busy-wait). This gets at',
                'most one additional `--timeout-ms` interval after the bounded child wait/reap.',
                'If drain is not proved, the case and run fail; stderr names the stuck case and counts',
                'the selected `not_executed` remainder. No remaining ID is called a pass or a skip, and',
                'no follow-on EBUSY errors are fabricated as independently executed case failures.',
                'Six hook cases use ARM/real user trigger/COLLECT against a private syscall-vector clone.',
                'Thread-detach uses native SINGLE_EXIT with a controlled parked pthread, then restores',
                'the original vector and reaps the dedicated CLI child; callbacks run through real native KPIs.',
                'Critical nesting is compared with entry state and VNET scope is validated before VNET use.',
                '`iface-regress` SIGKILLs a real CLI at controlled fixture gates, attempts concurrent unload,',
                'and checks token cancellation and bounded drain; evidence is required on both tiers.',
                'No VM reset is a cleanup boundary. Source dependency metadata distinguishes actual native',
                'bindings, test-only observer dependencies, reconciled name collisions and assertion-only',
                'dependencies. NDINIT valid/error paths check its panic precondition; panic is never triggered.',
                '',
                '`python3 tests/bsd_ifacetest_host.py` exercises the CLI/ABI/JSONL paths with `--mock`.',
                'A mock-backend pass qualifies only that host model, never native FreeBSD behavior.',
                'Native 14.4 and 11.4 execution evidence must be recorded separately before qualification.',
                'Nothing in this track runs on the PS5.', ''))
    out.extend(('### Native historical inventory qualification', '',
                'The previously sealed 660-row inventory had 657 runnable contracts and three source-proved',
                'name collisions reviewed and approved by Main. `artifacts/bsd-interface-false-joins.json`',
                'preserves each rejected declaration match and its exact source-line explanation.',
                'All 657 previously runnable IDs passed on both FreeBSD 11.4 and 14.4, with zero failed or',
                'NOT_IMPLEMENTED rows, successful unloads and no panic. Each tier also passed 88 real',
                'CLI-SIGKILL/concurrent-unload regressions: eight category cases and 40 resource classes',
                'at fixture-held and finish gates. In-flight unload refused with EBUSY; controller-exit',
                'cancellation drained the owned token before successful final unload, without a reset.',
                '`artifacts/loader7-iface-current-1794514886496194310/summary.json` indexes the exact',
                'historical native ledgers, original failed attempts, module hashes and banked archives.',
                '`artifacts/bsd-interface-605-join.json` accounts for every original 605 contract.',
                'The v16.1 delta and retired calls are recorded separately in',
                '`artifacts/bsd-interface-v161-join.json`; earlier native results do not qualify new rows.',
                'The subsequent LDT/segment-ABI delta is recorded in',
                '`artifacts/bsd-interface-v162-join.json`: six added contracts and two revised',
                'layout-assertion identities each require real execution on both native tiers.',
                'The catalog follows actual loader use: VM_WAIT, vm_wait and VM_ALLOC_WAITOK',
                'retire with the bounded NOWAIT/reclaim/pause ladder, not as skipped tests.',
                'MAX, pause("lklpg"), tick_sbt, the timer-registry assertion and the v2 census',
                'layouts have executing native cases; their tier-specific receipts are indexed by that join.',
                'The later optional thread_unwind_safe import and its four native thread-field',
                'dependencies also receive distinct native execution records.',
                'These are native fixture results, not universal timing guarantees or PS5 qualification.',
                'The v16.3 checkpoint source delta is recorded in',
                '`artifacts/bsd-interface-v163-checkpoint-delta.json`. Its newly extracted',
                'native-binding rows were not executed at the FIRST checkpoint; no v16.2',
                'pass was carried forward or reclassified as a skip. Later uninterrupted',
                '697-ID native suites passed on 14.4 and 11.4 (receipts:',
                '`artifacts/loader8-v163-iface-697-followup-20261115-1/runner14-formal/`',
                'and `artifacts/loader8-v163-iface-697-followup-20261115-1/runner11-formal/`);',
                'the stock 11.0 suite passed separately (receipt:',
                '`artifacts/loader8-native110-v163-20261115-1/runner11-kabi11-isolation3-formal/`).',
                'These are native per-interface proofs, not PS5 console results.',
                'The subsequent optional GDT-base imports and page-daemon paths bring the',
                f'source inventory to {len(inventory["entries"])} IDs '
                f'({len(inventory["runnable_ids"])} runnable). Each of those eight added IDs',
                'has an individual streamed native RESULT on stock 14.4, 11.4 and 11.0,',
                'with original receipt hashes and compiled-source checksums in',
                '`artifacts/bsd-interface-v163-hostops-native-proof.json`.',
                'The socket bridge (phase (a), `core/bridge/bridge.c`) adds two more IDs, its',
                'private FreeBSD msghdr/iovec and sockaddr_un layout assertions; each has an',
                'individual streamed native RESULT on stock 14.4, 11.4 and 11.0 recorded in',
                '`artifacts/bsd-interface-v163-wayland-bridge-phase-a-native-proof.json`.',
                'The shared-memory window slice (`shm_map`, `shm_unmap`, `pmap_kextract`, `m_get2`,',
                '`shm_file_info` imports, their loader providers and constants, the `struct file`',
                'type/flag fields they read) adds thirteen more IDs, each with an individual',
                'streamed native RESULT',
                'on stock 14.4, 11.4 and 11.0 recorded in',
                '`artifacts/bsd-interface-v163-wayland-bridge-native-proof.json`.',
                'The optional `smp_rendezvous` import (membarrier(2) IPI barrier), its loader provider',
                'and the setup-callback hook entry derived from its binding add three more IDs, each with',
                'an individual streamed native RESULT on stock 14.4, 11.4 and 11.0 recorded in',
                '`artifacts/bsd-interface-v163-smp-rendezvous-native-proof.json`.',
                'The memfd-object imports (`shm_create` thunk over kern_shm_open2 / kern_shm_open, `kern_ftruncate`), their',
                'loader providers and constants add seven more IDs, each with an individual streamed native RESULT',
                'on stock 14.4, 11.4 and 11.0 recorded in `artifacts/bsd-interface-v163-memfd-objects-native-proof.json`.',
                'The core membarrier(2) action callback passed to `smp_rendezvous` adds one more hook ID with its own',
                'streamed native RESULT on stock 14.4, 11.4 and 11.0 in',
                '`artifacts/bsd-interface-v163-smp-rendezvous-action-native-proof.json`.',
                'The GPU doorbell `kq_op` thunk (kern_kqueue / kern_kevent with kernel-space copy callbacks), its loader',
                'constants and calls, and the struct kevent / kevent_copyops / timespec fields it fills add twenty-eight more',
                'IDs, each with an individual streamed native RESULT on stock 14.4, 11.4 and 11.0 recorded in',
                '`artifacts/bsd-interface-v163-kq-op-native-proof.json`.',
                'The GPU device compile-local layout assertions (the vtest client\'s private msghdr / iovec / sockaddr_un',
                'copies and the virtio-gpu wire structures) add three more IDs, each with an individual streamed native',
                'RESULT on stock 14.4, 11.4 and 11.0 recorded in `artifacts/bsd-interface-v163-gpu-layout-native-proof.json`.',
                'The fault-profile extension mirror assertion (`struct k_fault_profile_ext`, 68 words, on top of the sealed',
                '36-word `k_fault_profile` assertion that keeps its ID) adds one more ID with its own streamed native RESULT on',
                'stock 14.4, 11.4 and 11.0 recorded in `artifacts/bsd-interface-v163-fault-profile-ext-native-proof.json`.',
                'The audio device compile-local layout assertions (the PulseAudio client\'s private msghdr / iovec / sockaddr_un',
                'copies and the virtio-snd wire structures) add three more IDs, each with an individual streamed native',
                'RESULT on stock 14.4, 11.4 and 11.0 recorded in `artifacts/bsd-interface-v163-audio-layout-native-proof.json`.',
                'The loader thunks native_soupcall_set / native_soupcall_clear / native_solisten_upcall_set take the socket-buffer or',
                'listener lock the native KPI requires of its caller; their lock macros and the socket members they reach add 16 IDs,',
                'each with an individual streamed native RESULT on stock 14.4, 11.4 and 11.0 recorded in',
                '`artifacts/bsd-interface-v163-socket-lock-native-proof.json`.',
                'The relay\'s FreeBSD kernel imports (lkl_kimports.h v5: the optional RAW kern_socketpair, kern_writev and kern_readv',
                'with their loader providers) add six IDs, each with an individual streamed native RESULT on stock 14.4, 11.4 and',
                '11.0 recorded in `artifacts/bsd-interface-v163-relay-imports-native-proof.json`.',
                'Slot3 was reset only after real cleanup and evidence banking.', ''))
    out.extend(('### Native 605-ID development run', '',
                'Slot3 ran FreeBSD 11.4 first, then 14.4. Exact per-test rows, category counts,',
                'module hashes, original failed attempts and dump hashes are retained in',
                '`artifacts/loader7-iface-1794507455181898584/summary.json` and its cited JSONL files.',
                'The historical acceptance failures are 76 on 11.4 and 74 on 14.4, including unfinished rows.',
                'The 14.4 raw run retains `symbol.cap_no_rights` as a failure (native empty sentinel words are zero,',
                'while `cap_rights_is_valid` rejects it). Not-yet-implemented rows remain in those historical runs.',
                'Both modules unloaded successfully. These are 605-ID development snapshots,',
                'not qualification of a subsequently expanded inventory or an all-supported claim.', ''))
    out.extend(('The sentinel failure was subsequently resolved as a test-contract error, not a core/loader defect:',
                '`artifacts/bsd-ifacetest-capability-resolution.json` cites the native containment semantics',
                'and records the corrected live fget comparison (14.4: eight checks, CLI/unload/reset all zero).',
                'Original failed rows and both development panics remain banked unchanged.',
                'The current acceptance target is zero NOT_IMPLEMENTED rows on both tiers; the earlier counts',
                'are unfinished development coverage, not an accepted scope exclusion.', ''))
    return '\n'.join(out)


def runnable_entries(inventory):
    """Only proved lexical false joins may leave the executable catalog."""
    entries = []
    for entry in inventory['entries']:
        if entry.get('dependency_class') != 'non-dependency-name-collision':
            entries.append(entry)
            continue
        evidence = entry.get('excluded_name_joins', [])
        if (entry.get('native_binding_required') is not False or
                entry.get('sites') or not evidence):
            raise ValueError(f'Unproved false-join exclusion: {entry["id"]}')
        for site in evidence:
            if not all(site.get(key) for key in
                       ('path', 'line', 'expression', 'rejection_reason')):
                raise ValueError(f'Incomplete false-join provenance: {entry["id"]}')
    return entries


def catalog_header(inventory):
    categories = {
        'kimports': 'IFACE_KIMPORTS', 'kabi_offset': 'IFACE_KABI_OFFSET',
        'kabi_size': 'IFACE_KABI_SIZE', 'kabi_constant': 'IFACE_KABI_CONSTANT',
        'inline': 'IFACE_INLINE', 'hook': 'IFACE_HOOK',
        'symbol': 'IFACE_SYMBOL', 'loader': 'IFACE_LOADER',
    }
    lines = ['/* Generated by tools/bsd-iface-inventory.py; do not edit manually. */',
             '#ifndef LKL_IFACETEST_CATALOG_H',
             '#define LKL_IFACETEST_CATALOG_H',
             '#include "iface_protocol.h"',
             'struct iface_catalog_entry {',
             '    const char *id;',
             '    const char *short_name;',
             '    enum iface_category category;',
             '};',
             'static const struct iface_catalog_entry iface_catalog[] = {']
    for entry in sorted(runnable_entries(inventory), key=lambda item: item['id']):
        lines.append('    { ' + json.dumps(entry['id']) + ', ' +
                     json.dumps(entry['short_name']) + ', ' +
                     categories[entry['category']] + ' },')
    lines.extend(('};', '#define IFACE_CATALOG_COUNT (sizeof(iface_catalog) / sizeof(iface_catalog[0]))',
                  '#endif', ''))
    return '\n'.join(lines)


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--root', type=Path, default=ROOT)
    parser.add_argument('--check', action='store_true', help='fail if generated files are stale (never write)')
    parser.add_argument('--elf', type=Path, help='explicit source-matched ELF (optional; never scan build dirs)')
    args = parser.parse_args(argv)
    root = args.root.resolve()
    try:
        inventory = build(root, elf=args.elf)
    except (KeyError, ValueError, OSError) as exc:
        parser.exit(1, f'inventory extraction/coverage failed: {exc}\n')
    desired = {
        root / 'artifacts/bsd-interface-inventory.json': json.dumps(inventory, indent=2, sort_keys=True) + '\n',
        root / 'docs/BSD_INTERFACE_INVENTORY.md': markdown(inventory),
        root / 'kmod/lkl_ifacetest/iface_catalog.h': catalog_header(inventory),
    }
    if args.check:
        stale = [str(path.relative_to(root)) for path, text in desired.items()
                 if not path.exists() or path.read_text() != text]
        if stale:
            parser.exit(1, 'stale BSD interface inventory: ' + ', '.join(stale) + '\n')
    else:
        for path, text in desired.items():
            path.write_text(text)
    print(json.dumps({'totals': inventory['totals'], 'kimports_data': len(inventory['data_kimports']),
                      'interfaces': len(inventory['entries'])}, sort_keys=True))
    return 0


if __name__ == '__main__':
    sys.exit(main())
