#!/usr/bin/env python3
"""Derive the reduced catalog for the FIRST PS5 interface run from the full catalog.

Cases matched by ps5/iface/run1-exclusions.json keep their index but their binding becomes
`family_forbidden` with a `run_exclusion` record: the gateway then records them host-side as FORBIDDEN (never sent to
the console) and ps5/build_iface_module.py does not compile them into the module. A final audit refuses the output
if any remaining executing case still needs a callback phase, a THREAD owner, a fault/clone witness, or belongs to a
banned family or id. Also writes the exclusion report (counts per category, every excluded ID and why).
"""
import argparse
import copy
import hashlib
import json
from pathlib import Path
import re
import sys

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(Path(__file__).resolve().parent))
RULES = ROOT / 'ps5/iface/run1-exclusions.json'
EXECUTING = ('family', 'live_layout', 'user_exception', 'nanotime', 'nanouptime', 'arc4rand')
HOST_ONLY = ('family_static', 'family_forbidden', 'family_ni')
FORBIDDEN_WITNESSES = {'clone_private_vector', 'fault_sibling', 'callback_reentry'}


def executes(binding):
    """True when the runtime would run this case on the console (gateway: everything not host-only)."""
    return bool(binding) and binding['kind'] not in HOST_ONLY


def matches(case, match):
    binding = case['binding'] or {}
    if 'phase' in match and binding.get('phase') != match['phase']:
        return False
    if 'kind' in match and binding.get('kind') != match['kind']:
        return False
    if 'families' in match and binding.get('family') not in match['families']:
        return False
    if 'ids' in match and case['inventory_id'] not in match['ids']:
        return False
    return bool({'phase', 'kind', 'families', 'ids'} & set(match))


_PLAN_INDEX = []


def reachable_bindings(case):
    """Every binding id a case can touch: its typed binding, ALL supporting bindings of its fixture family bundle and
    every interface in its static call plan. Deliberately conservative (the bundle may name more than the arm uses)."""
    binding = case['binding'] or {}
    ids = set(binding.get('supporting_bindings') or {})
    typed = case.get('typed_binding') or {}
    if typed.get('id'):
        ids.add(typed['id'])
    if binding.get('kind') == 'family':
        if not _PLAN_INDEX:
            from iface_callplan import PlanIndex
            _PLAN_INDEX.append(PlanIndex(ROOT))
        plan = _PLAN_INDEX[0].plan(case)
        ids |= set(plan.get('arm_interfaces', ()))
        for function in plan.get('functions', ()):
            ids |= set(function.get('interfaces', ()))
        supporting = plan.get('supporting_bindings') or ()
        ids |= set(supporting)
    return ids


def risky_classes(case, rules):
    """{category: sorted ids that matched} for every banned binding class this case reaches."""
    ids = reachable_bindings(case)
    hits = {}
    for klass in rules.get('binding_classes', ()):
        pattern = re.compile(klass['pattern'])
        matched = sorted(i for i in ids if pattern.search(i))
        if matched:
            hits[klass['category']] = matched
    return hits


def reduce_catalog(catalog, rules):
    unknown = {i for rule in rules['rules'] for i in rule['match'].get('ids', ())} - \
        {case['inventory_id'] for case in catalog['cases']}
    if unknown:
        raise ValueError(f'exclusion rules name IDs not in the catalog: {sorted(unknown)}')
    reduced = copy.deepcopy(catalog)
    excluded = []
    for case in reduced['cases']:
        if not executes(case['binding']):
            continue
        for rule in rules['rules']:
            if matches(case, rule['match']):
                original = case['binding']
                case['binding'] = {
                    'kind': 'family_forbidden', 'family': original.get('family') or original['kind'],
                    'typed_binding': case['typed_binding'],
                    'run_exclusion': {'category': rule['category'], 'reason': rule['reason'],
                                      'original_kind': original['kind'], 'phase': original.get('phase'),
                                      'original_binding': original},
                }
                excluded.append((case['index'], case['inventory_id'], rule['category']))
                break
        else:
            hits = risky_classes(case, rules)
            if hits:
                original = case['binding']
                category = sorted(hits)[0]
                case['binding'] = {
                    'kind': 'family_forbidden', 'family': original.get('family') or original['kind'],
                    'typed_binding': case['typed_binding'],
                    'run_exclusion': {'category': category,
                                      'reason': 'reaches banned binding classes: ' + ', '.join(
                                          f'{k} ({len(v)} ids, e.g. {v[0]})' for k, v in sorted(hits.items())),
                                      'original_kind': original['kind'], 'phase': original.get('phase'),
                                      'binding_classes': {k: v[:8] for k, v in sorted(hits.items())},
                                      'original_binding': original},
                }
                excluded.append((case['index'], case['inventory_id'], category))
    audit(reduced, rules)
    return reduced, excluded


