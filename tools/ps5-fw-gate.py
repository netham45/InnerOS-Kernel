#!/usr/bin/env python3
"""Check recipe ownership and scan each pinned PS5 kernel against the 10.60 registry.

The comparison for non-golden images is informational: changed addresses/layouts are
expected there. Only the golden image is required to agree with the registry.
"""
import argparse
import hashlib
import importlib.util
import json
from collections import Counter, defaultdict
from pathlib import Path
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[1]
FW = ROOT / 'ps5/fw'
ASSIGN_SPEC = importlib.util.spec_from_file_location('ps5_fw_assign', ROOT / 'tools/ps5-fw-assign.py')
assign_module = importlib.util.module_from_spec(ASSIGN_SPEC)
ASSIGN_SPEC.loader.exec_module(assign_module)
COLUMNS = ('owned', 'resolved', '==golden', 'mismatched', 'unresolved', 'conflict', 'norecipe')


def structure(root=ROOT):
    """Return (ownership, errors), without needing the engine or kernel images."""
    fw = root / 'ps5/fw'
    errors = []
    registry = json.loads((fw / 'registry.json').read_text())
    rules = json.loads((fw / 'assignment.json').read_text())['rules']
    records = registry['records']
    if registry.get('schema') != 1:
        errors.append('registry schema must be 1')
    ids = Counter(r['id'] for r in records)
    errors.extend(f'registry ID {rid} occurs {count} times' for rid, count in sorted(ids.items()) if count != 1)
    by_id = {r['id']: r for r in records}
    owners = {rid: assign_module.family_of(record, rules) for rid, record in by_id.items()}
    errors.extend(f'registry ID {rid} has no family' for rid, family in sorted(owners.items()) if family is None)
    known_families = {r['family'] for r in rules}
    seen = defaultdict(list)
    recipe_dir = fw / 'recipes'
    if not recipe_dir.is_dir():
        errors.append(f'missing recipes directory: {recipe_dir}')
    for path in sorted(recipe_dir.glob('*.json')):
        fragment = json.loads(path.read_text())
        family = fragment.get('family')
        if fragment.get('schema') != 1 or family != path.stem or family not in known_families:
            errors.append(f'{path.name}: invalid schema or family (expected {path.stem})')
        for section in ('helpers', 'recipes'):
            for recipe in fragment.get(section, []):
                rid = recipe['id']
                seen[rid].append(path.name)
                if rid.startswith('h.'):
                    if section != 'helpers':
                        errors.append(f'{path.name}: helper {rid} belongs in helpers')
                    if family != 'anchors' and not rid.startswith(f'h.{family}.'):
                        errors.append(f'{path.name}: helper {rid} belongs to another family')
                elif section != 'recipes':
                    errors.append(f'{path.name}: registry ID {rid} belongs in recipes')
                elif rid not in by_id:
                    errors.append(f'{path.name}: unknown registry ID {rid}')
                elif owners[rid] != family:
                    errors.append(f'{path.name}: {rid} belongs to {owners[rid]}, not {family}')
    for rid, paths in sorted(seen.items()):
        if len(paths) != 1:
            errors.append(f'recipe ID {rid} occurs {len(paths)} times in {", ".join(paths)}')
    return owners, errors


def same_value(actual, expected):
    if isinstance(expected, dict):
        return isinstance(actual, dict) and actual.keys() == expected.keys() and all(
            same_value(actual[k], v) for k, v in expected.items())
    if isinstance(expected, int):
        return type(actual) is int and actual == expected
    if isinstance(expected, str) and expected.startswith('0x'):
        try:
            return int(actual, 0) == int(expected, 0)
        except (TypeError, ValueError):
            return False
    return actual == expected


def scan_image(image, root=ROOT):
    """Check image integrity *before* invoking the scanner; return (report, error)."""
    path = Path(image['path']).expanduser()
    if not path.is_file():
        return None, f'{image["name"]}: missing image {path}'
    size = path.stat().st_size
    if size != image['size']:
        return None, f'{image["name"]}: size mismatch: {size} != {image["size"]} ({path})'
    with path.open('rb') as stream:
        digest = hashlib.file_digest(stream, 'sha256').hexdigest()
    if digest.lower() != image['sha256'].lower():
        return None, f'{image["name"]}: sha256 mismatch: {digest} != {image["sha256"]} ({path})'
    with tempfile.TemporaryDirectory(prefix='ps5-fw-gate-') as directory:
        output = Path(directory) / 'resolved.json'
        command = [str(root / 'tools/ps5-fwscan'), '--image', str(path),
                   '--base', image['base'], '--size-check', str(image['size']),
                   '--text-end', image['text_end'], '--data-start', image['data_start'],
                   '--recipes', str(root / 'ps5/fw/recipes'),
                   '--registry', str(root / 'ps5/fw/registry.json'), '--out', str(output)]
        if image.get('pages'):
            command.extend(('--page-sidecar', str(Path(image['pages']).expanduser())))
        for key in ('firmware', 'soc_id'):
            if image.get(key) is not None:
                command.extend(('--env', f'{key}={image[key]}'))
        try:
            process = subprocess.run(command, capture_output=True, text=True)
        except OSError as exc:
            return None, f'{image["name"]}: engine launch failed: {exc}'
        if process.returncode:
            return None, (f'{image["name"]}: engine exit {process.returncode}: '
                          f'{process.stderr.strip() or process.stdout.strip()}')
        try:
            report = json.loads(output.read_text())
        except (OSError, ValueError) as exc:
            return None, f'{image["name"]}: engine output invalid: {exc}'
    if report.get('image', {}).get('sha256', '').lower() != digest:
        return None, f'{image["name"]}: engine output image digest disagrees with corpus'
    return report, None


