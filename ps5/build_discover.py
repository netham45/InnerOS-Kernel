#!/usr/bin/env python3
"""Build the host discovery harness or pinned-SDK PS5 discover.elf."""
import argparse
import datetime
import hashlib
import json
import os
import re
from pathlib import Path
import subprocess

ROOT = Path(__file__).resolve().parents[1]
SOURCE = ROOT / 'ps5/fw/discover'


def sdk():
    explicit = os.environ.get('LKLFB_PS5_SDK')
    candidates = [Path(explicit)] if explicit else [ROOT / '.sdk']
    if not explicit:
        listing = subprocess.run(['git', '-C', str(ROOT), 'worktree', 'list', '--porcelain'],
                                 capture_output=True, text=True, check=True).stdout
        tree = None
        for line in listing.splitlines():
            if line.startswith('worktree '):
                tree = line[9:]
            if line == 'branch refs/heads/main' and tree:
                candidates.append(Path(tree) / '.sdk')
    pin = json.loads((ROOT / 'ps5/sdk.lock.json').read_text())
    for candidate in candidates:
        marker = candidate / '.ps5-sdk-sha256'
        if marker.is_file():
            if marker.read_text().strip() != pin['sha256']:
                raise SystemExit(f'SDK {candidate} does not match ps5/sdk.lock.json {pin["sha256"]}')
            return candidate, pin
    raise SystemExit('no pinned PS5 SDK found (set LKLFB_PS5_SDK or run ps5/install-sdk.sh)')


def embedded(out, recipes_dir, registry, references_dir):
    files = sorted(recipes_dir.glob('*.json'))
    if not files:
        raise SystemExit('no recipe fragments')
    if not registry.is_file():
        raise SystemExit(f'no merged registry: {registry}')
    digest = hashlib.sha256()
    code = ['#include <stddef.h>\n#include "reference.h"\n'
            'struct fw_recipe { const char *name; const unsigned char *json; size_t size; };\n']
    for i, path in enumerate(files):
        data = path.read_bytes()
        digest.update(path.name.encode() + b'\x00' + data)
        code.append('static const unsigned char recipe_%d[] = {%s};\n' %
                    (i, ','.join(str(byte) for byte in data)))
    code.append('const struct fw_recipe fw_recipes[] = {\n')
    for i, path in enumerate(files):
        code.append('  {%s, recipe_%d, sizeof(recipe_%d)},\n' %
                    (json.dumps(path.name), i, i))
    code.append('};\nconst size_t fw_recipe_count = sizeof(fw_recipes)/sizeof(fw_recipes[0]);\n')
    data = registry.read_bytes()
    code.append('const unsigned char fw_registry[] = {%s};\n' % ','.join(str(byte) for byte in data))
    code.append('const size_t fw_registry_size = sizeof(fw_registry);\n')
    code.append('const char fw_recipe_digest[] = "%s";\n' % digest.hexdigest())
    registry_values = {row['id']: row['value'] for row in json.loads(data)['records']}
    references = []
    for index, reference_path in enumerate(sorted(references_dir.glob('*.json'))):
        reference = json.loads(reference_path.read_text())
        identity, values = reference['identity'], reference['values']
        if reference['schema'] != 1 or values != registry_values:
            raise SystemExit(f'reference differs from registry golden values: {reference_path}')
        code.append(f'static const struct fw_ref_value fw_reference_{index}[] = {{\n')
        for record_id, value in sorted(values.items()):
            encoded = json.dumps(value, separators=(',', ':'))
            code.append('  {%s, %s},\n' % (json.dumps(record_id), json.dumps(encoded)))
        code.append('};\n')
        references.append((index, reference_path.stem, identity))
    code.append('const struct fw_reference fw_references[] = {\n')
    for index, name, identity in references:
        code.append('  {%s, %uu, %uu, %s, %s, fw_reference_%d, '
                    'sizeof(fw_reference_%d)/sizeof(fw_reference_%d[0])},\n' %
                    (json.dumps(name), int(identity['firmware'], 16), int(identity['soc_id'], 16),
                     json.dumps(identity['build']), json.dumps(identity['masked_text_sha256']),
                     index, index, index))
    code.append('};\nconst size_t fw_reference_count = '
                'sizeof(fw_references)/sizeof(fw_references[0]);\n')
    path = out / 'embedded.c'
    path.write_text(''.join(code))
    return path, digest.hexdigest()
def contract_header(out):
    names = [('LKL_KIMPORTS_VERSION', ROOT / 'core/include/lkl_kimports.h'),
             ('LKL_KABI_VERSION', ROOT / 'core/include/lkl_kabi.h')]
    definitions = []
    for name, path in names:
        match = re.search(r'^#define\s+' + name + r'\s+(\d+)u\b', path.read_text(), re.M)
        if not match:
            raise SystemExit(f'missing contract version {name}: {path}')
        definitions.append(f'#define {name} {match.group(1)}\n')
    (out / 'fw_contract.h').write_text(''.join(definitions))



def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--host', action='store_true')
    parser.add_argument('--out-dir', type=Path)
    parser.add_argument('--recipes-dir', type=Path, default=ROOT / 'ps5/fw/recipes')
    parser.add_argument('--registry', type=Path, default=ROOT / 'ps5/fw/registry.json')
    parser.add_argument('--ids-header', type=Path, default=ROOT / 'core/target/ps5/ps5_fw_ids.h')
    parser.add_argument('--references-dir', type=Path, default=ROOT / 'ps5/fw/reference')
    args = parser.parse_args()
    out = (args.out_dir or ROOT / 'build' / ('fw-discover-' + datetime.datetime.now().strftime('%Y%m%d-%H%M%S'))).resolve()
    out.mkdir(parents=True, exist_ok=False)
    generated, digest = embedded(out, args.recipes_dir, args.registry, args.references_dir)
    contract_header(out)
    env = dict(os.environ)
    flags = ['-fdebug-prefix-map=' + str(ROOT) + '=/lkl', '-fdebug-prefix-map=' + str(out) + '=/ps5discover/build',
             '-I' + str(out), '-I' + str(args.ids_header.resolve().parent), '-O2', '-g0', '-DNDEBUG']
    command = ['make', '-C', str(SOURCE), 'OUTPUT=' + str(out / ('discover-host' if args.host else 'discover.elf')),
               'EMBEDDED=' + str(generated), 'CFLAGS=' + ' '.join(flags)]
    if args.host:
        command.append('HOST=1')
    else:
        location, pin = sdk()
        env.update(PS5_PAYLOAD_SDK=str(location), LKLFB_PS5_SDK=str(location))
        command[5] += ' -fdebug-prefix-map=' + str(location) + '=/ps5sdk'
        (out / 'sdk.json').write_text(json.dumps({'tag': pin['tag'], 'sha256': pin['sha256']}) + '\n')
    done = subprocess.run(command, env=env, capture_output=True, text=True)
    (out / 'make.log').write_text(done.stdout + done.stderr)
    if done.returncode:
        raise SystemExit(f'discover build exited {done.returncode}: {out / "make.log"}\n{done.stderr[-2000:]}')
    print(json.dumps({'output': str(out / ('discover-host' if args.host else 'discover.elf')),
                      'recipe_sha256': digest, 'bytes': (out / ('discover-host' if args.host else 'discover.elf')).stat().st_size}))


if __name__ == '__main__':
    main()