# ---- widening: every class, in small batches, lowest risk first ----------------------------------------
HARD = frozenset({'user_exception_e27'})   # needs the E27 runtime, not a ban; callback_phase runs on the callback ELF (PHASE3_IFACE_CALLBACKS)
# lowest risk first: the order batches are taken in
RANK = ['bindings_locking_sleep', 'bindings_credential_refcount', 'process_enumeration', 'bindings_process_enumeration',
        'bindings_user_copy', 'user_copy_gate', 'bindings_network', 'bindings_vfs_fd', 'bindings_fork_exec_signal',
        'bindings_shm_jit', 'memory_mapping', 'bindings_memory_mapping', 'callback_phase']


def case_categories(case, rules):
    """Every exclusion category that applies to an executing case (rule matches and reachable binding classes)."""
    cats = {rule['category'] for rule in rules['rules'] if matches(case, rule['match'])}
    return cats | set(risky_classes(case, rules))


def widen_catalog(catalog, rules, allow, batch=0, size=10, include_base=False, only_ids=None):
    """Catalog for ONE widening batch. `allow` = categories that may execute (never the HARD ones). Candidates are
    ordered by risk (RANK) then index; batch `batch` of `size` runs, everything else becomes host-only. Returns
    (catalog, excluded, candidates) with candidates = the full ordered list [(index, id, categories)]."""
    allow = frozenset(allow)
    if allow & HARD:
        raise ValueError(f'needs the callback/E27 runtime: {sorted(allow & HARD)}')
    widened = copy.deepcopy(catalog)
    candidates, forbidden = [], {}
    for case in widened['cases']:
        if not executes(case['binding']):
            continue
        cats = case_categories(case, rules)
        if cats & HARD:
            forbidden[case['index']] = sorted(cats & HARD)[0]
        elif cats - allow:
            forbidden[case['index']] = sorted(cats - allow)[0]
        elif only_ids is not None and case['inventory_id'] not in only_ids:
            forbidden[case['index']] = 'batch_not_selected'
        elif not cats and not include_base and only_ids is None:
            forbidden[case['index']] = 'already_tested_base'
        else:
            candidates.append((case['index'], case['inventory_id'], sorted(cats)))
    def risk(item):
        ranks = [RANK.index(c) for c in item[2] if c in RANK]
        return (max(ranks) if ranks else -1, item[0])
    candidates.sort(key=risk)
    chosen = {item[0] for item in candidates[batch * size:(batch + 1) * size]}
    for item in candidates:
        if item[0] not in chosen:
            forbidden[item[0]] = 'batch_not_selected'
    excluded = []
    for case in widened['cases']:
        if case['index'] in forbidden:
            original = case['binding']
            case['binding'] = {
                'kind': 'family_forbidden', 'family': original.get('family') or original['kind'],
                'typed_binding': case['typed_binding'],
                'run_exclusion': {'category': forbidden[case['index']], 'reason': 'widening batch rules',
                                  'original_kind': original['kind'], 'phase': original.get('phase'),
                                  'original_binding': original}}
            excluded.append((case['index'], case['inventory_id'], forbidden[case['index']]))
    for case in widened['cases']:               # independent audit of the output
        if executes(case['binding']):
            cats = case_categories(case, rules)
            if cats & HARD or cats - allow or (case['binding'].get('phase') == 'callback' and 'callback_phase' not in allow) or \
                    case['binding']['kind'] == 'user_exception':
                raise ValueError(f'widening batch still executes {case["inventory_id"]}: {sorted(cats)}')
    return widened, excluded, candidates



