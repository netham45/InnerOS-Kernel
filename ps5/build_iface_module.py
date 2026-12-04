#!/usr/bin/env python3
"""Build the independent RX Phase 3 interface-test module and PS5BLB1 v1 file."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import struct
import re
import subprocess
from loader_blob import table_id_tag

ROOT = Path(__file__).resolve().parent
HEADER = struct.Struct('<8sHHIQQQQIIQQQQQ32s')
SEGMENT = struct.Struct('<QQQQQI')
SYSCALL = struct.Struct('<IHHII')
FW_DESCRIPTOR = struct.Struct('<8sQQ')  # blob offset 208, outside the v1 header and syscall records
assert (HEADER.size, SEGMENT.size, SYSCALL.size) == (128, 44, 16)


def invoke(*args):
    try:
        return subprocess.run(args, check=True, capture_output=True, text=True).stdout
    except subprocess.CalledProcessError as error:
        raise RuntimeError(f'{args[0]} exited {error.returncode}:\n'
                           f'{error.stderr}') from error


def reject_writable_sections(object_file):
    """The user's loader installs every image page RX, including RW metadata (unless the default-off
    standalone-30-segment-permissions patch is enabled, which this builder does not assume)."""
    sections = invoke('readelf', '-SW', str(object_file))
    for line in sections.splitlines():
        match = re.match(
            r'\s*\[\s*\d+\]\s+(\S+)\s+\S+\s+[0-9a-fA-F]+\s+'
            r'[0-9a-fA-F]+\s+([0-9a-fA-F]+)\s+\S+\s+(\S+)\b',
            line)
        if match and int(match.group(2), 16) and 'W' in match.group(3):
            raise ValueError(f'RX-only module contains writable section '
                             f'{match.group(1)} ({match.group(2)} bytes)')


def package(image, init, dispatch, image_bytes=None, *, fw_offset=None, fw_capacity=None):
    """Build the PS5BLB1 v1 file. With image_bytes, file and image are both exactly that size (zero tail).

    The loader sizes its mutable-state backing as 0x1000 + 24 bytes per code page. A tiny image gives a
    state block of a few KiB, which the kernel serves from a UMA zone out of the direct map (2 MiB/1 GiB
    leaves). The user's standalone loader retries such a block up to 4 times (`loader_journal_allocations`)
    and then fails with status 17 before publishing anything; the old carrier refused with p2_diag 0xa. The
    user's accepted runs used a 64 MiB image (state ~400 KiB, kmem_malloc, 4 KiB leaves), so padding to the
    same 64 MiB shape is the proven configuration.
    """
    if not image or init >= len(image) or dispatch >= len(image):
        raise ValueError('entry offset outside RX image')
    padded = image.ljust((len(image) + 4095) & ~4095, b'\0')
    syscalls_offset = 176  # header(128) + segment(44), aligned to eight
    image_offset = 4096
    if image_bytes is None:
        file_size, image_size, filesz = image_offset + len(padded), len(padded), len(padded)
    else:
        if image_bytes % 4096 or image_bytes < image_offset + len(padded):
            raise ValueError('image_bytes must be page aligned and hold the module')
        file_size, image_size, filesz = image_bytes, image_bytes, image_bytes - image_offset
    data = bytearray(file_size)
    data[:128] = HEADER.pack(b'PS5BLB1\0', 1, 1, 128, file_size, image_size,
                             0, table_id_tag(), 1, 2, 128, syscalls_offset,
                             init, 0, dispatch, bytes(32))
    data[128:172] = SEGMENT.pack(image_offset, 0, filesz, image_size, 4096, 5)
    data[176:192] = SYSCALL.pack(500, 0, 0, 1, 1)
    data[192:208] = SYSCALL.pack(504, 0, 0, 2, 2)
    if fw_offset is not None:
        if (fw_capacity is None or fw_offset % 4096 or fw_capacity % 4096 or
                fw_offset < 0 or fw_offset + fw_capacity > len(image) or
                any(image[fw_offset:fw_offset + fw_capacity])):
            raise ValueError('firmware table region must be page-aligned, zero and inside RX image')
        data[208:208 + FW_DESCRIPTOR.size] = FW_DESCRIPTOR.pack(
            b'PS5FWS1\0', fw_offset, fw_capacity)
    data[image_offset:image_offset + len(padded)] = padded
    data[96:128] = hashlib.sha256(data).digest()  # digest field was zero
    return bytes(data)


def build(output, catalog, image_bytes=None):
    catalog_data = json.loads(catalog.read_text())
    cases = [dict(case) for case in catalog_data['cases']]
    # ps5_run1_catalog.py marks cases a run must not execute as host-only `family_forbidden` and keeps the original
    # binding. The family headers are compiled whole (their macros must exist), but an excluded index is never
    # dispatched: the generated dispatcher answers NOT_IMPLEMENTED without entering the fixture.
    excluded_indexes = set()
    for case in cases:
        original = ((case['binding'] or {}).get('run_exclusion') or {}).get('original_binding')
        if original is not None:
            case['binding'] = original
            excluded_indexes.add(case['index'])
    if (not cases or cases[-1]['inventory_id'] != 'ps5.user_exception_delivery.e27' or
            any(case['index'] != index for index, case in enumerate(cases))):
        raise ValueError('catalog needs ordered native IDs followed by E27')
    direct = {'kimports.nanouptime': ('PS5_NANOUPTIME_INDEX', 'text_offset'),
              'kimports.nanotime': ('PS5_NANOTIME_INDEX', 'text_offset'),
              'kimports.arc4rand': ('PS5_ARC4RAND_INDEX', 'text_offset'),
              'symbol.hz': ('PS5_SYMBOL_HZ_INDEX', 'data_offset'),
              'kimports.hz': ('PS5_KIMPORT_HZ_INDEX', 'data_offset'),
              'symbol.tick_sbt': ('PS5_SYMBOL_TICK_SBT_INDEX', 'data_offset'),
              'symbol.stathz': ('PS5_SYMBOL_STATHZ_INDEX', 'data_offset'),
              'kimports.mp_ncpus': ('PS5_KIMPORT_MP_NCPUS_INDEX', 'data_offset'),
              'symbol.mp_ncpus': ('PS5_SYMBOL_MP_NCPUS_INDEX', 'data_offset')}
    macros = ['-DPS5_ROUTE_REAL=1']      # kernel build: the CFI route helper rewrites real kernel text (host tests get the identity stub)
    for ident, (macro, address_space) in direct.items():
        bindings = [case for case in cases if case['inventory_id'] == ident and
                    case['binding'] and isinstance(case['binding'].get(address_space), int) and
                    case['typed_binding']['status'] == 'proven' and
                    case['typed_binding']['address_space'] == address_space.removesuffix('_offset') and
                    isinstance(case['typed_binding'].get('address'), str) and
                    int(case['typed_binding']['address'], 16) == case['binding'][address_space]]
        if len(bindings) != 1:
            raise ValueError(f'missing or mismatched typed target binding: {ident}')
        value = bindings[0]['binding'][address_space]
        stem = re.sub(r'[^A-Za-z0-9]+', '_', ident).strip('_').upper()
        macros.extend((f'-D{macro}={bindings[0]["index"]}',
                       f'-DPS5_BINDING_{stem}_{address_space.upper()}={value}'))
    retval = [case['typed_binding'] for case in cases
              if case['inventory_id'] == 'kabi.offset.thread.td_retval']
    if len(retval) != 1 or retval[0]['status'] != 'proven' or not isinstance(retval[0]['offset'], int):
        raise ValueError('syscall retval field lacks a proven typed target offset')
    macros.append(f'-DPS5_IFACE_RETVAL0_OFFSET={retval[0]["offset"]}')
    layout_families = set()
    for case in cases:
        binding = case['binding']
        if binding is None or binding['kind'] != 'live_layout':
            continue
        family = binding['family'].upper()
        if family in layout_families or not isinstance(binding['field_offset'], int):
            raise ValueError('duplicate or untyped live-object invariant family')
        layout_families.add(family)
        macros.extend((f'-DPS5_LAYOUT_{family}_INDEX={case["index"]}',
                       f'-DPS5_LAYOUT_{family}_OFFSET={binding["field_offset"]}'))
    static_cases = {}
    for case in cases:
        binding = case['binding']
        if not binding or binding['kind'] != 'family_static':
            continue
        proof, macro = binding['typed_binding'], binding['macro']
        if proof['status'] != 'proven':
            raise ValueError(f'unproven static-only case: {case["inventory_id"]}')
        static_cases.setdefault(binding['family'], []).append(case)
        macros.append(f'-D{macro}_INDEX={case["index"]}')
        for name, field in (('FIELD_OFFSET', 'offset'), ('VALUE', 'value')):
            value = proof.get(field)
            if isinstance(value, int):
                macros.append(f'-D{macro}_{name}={value}')
            elif isinstance(value, str):
                try:
                    macros.append(f'-D{macro}_{name}={int(value, 0)}')
                except ValueError:
                    pass
    family_cases = {}
    for case in cases:
        binding = case['binding']
        if not binding or binding['kind'] != 'family':
            continue
        family = binding['family']
        proof = binding['typed_binding']
        macro = binding['macro']
        if proof['status'] != 'proven' or proof.get('exec_forbidden'):
            raise ValueError(f'unproven or forbidden callable family binding: {case["inventory_id"]}')
        if (binding['execution'] == 'call' and
                (proof['address_space'] != 'text' or proof['prototype'] is None)):
            raise ValueError(f'family call lacks verified text ABI: {case["inventory_id"]}')
        family_cases.setdefault(family, []).append(case)
        macros.append(f'-D{macro}_INDEX={case["index"]}')
        address = proof.get('address')
        if address:
            if proof['address_space'] not in ('text', 'data'):
                raise ValueError(f'unknown family address space: {case["inventory_id"]}')
            macros.append(f'-D{macro}_{proof["address_space"].upper()}_OFFSET={int(address, 0)}')
        for name, field in (('FIELD_OFFSET', 'offset'), ('VALUE', 'value')):
            value = proof.get(field)
            if isinstance(value, int):
                macros.append(f'-D{macro}_{name}={value}')
            elif isinstance(value, str):
                try:
                    macros.append(f'-D{macro}_{name}={int(value, 0)}')
                except ValueError:
                    pass
    witnesses = {name for members in family_cases.values() for case in members
                 for name in case['binding'].get('witnesses', ())}
    if witnesses & {'sigprocmask_set_query_restore', 'thr_self_tid',
                    'clone_private_vector', 'fault_sibling', 'callback_reentry',
                    'user_segment_selectors', 'private_vector_identity',
                    'user_fsbase_get', 'user_gsbase_get'}:
        copies = [case['typed_binding'] for case in cases
                  if case['inventory_id'] == 'kimports.copyin']
        if len(copies) != 1:
            raise ValueError('user witness copyin has no exact typed binding')
        copyin = copies[0]
        signature = {'return_type': 'int',
                     'argument_types': ['const void *', 'void *', 'size_t'],
                     'variadic': False}
        if (copyin['status'] != 'proven' or copyin.get('exec_forbidden') or
                copyin['address_space'] != 'text' or
                any(copyin['prototype'].get(key) != value
                    for key, value in signature.items())):
            raise ValueError('unqualified user witness copyin ABI')
        macros.extend(('-DPS5_HAS_WITNESS_CASES=1',
                       f'-DPS5_WITNESS_COPYIN_TEXT_OFFSET={int(copyin["address"], 0)}'))
        if 'clone_private_vector' in witnesses:
            outputs = [case['typed_binding'] for case in cases
                       if case['inventory_id'] == 'kimports.copyout']
            if (len(outputs) != 1 or outputs[0]['status'] != 'proven' or
                    outputs[0].get('exec_forbidden') or
                    outputs[0]['address_space'] != 'text' or
                    any(outputs[0]['prototype'].get(key) != value
                        for key, value in signature.items())):
                raise ValueError('unqualified callback witness copyout ABI')
            macros.extend(('-DPS5_HAS_CALLBACK_WITNESS_CASES=1',
                           f'-DPS5_WITNESS_COPYOUT_TEXT_OFFSET={int(outputs[0]["address"], 0)}'))
    supporting_names = {}
    for members in family_cases.values():
        for case in members:
            for ident, proof in case['binding'].get('supporting_bindings', {}).items():
                stem = re.sub(r'[^A-Za-z0-9]+', '_', ident).strip('_').upper()
                previous = supporting_names.setdefault(stem, ident)
                if previous != ident:
                    raise ValueError(f'typed supporting binding macro collision: {previous}, {ident}')
                if (proof['status'] != 'proven' or proof.get('exec_forbidden') or
                        proof.get('module_callback_policy', '').startswith('forbidden')):
                    raise ValueError(f'unsafe supporting binding: {ident}')
                if proof.get('address') and proof.get('address_space') == 'text':
                    if proof.get('prototype') is None:
                        raise ValueError(f'supporting callable lacks prototype: {ident}')
                    macros.append(f'-DPS5_BINDING_{stem}_TEXT_OFFSET={int(proof["address"], 0)}')
                elif proof.get('address') and proof.get('address_space') == 'data':
                    macros.append(f'-DPS5_BINDING_{stem}_DATA_OFFSET={int(proof["address"], 0)}')
                elif isinstance(proof.get('offset'), int):
                    macros.append(f'-DPS5_BINDING_{stem}_FIELD_OFFSET={proof["offset"]}')
                elif isinstance(proof.get('value'), int):
                    macros.append(f'-DPS5_BINDING_{stem}_VALUE={proof["value"]}')
                elif proof.get('kind') not in ('contract', 'expression'):
                    raise ValueError(f'supporting binding has no executable typed field: {ident}')
    # Catalog indices and approved case manifests are build-time facts. Firmware
    # values are keyed by the registry ID and read from the loader's wire table.
    registry = json.loads((ROOT / 'fw/registry.json').read_text())['records']
    ids = {}
    case_ids = {}
    for record in registry:
        enum_name = 'PS5_FW_' + re.sub(r'[^A-Za-z0-9]', '_', record['id']).upper()
        for name in (record['id'], *record.get('aliases', ())):
            ids[re.sub(r'[^A-Za-z0-9]+', '_', name).strip('_').upper()] = enum_name
            case_ids[name] = enum_name
    referenced = (ROOT / 'iface_module.c').read_text()
    referenced += '\n'.join(path.read_text()
                            for path in (ROOT / 'iface/families').glob('*.h'))
    referenced += '\n'.join(path.read_text()
                            for path in (ROOT / 'iface/runtime').glob('*.h'))
    runtime_definitions = []
    compile_definitions = []
    for definition in dict.fromkeys(macros):
        name, _, value = definition[2:].partition('=')
        if name.startswith(('PS5_BINDING_', 'PS5_CASE_')) and name not in referenced:
            continue
        suffix = next((s for s in ('_TEXT_OFFSET', '_DATA_OFFSET', '_FIELD_OFFSET', '_VALUE')
                       if name.endswith(s)), None)
        if suffix and (name.startswith('PS5_BINDING_') or
                       name.startswith('PS5_CASE_')):
            stem = name.removeprefix('PS5_BINDING_').removeprefix('PS5_CASE_')
            stem = stem.removeprefix('DATA_')
            stem = stem.removesuffix(suffix)
            if name.startswith('PS5_CASE_'):
                case = next((case for case in cases if case['binding'] and
                             case['binding'].get('macro') == name.removesuffix(suffix)), None)
                if case is None:
                    raise ValueError(f'firmware case missing from catalog: {name}')
                ident = case['inventory_id']
                if ident not in case_ids:
                    proof = case['binding']['typed_binding']
                    address = proof.get('address')
                    candidates = [record for record in registry
                                  if address and record['kind'] in ('func', 'data') and
                                  record['value'] == address]
                    if candidates:
                        ident = candidates[0]['id']
                    elif proof.get('offset') == 0 and proof.get('address') is None:
                        ident = 'kabi.offset.pcpu.pc_curthread'
                    else:
                        raise ValueError(f'firmware case without registry ID: {name}')
                runtime_definitions.append(
                    f'#define {name} ps5_iface_value({case_ids[ident]})')
                continue
            if stem not in ids:
                raise ValueError(f'firmware value without registry ID: {name}')
            runtime_definitions.append(f'#define {name} ps5_iface_value({ids[stem]})')
        elif name == 'PS5_IFACE_RETVAL0_OFFSET':
            continue
        elif name.startswith('PS5_LAYOUT_') and name.endswith('_OFFSET'):
            stem = {'PCPU_CURTHREAD': 'KABI_OFFSET_PCPU_PC_CURTHREAD',
                    'THREAD_PROC': 'KABI_OFFSET_THREAD_TD_PROC',
                    'PROC_PID': 'KABI_OFFSET_PROC_P_PID',
                    'THREAD_FRAME': 'KABI_OFFSET_THREAD_TD_FRAME',
                    'TF_CS': 'KABI_OFFSET_TRAPFRAME_TF_CS',
                    'TF_RDI': 'KABI_OFFSET_TRAPFRAME_TF_RDI',
                    'TF_RSI': 'KABI_OFFSET_TRAPFRAME_TF_RSI',
                    'TF_RDX': 'KABI_OFFSET_TRAPFRAME_TF_RDX',
                    'TF_R10': 'KABI_OFFSET_TRAPFRAME_TF_R10',
                    'TF_R8': 'KABI_OFFSET_TRAPFRAME_TF_R8',
                    'TF_R9': 'KABI_OFFSET_TRAPFRAME_TF_R9'}.get(name[11:-7])
            if stem is None:
                raise ValueError(f'unknown layout field: {name}')
            runtime_definitions.append(f'#define {name} ps5_iface_value({ids[stem]})')
        elif name.startswith('PS5_WITNESS_') and name.endswith('_TEXT_OFFSET'):
            stem = 'KIMPORTS_COPYIN' if 'COPYIN' in name else 'KIMPORTS_COPYOUT'
            runtime_definitions.append(f'#define {name} ps5_iface_value({ids[stem]})')
        else:
            compile_definitions.append(definition)
    macros = compile_definitions
    output.mkdir(parents=True, exist_ok=False)
    (output / 'ps5_iface_bindings.generated.h').write_text(
        '/* Registry IDs only: never compile firmware values into this module. */\n'
        + '\n'.join(dict.fromkeys(runtime_definitions)) + '\n')
    if family_cases or static_cases:
        lines = ['/* Generated per-ID dispatcher; no unlisted ID calls a family. */']
        for family in sorted(set(family_cases) | set(static_cases)):
            header = ROOT / 'iface/families' / f'{family}.h'
            if not header.is_file():
                raise ValueError(f'missing reviewed family header: {family}')
            lines.append(f'#include "{family}.h"')
        lines.append('static uint64_t ps5_iface_family_dispatch(unsigned index, void *td,'
                     ' const uint64_t uap[6]) {')
        for family, members in sorted(family_cases.items()):
            active = [item for item in members if item['index'] not in excluded_indexes]
            if not active:
                # keep the fixture referenced (-Werror unused-function) but unreachable
                lines.append(f'    if (0) return ps5_iface_{family}(index, td, uap);')
                continue
            predicate = ' || '.join(f'index == {item["binding"]["macro"]}_INDEX'
                                   for item in active)
            lines.append(f'    if ({predicate}) {{')
            lines.append('        if (!uap[1] || (uap[1] & 0xfff) ||'
                         ' (uap[1] >> 48) != 0xffff)')
            lines.append('            return IFACE_WORD(IFACE_STATUS_FAIL, 1, 1);')
            lines.append(f'        return ps5_iface_{family}(index, td, uap);')
            lines.append('    }')
        lines.extend(('    return IFACE_WORD(IFACE_STATUS_NOT_IMPLEMENTED, 0, 1);',
                      '}', ''))
        (output / 'ps5_iface_families.generated.h').write_text('\n'.join(lines))
        macros.append('-DPS5_HAS_FAMILY_CASES=1')
    obj, elf, binary, blob = (output / f'iface-module.{ext}'
                              for ext in ('o', 'elf', 'bin', 'blob'))
    fw_ids_header = (ROOT.parent / 'core/target/ps5/ps5_fw_ids.h').read_text()
    max_bytes = int(re.search(r'^#define PS5_FW_TABLE_BYTES_MAX (\d+)u$',
                              fw_ids_header, re.MULTILINE).group(1))
    id_set_sha256 = re.search(r'^#define PS5_FW_ID_SET_SHA256 "([0-9a-f]{64})"$',
                              fw_ids_header, re.MULTILINE).group(1)
    table_schema = int(re.search(r'^#define PS5_FW_TABLE_VERSION (\d+)u$',
        (ROOT / 'fw/table/ps5_fw_table.h').read_text(), re.MULTILINE).group(1))
    fw_capacity = (max_bytes + 4095) & ~4095
    invoke(os.environ.get('CC', 'cc'), '-std=c11', '-O2', '-Wall', '-Wextra', '-Werror',
           '-fPIC', '-ffreestanding', '-fno-stack-protector', '-mno-red-zone',
           '-fno-asynchronous-unwind-tables', '-fno-unwind-tables',
           *macros, f'-DPS5_IFACE_FW_BYTES={fw_capacity}',
           '-I', str(ROOT.parent), '-I', str(output),
           '-I', str(ROOT / 'iface/families'),
           '-I', str(ROOT.parent / 'core/include'),
           '-I', str(ROOT.parent / 'core/vec'),
           '-I', str(ROOT.parent / 'kernel/arch/lkl/include'),
           '-c', str(ROOT / 'iface_module.c'),
           '-o', str(obj))
    reject_writable_sections(obj)
    invoke(os.environ.get('LD', 'ld'), '-nostdlib', '--no-undefined', '-T',
           str(ROOT / 'iface_module.ld'), '-o', str(elf), str(obj))
    reject_writable_sections(elf)
    relocation = invoke('readelf', '-rW', str(elf))
    if 'There are no relocations' not in relocation:
        raise ValueError(f'loader cannot apply relocations: {relocation}')
    symbols = {name: int(address, 16) for address, _, name in
               (line.split(maxsplit=2) for line in invoke('nm', '-n', str(elf)).splitlines()
                if len(line.split()) == 3)}
    invoke(os.environ.get('OBJCOPY', 'objcopy'), '-j', '.text', '-O', 'binary',
           str(elf), str(binary))
    code = binary.read_bytes()
    fw_offset = symbols['ps5_iface_fw_blob']
    blob.write_bytes(package(code, symbols['iface_init'], symbols['iface_dispatch'],
                             image_bytes, fw_offset=fw_offset, fw_capacity=fw_capacity))
    (output / 'build.json').write_text(json.dumps({
        'target': 'ps5', 'firmware': 'runtime-table', 'catalog': str(catalog),
        'catalog_sha256': hashlib.sha256(json.dumps(
            catalog_data, sort_keys=True, separators=(',', ':')).encode()).hexdigest(),
        'compile_definitions': macros,
        'family_case_count': sum(map(len, family_cases.values())),
        'run_excluded_case_count': len(excluded_indexes),
        'family_names': sorted(set(family_cases) | set(static_cases)),
        'static_case_count': sum(map(len, static_cases.values())),
        'image_size': len(code), 'padded_image_bytes': image_bytes, 'init_offset': symbols['iface_init'],
        'dispatch_offset': symbols['iface_dispatch'],
        'fw_table_offset': fw_offset, 'fw_table_capacity': fw_capacity,
        'fw_id_set_sha256': id_set_sha256, 'fw_table_schema': table_schema,
        'sha256': hashlib.sha256(blob.read_bytes()).hexdigest(),
        'load_path': '/data/module-loader/phase3_hello.blob',
    }, indent=2) + '\n')
    return blob


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--catalog', type=Path, required=True)
    parser.add_argument('--output', type=Path, required=True)
    parser.add_argument('--image-bytes', type=int, default=None,
                        help='pad file and image to exactly this many bytes (the state block must be above the UMA limit; 64 MiB is the proven size)')
    args = parser.parse_args()
    print(build(args.output, args.catalog, args.image_bytes))


if __name__ == '__main__':
    main()
