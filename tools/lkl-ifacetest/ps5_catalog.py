#!/usr/bin/env python3
"""Generate ordered PS5 interface IDs from the native inventory and 10.60 survey.

A survey verdict is not an executable binding. Only independently identified,
ABI-checked entries in BINDINGS may execute; all others fail NOT_IMPLEMENTED.
"""
import argparse
import json
from pathlib import Path
import re

ROOT = Path(__file__).resolve().parents[2]
NATIVE = ROOT / 'kmod/lkl_ifacetest/iface_catalog.h'
PS5_SURVEY = Path.home() / 'ps5_kernel/ps5_compat_verdicts.json'
TYPED_SURVEY = ROOT / 'ps5/iface/ps5_bindings.json'
FAMILY_CASES = ROOT / 'ps5/iface/cases'
APPROVED = ROOT / 'ps5/iface/approved_families.json'
ID = re.compile(r'^\s*\{ "([^"]+)", "[^"]+", IFACE_[A-Z_]+ \},$', re.M)
E27 = 'ps5.user_exception_delivery.e27'
BINDINGS = {
    'kimports.nanouptime': {
        'kind': 'nanouptime', 'text_offset': 0xaccdb0,
        'study': 'research/D_sync.md:61; ps5_compat_import_symbols.json:kimports.nanouptime',
    },
    'kimports.nanotime': {
        'kind': 'nanotime', 'text_offset': 0xacd080,
        'study': 'ps5_compat_import_symbols.json:kimports.nanotime',
    },
    'kimports.arc4rand': {
        'kind': 'arc4rand', 'text_offset': 0x995550,
        'study': 'ps5_compat_import_symbols.json:kimports.arc4rand',
    },
    'symbol.hz': {
        'kind': 'live_u32_hz', 'data_offset': 0x37a4030,
        'study': 'ps5_compat_import_symbols.json:symbol.hz',
    },
    'kimports.hz': {
        'kind': 'live_u32_hz', 'data_offset': 0x37a4030,
        'study': 'ps5_compat_import_symbols.json:kimports.hz',
    },
    'symbol.tick_sbt': {
        'kind': 'live_i64_tick_sbt', 'data_offset': 0x37a3fc0,
        'study': 'ps5_compat_import_symbols.json:symbol.tick_sbt',
    },
    'symbol.stathz': {
        'kind': 'live_u32_stathz', 'data_offset': 0x3c4b1bc,
        'study': 'ps5_compat_import_symbols.json:symbol.stathz',
    },
    'kimports.mp_ncpus': {
        'kind': 'live_u32_mp_ncpus', 'data_offset': 0x3b73d1c,
        'study': 'ps5_compat_import_symbols.json:kimports.mp_ncpus',
    },
    'symbol.mp_ncpus': {
        'kind': 'live_u32_mp_ncpus_symbol', 'data_offset': 0x3b73d1c,
        'study': 'ps5_compat_import_symbols.json:symbol.mp_ncpus',
    },
    E27: {'kind': 'user_exception', 'study': 'research/E_fpu_sig.md:54'},
}
INVARIANTS = {
    'kabi.offset.pcpu.pc_curthread': 'pcpu_curthread',
    'kabi.offset.proc.p_pid': 'proc_pid',
    'kabi.offset.thread.td_proc': 'thread_proc',
    'kabi.offset.thread.td_frame': 'thread_frame',
    'kabi.offset.trapframe.tf_cs': 'tf_cs',
    'kabi.offset.trapframe.tf_rdi': 'tf_rdi',
    'kabi.offset.trapframe.tf_rsi': 'tf_rsi',
    'kabi.offset.trapframe.tf_rdx': 'tf_rdx',
    'kabi.offset.trapframe.tf_r10': 'tf_r10',
    'kabi.offset.trapframe.tf_r8': 'tf_r8',
    'kabi.offset.trapframe.tf_r9': 'tf_r9',
}


def _binding(ident, item):
    if ident in INVARIANTS:
        if (item['status'] != 'proven' or item['kind'] != 'kabi_offset' or
                not isinstance(item['offset'], int) or item['offset'] < 0):
            raise ValueError(f'live-object invariant lacks typed field proof: {ident}')
        return dict(kind='live_layout', family=INVARIANTS[ident],
                    field_offset=item['offset'], evidence=item['evidence'])
    return BINDINGS.get(ident)