def audit(reduced, rules):
    """Independent check on the OUTPUT: nothing banned may still execute."""
    banned_families = {f for r in rules['rules'] for f in r['match'].get('families', ())}
    banned_ids = {i for r in rules['rules'] for i in r['match'].get('ids', ())}
    cases = reduced['cases']
    if cases[-1]['inventory_id'] != 'ps5.user_exception_delivery.e27' or \
            any(case['index'] != i for i, case in enumerate(cases)):
        raise ValueError('reduced catalog must stay ordered and end with E27')
    for case in cases:
        binding = case['binding']
        if not executes(binding):
            continue
        problems = []
        if binding.get('phase') == 'callback':
            problems.append('callback phase')
        if binding.get('runtime_owner') not in (None, 'SELF'):
            problems.append('non-SELF runtime owner')
        if FORBIDDEN_WITNESSES & set(binding.get('witnesses') or ()):
            problems.append('clone/fault/reentry witness')
        if binding.get('family') in banned_families:
            problems.append('banned family')
        if case['inventory_id'] in banned_ids:
            problems.append('banned id')
        if binding['kind'] == 'user_exception':
            problems.append('E27')
        hits = risky_classes(case, rules)
        if hits:
            problems.append('banned binding classes ' + ', '.join(sorted(hits)))
        if problems:
            raise ValueError(f'reduced catalog still executes {case["inventory_id"]}: {problems}')


def report(full, reduced, excluded, rules):
    def count(catalog):
        return sum(executes(c['binding']) for c in catalog['cases'])
    by_category = {}
    for index, ident, category in excluded:
        by_category.setdefault(category, []).append({'index': index, 'id': ident})
    reasons = {}
    for rule in list(rules['rules']) + list(rules.get('binding_classes', ())):
        reasons.setdefault(rule['category'], []).append(rule['reason'])
    return {
        'catalog_sha256_full': hashlib.sha256(json.dumps(full, sort_keys=True, separators=(',', ':')).encode()).hexdigest(),
        'catalog_sha256_reduced': hashlib.sha256(json.dumps(reduced, sort_keys=True, separators=(',', ':')).encode()).hexdigest(),
        'rules_sha256': hashlib.sha256(RULES.read_bytes()).hexdigest(),
        'cases_total': len(full['cases']), 'executing_full': count(full), 'executing_reduced': count(reduced),
        'excluded_total': len(excluded),
        'categories': {k: {'count': len(v), 'reasons': reasons.get(k, ['widening batch rules']), 'cases': v} for k, v in by_category.items()},
    }


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--full-catalog', type=Path, help='ps5_catalog.py output (default: generate it now)')
    parser.add_argument('--output', type=Path, required=True, help='reduced catalog JSON (must not exist)')
    parser.add_argument('--report', type=Path, required=True, help='exclusion report JSON (must not exist)')
    parser.add_argument('--allow', default='', help='widening: comma-separated categories that may execute')
    parser.add_argument('--batch', type=int, default=0)
    parser.add_argument('--batch-size', type=int, default=10)
    parser.add_argument('--only-ids', type=Path, help='widening: rerun exactly these inventory ids (one per line)')
    parser.add_argument('--include-base', action='store_true', help='widening: also run the cases that need no allowance')
    args = parser.parse_args(argv)
    if args.full_catalog:
        full = json.loads(args.full_catalog.read_text())
    else:
        from ps5_catalog import generate
        full = generate()
    rules = json.loads(RULES.read_text())
    if args.allow:
        reduced, excluded, candidates = widen_catalog(full, rules, args.allow.split(','), args.batch, args.batch_size,
                                                      args.include_base,
                                                      set(args.only_ids.read_text().split()) if args.only_ids else None)
        print(json.dumps({'candidates': len(candidates), 'batch': args.batch, 'size': args.batch_size}))
    else:
        reduced, excluded = reduce_catalog(full, rules)
    args.output.parent.mkdir(parents=True, exist_ok=True)
    with args.output.open('x') as stream:
        json.dump(reduced, stream, indent=2, sort_keys=True)
        stream.write('\n')
    with args.report.open('x') as stream:
        json.dump(report(full, reduced, excluded, rules), stream, indent=2, sort_keys=True)
        stream.write('\n')
    summary = report(full, reduced, excluded, rules)
    print(json.dumps({k: summary[k] for k in ('cases_total', 'executing_full', 'executing_reduced', 'excluded_total')} |
                     {c: v['count'] for c, v in summary['categories'].items()}, sort_keys=True))
    return 0


if __name__ == '__main__':
    sys.exit(main())