def run(names=None, root=ROOT):
    owners, structure_errors = structure(root)
    records = {r['id']: r for r in json.loads((root / 'ps5/fw/registry.json').read_text())['records']}
    corpus = json.loads((root / 'ps5/fw/corpus.json').read_text())
    images = corpus['images']
    if names is not None:
        unknown = set(names) - {image['name'] for image in images}
        if unknown:
            raise ValueError(f'unknown corpus image(s): {", ".join(sorted(unknown))}')
        images = [image for image in images if image['name'] in names]
    result = {'schema': 1, 'structure_errors': structure_errors, 'images': {},
              'missing_images': [], 'ok': not structure_errors}
    for image in images:
        name = image['name']
        report, error = scan_image(image, root)
        if error and error.startswith(f'{name}: missing image '):
            result['missing_images'].append(name)
        families = defaultdict(lambda: {column: 0 for column in COLUMNS})
        details = {'mismatched': {}, 'unresolved': {}, 'conflict': {}, 'norecipe': {}}
        norecipe_by_family = defaultdict(list)
        boot = {}
        for rid, record in sorted(records.items()):
            family = owners.get(rid) or 'UNASSIGNED'
            row = families[family]
            row['owned'] += 1
            entry = report.get('ids', {}).get(rid) if report is not None else None
            if entry is None:
                status, reason, value = 'unresolved', 'missing engine result', None
            else:
                status, reason, value = entry.get('status'), entry.get('reason'), entry.get('value')
            if status == 'resolved':
                row['resolved'] += 1
                if same_value(value, record['value']):
                    row['==golden'] += 1
                else:
                    row['mismatched'] += 1
                    details['mismatched'][rid] = {'expected': record['value'], 'actual': value}
            elif status == 'conflict':
                row['conflict'] += 1
                details['conflict'][rid] = {'reason': reason, 'lists': entry.get('lists', [])}
            else:
                row['unresolved'] += 1
                details['unresolved'][rid] = reason or status
                if reason == 'norecipe':
                    row['norecipe'] += 1
                    details['norecipe'][rid] = reason
                    norecipe_by_family[family].append(rid)
            if record.get('boot_variant'):
                boot[rid] = {'status': status, 'value': value, 'reason': reason}
        if report is not None:
            extra = set(report.get('ids', {})) - set(records)
            if extra - {rid for rid in extra if rid.startswith('h.')}:
                error = (error or '') + f' engine returned unknown IDs: {sorted(rid for rid in extra if not rid.startswith("h."))}'
        image_result = {'golden': image['golden'], 'error': error,
                        'families': dict(sorted(families.items())),
                        'norecipe_by_family': dict(sorted(norecipe_by_family.items())),
                        'boot_variant': boot, 'details': details}
        result['images'][name] = image_result
        if error or sum(x['conflict'] for x in families.values()) or (
                image['golden'] and any(x['resolved'] != x['owned'] or x['mismatched']
                                        for x in families.values())):
            result['ok'] = False
    return result


def print_table(summary, stream=sys.stdout):
    for error in summary['structure_errors']:
        print(f'STRUCTURE FAILURE: {error}', file=stream)
    for name, image in summary['images'].items():
        print(f'{name} ({"golden" if image["golden"] else "comparison only"})', file=stream)
        if image['error']:
            label = 'IMAGES UNAVAILABLE' if name in summary.get('missing_images', []) else 'FAILURE'
            print(f'  {label}: {image["error"]}', file=stream)
        print(f'{"family":20} ' + ' '.join(f'{column:>11}' for column in COLUMNS), file=stream)
        for family, counts in image['families'].items():
            print(f'{family:20} ' + ' '.join(f'{counts[column]:>11}' for column in COLUMNS), file=stream)
            norecipe = image['norecipe_by_family'].get(family, [])
            if norecipe:
                shown = ', '.join(norecipe[:10])
                more = f' (+{len(norecipe) - 10} more)' if len(norecipe) > 10 else ''
                print(f'  norecipe {family}: {shown}{more}', file=stream)
        for rid, entry in image['boot_variant'].items():
            print(f'  BOOT_VARIANT {rid}: {entry["status"]} {entry["value"]}', file=stream)


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--json', nargs='?', const='-', metavar='PATH',
                        help='write machine-readable summary to PATH (stdout if omitted)')
    args = parser.parse_args(argv)
    summary = run()
    print_table(summary, stream=sys.stderr if args.json == '-' else sys.stdout)
    if args.json is not None:
        payload = json.dumps(summary, indent=2) + '\n'
        if args.json == '-':
            sys.stdout.write(payload)
        else:
            Path(args.json).write_text(payload)
    if summary['ok']:
        return 0
    failures = summary['structure_errors'] or any(
        image['error'] and name not in summary['missing_images']
        or any(counts['conflict'] for counts in image['families'].values())
        or (image['golden'] and not image['error'] and any(
            counts['resolved'] != counts['owned'] or counts['mismatched']
            for counts in image['families'].values()))
        for name, image in summary['images'].items())
    return 1 if failures else 2


if __name__ == '__main__':
    sys.exit(main())