def _typed_cases(path, ids):
    source = json.loads(path.read_text())
    if source.get('schema_version') != 1 or source.get('firmware') != '10.60':
        raise ValueError('unexpected PS5 typed binding schema or firmware')
    records = {item['id']: item for item in source['records']}
    if len(records) != len(source['records']) or set(ids) - records.keys():
        raise ValueError('typed binding table does not cover the native runnable catalog')
    if sum(item['runnable_index'] is not None for item in records.values()) != len(ids):
        raise ValueError('typed binding table runnable count differs from native catalog')
    for index, ident in enumerate(ids):
        item = records[ident]
        if item['runnable_index'] != index:
            raise ValueError(f'typed binding index does not match native fixture: {ident}')
        binding = _binding(ident, item)
        if item.get('exec_forbidden') and binding is not None:
            raise ValueError(f'execution-forbidden kernel function has a callable fixture: {ident}')
        if binding and ident != E27 and binding['kind'] != 'live_layout':
            space = 'text_offset' if 'text_offset' in binding else 'data_offset'
            if (item['status'] != 'proven' or item['address_space'] != space.split('_')[0] or
                    int(item['address'], 16) != binding[space]):
                raise ValueError(f'executing binding differs from typed proof: {ident}')
    helpers = source.get('helpers', {})
    if not isinstance(helpers, dict):
        raise ValueError('typed helper ledger must be keyed by name')
    for name, helper in helpers.items():
        ident = f'helpers.{name}'
        if (not isinstance(helper, dict) or helper.get('name') != name or
                helper.get('status') not in ('proven', 'unproven') or
                ident in records):
            raise ValueError(f'invalid typed helper: {ident}')
        records[ident] = dict(helper, id=ident, runnable_index=None)
    return records
def _family_cases(directory, typed_records, ids, approved=None):
    declared = {}
    used_macros = set()
    known = set(ids)
    names = ([path.stem for path in sorted(directory.glob('*.json'))] if approved is None
             else approved)
    if len(names) != len(set(names)):
        raise ValueError('duplicate approved family')
    for name in names:
        if not re.fullmatch(r'[a-z][a-z0-9_]*', name):
            raise ValueError(f'invalid approved family: {name}')
        if not (directory / f'{name}.json').is_file():
            raise ValueError(f'missing approved family manifest: {name}')
    for path in (directory / f'{name}.json' for name in names):
        document = json.loads(path.read_text())
        family = path.stem
        if (not re.fullmatch(r'[a-z][a-z0-9_]*', family) or
                document.get('family') != family or
                not isinstance(document.get('cases'), list)):
            raise ValueError(f'invalid family manifest: {path}')
        if document.get('firmware', '10.60') != '10.60':
            raise ValueError(f'family firmware differs from target: {path}')
        dependencies = document.get('requires_families', [])
        if (not isinstance(dependencies, list) or family in dependencies or
                (approved is not None and any(req not in approved for req in dependencies))):
            raise ValueError(f'unreviewed or cyclic family header dependency: {family}')
        for case in document['cases']:
            ident = case['id']
            if case.get('kind') != typed_records.get(ident, {}).get('kind'):
                raise ValueError(f'family case kind differs from typed proof: {ident}')
            if ident not in known or ident in declared or ident in BINDINGS or ident in INVARIANTS:
                raise ValueError(f'unknown, duplicate, or already integrated family ID: {ident}')
            proof = typed_records[ident]
            execution = case['execution']
            if execution not in ('call', 'live_object', 'static_only', 'NOT_IMPLEMENTED'):
                raise ValueError(f'unknown family execution mode: {ident}')
            if not all(isinstance(case.get(key), str) and case[key]
                       for key in ('native_fixture', 'invariant', 'setup', 'cleanup')):
                raise ValueError(f'family case lacks fixture/invariant/ownership details: {ident}')
            binding = case.get('binding')
            if not isinstance(binding, dict) or binding.get('id') != ident:
                raise ValueError(f'family case lacks an exact typed binding: {ident}')
            for key in ('address', 'address_space', 'function', 'prototype', 'offset', 'value'):
                if proof.get(key) is not None and binding.get(key) != proof[key]:
                    raise ValueError(f'family case differs from typed {key}: {ident}')
            supporting = case.get('supporting_bindings', [])
            if not isinstance(supporting, list) or any(
                    not isinstance(req, str) or req not in typed_records
                    for req in supporting) or len(supporting) != len(set(supporting)):
                raise ValueError(f'invalid typed supporting bindings: {ident}')
            if execution in ('call', 'live_object') and any(
                    typed_records[req]['status'] != 'proven' or
                    typed_records[req].get('exec_forbidden') or
                    typed_records[req].get('module_callback_policy', '').startswith('forbidden')
                    for req in supporting):
                raise ValueError(f'unproven or execution-forbidden supporting dependency: {ident}')
            owner = case.get('runtime_owner', 'SELF')
            if owner not in ('SELF', 'THREAD', 'CHILD'):
                raise ValueError(f'invalid user-origin runtime owner: {ident}')
            if execution in ('call', 'live_object') and owner == 'CHILD':
                raise ValueError(f'private-vector fork lifetime unproven: {ident}')
            witnesses = case.get('witnesses', [])
            if (not isinstance(witnesses, list) or
                    len(witnesses) != len(set(witnesses)) or
                    any(name not in ('register_callee_saved',
                                     'sigprocmask_set_query_restore',
                                     'thr_self_tid', 'clone_private_vector',
                                     'fault_sibling', 'callback_reentry',
                                     'user_segment_selectors', 'private_vector_identity',
                                     'user_fsbase_get', 'user_gsbase_get')
                        for name in witnesses)):
                raise ValueError(f'unknown or unqualified runtime witness: {ident}')
            if (execution in ('call', 'live_object') and
                    not isinstance(case.get('kernel_callbacks'), list)):
                raise ValueError(f'callback handler names must be a list: {ident}')
            phase = case.get('phase', 'standard')
            callbacks = case.get('kernel_callbacks', [])
            if ('clone_private_vector' in witnesses and
                    ('user_segment_selectors' in witnesses or
                     'private_vector_identity' in witnesses)):
                raise ValueError(f'user witness addendum conflicts with callback exchange: {ident}')
            if (('fault_sibling' in witnesses or 'callback_reentry' in witnesses) and
                    'clone_private_vector' not in witnesses):
                raise ValueError(f'callback trigger needs a private clone witness: {ident}')
            if 'clone_private_vector' in witnesses and phase != 'callback':
                raise ValueError(f'private clone witness outside final callback phase: {ident}')
            if phase == 'callback':
                if not proof.get('callback_phase'):
                    raise ValueError(f'callback fixture lacks typed callback_phase admission: {ident}')
                if (execution not in ('call', 'live_object') or
                        not callbacks or any(not isinstance(name, str) or
                        not re.fullmatch(r'[A-Za-z_][A-Za-z_0-9]*', name)
                        for name in callbacks) or
                        len(set(callbacks)) != len(callbacks) or
                        type(case.get('callback_rank')) is not int or
                        case['callback_rank'] <= 0 or
                        type(case.get('callback_timeout_ms')) is not int or
                        not 1 <= case['callback_timeout_ms'] <= 30000 or
                        'kimports.pause_sbt' not in supporting):
                    raise ValueError(f'incomplete final-phase callback fixture: {ident}')
            elif (phase != 'standard' or callbacks or
                  'callback_rank' in case or 'callback_timeout_ms' in case or
                  (execution in ('call', 'live_object') and proof.get('callback_phase'))):
                raise ValueError(f'callback execution must run in the final phase: {ident}')
            if (execution == 'NOT_IMPLEMENTED' and proof['status'] == 'proven' and
                    not proof.get('exec_forbidden')):
                reason = case.get('reason', '')
                if reason.startswith('runtime witness prerequisite: '):
                    witness = case.get('witness_prerequisite')
                    if (not isinstance(witness, dict) or
                            any(not isinstance(witness.get(key), str) or not witness[key]
                                for key in ('name', 'setup', 'expected', 'cleanup')) or
                            reason != f'runtime witness prerequisite: {witness["name"]}'):
                        raise ValueError(f'incomplete user witness prerequisite: {ident}')
                elif reason != 'private-vector fork lifetime unproven':
                    prerequisite = case.get('prerequisite_ids')
                    if (not isinstance(prerequisite, list) or not prerequisite or
                            any(typed_records.get(req, {}).get('status') != 'unproven' or
                                req not in reason for req in prerequisite)):
                        raise ValueError(f'proven NI lacks unproven prerequisite ID: {ident}')
            if execution in ('call', 'live_object'):
                if proof['status'] != 'proven' or proof.get('exec_forbidden'):
                    raise ValueError(f'unproven or execution-forbidden family case: {ident}')
                if (execution == 'call' and
                        (proof.get('address_space') != 'text' or proof.get('prototype') is None
                         or not proof.get('address'))):
                    raise ValueError(f'callable family case lacks proven text ABI: {ident}')
                macro = case.get('macro')
                if not isinstance(macro, str) or not re.fullmatch(r'PS5_CASE_[A-Z0-9_]+', macro):
                    raise ValueError(f'family case needs unique PS5_CASE_ macro: {ident}')
                if macro in used_macros:
                    raise ValueError(f'duplicate family case macro: {macro}')
                used_macros.add(macro)
                declared[ident] = dict(kind='family', family=family, execution=execution,
                                       macro=macro, runtime_owner=owner, witnesses=witnesses,
                                       phase=phase,
                                       callback_rank=case.get('callback_rank'),
                                       callback_timeout_ms=case.get('callback_timeout_ms'),
                                       kernel_callbacks=callbacks,
                                       supporting_bindings={req: typed_records[req]
                                                            for req in supporting},
                                       native_fixture=case['native_fixture'],
                                       invariant=case['invariant'], typed_binding=proof)
            elif proof.get('exec_forbidden'):
                declared[ident] = dict(kind='family_forbidden', family=family,
                                       typed_binding=proof)
            elif execution == 'static_only':
                if proof['status'] != 'proven' or not case.get('static_proof'):
                    raise ValueError(f'static-only case lacks build-time proof: {ident}')
                macro = case.get('macro')
                if not isinstance(macro, str) or not re.fullmatch(r'PS5_CASE_[A-Z0-9_]+', macro):
                    raise ValueError(f'static-only case needs unique PS5_CASE_ macro: {ident}')
                if macro in used_macros:
                    raise ValueError(f'duplicate family case macro: {macro}')
                used_macros.add(macro)
                declared[ident] = dict(kind='family_static', family=family, macro=macro,
                                       static_proof=case['static_proof'], typed_binding=proof)
            else:
                declared[ident] = dict(kind='family_ni', family=family,
                                       reason=case.get('reason', proof.get('reason')),
                                       typed_binding=proof)
    return declared




def generate(native=NATIVE, survey=PS5_SURVEY, typed=TYPED_SURVEY, families=FAMILY_CASES):
    ids = ID.findall(native.read_text())
    inventory = json.loads((ROOT / 'artifacts/bsd-interface-inventory.json').read_text())
    if not ids or len(ids) != len(set(ids)) or ids != inventory['runnable_ids']:
        raise ValueError('native catalog IDs differ from source-derived runnable inventory')
    typed_records = _typed_cases(typed, ids)
    source = json.loads(survey.read_text())
    records = source['records'] if isinstance(source, dict) else source
    survey_ids = {item['id'] for item in records}
    absent = set(ids) - survey_ids
    if survey_ids - set(ids) or any(typed_records[ident]['status'] != 'unproven'
                                    for ident in absent):
        raise ValueError('survey/native inventory mismatch: extra IDs or proven IDs absent from survey')
    reviewed = json.loads(APPROVED.read_text())
    if reviewed.get('schema_version') != 1 or not isinstance(reviewed.get('families'), list):
        raise ValueError('invalid reviewed-family allowlist')
    family_bindings = _family_cases(families, typed_records, ids, reviewed['families'])
    return {
        'target': 'ps5', 'firmware': '10.60',
        'survey': str(survey), 'typed_survey': str(typed),
        'cases': [dict(index=i, inventory_id=ident,
                       binding=(family_bindings[ident] if ident in family_bindings else
                                _binding(ident, typed_records[ident]))
                       if ident != E27 else BINDINGS[E27],
                       typed_binding=typed_records.get(ident))
                  for i, ident in enumerate([*ids, E27])],
    }


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--output', required=True, type=Path)
    args = parser.parse_args()
    args.output.parent.mkdir(parents=True, exist_ok=True)
    with args.output.open('x') as dest:
        json.dump(generate(), dest, indent=2, sort_keys=True)
        dest.write('\n')


if __name__ == '__main__':
    main()
