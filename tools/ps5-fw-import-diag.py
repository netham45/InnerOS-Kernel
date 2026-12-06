#!/usr/bin/env python3
"""Import an InnerOS diagnostics archive into the offline firmware-discovery corpus."""
import argparse
import hashlib
import json
import mmap
from pathlib import Path
import re
import shutil
import struct
import subprocess
import sys
import tarfile

ROOT = Path(__file__).resolve().parents[1]
PAGE = 4096
MAX_IMAGE = 128 * 1024 * 1024
NAME = re.compile(r'[A-Za-z0-9][A-Za-z0-9._-]*\Z')


def number(value):
    return int(value, 0) if isinstance(value, str) else int(value)


def member(archive, path, required=True):
    matches = [m for m in archive.getmembers() if m.name.removeprefix('./') == path]
    if len(matches) > 1 or (matches and not matches[0].isfile()):
        raise ValueError(f'unsafe or duplicate archive member: {path}')
    if not matches:
        if required:
            raise ValueError(f'missing {path}')
        return None
    return archive.extractfile(matches[0])


def elf_image(source, target, layout):
    """Translate the launcher's two PT_LOAD segments to one base-relative raw image."""
    header = source.read(PAGE)
    if len(header) != PAGE or header[:6] != b'\x7fELF\x02\x01':
        raise ValueError('kernel/kernel.elf is not a 64-bit little-endian ELF')
    if struct.unpack_from('<H', header, 16)[0] != 4 or struct.unpack_from('<H', header, 18)[0] != 62:
        raise ValueError('kernel/kernel.elf must be an x86-64 core ELF')
    phoff = struct.unpack_from('<Q', header, 32)[0]
    entsize, count = struct.unpack_from('<HH', header, 54)
    if phoff + entsize * count > PAGE or entsize != 56 or count not in (1, 2):
        raise ValueError('kernel/kernel.elf has invalid program headers')
    base = number(layout['base'])
    segments = []
    for i in range(count):
        ph = struct.unpack_from('<IIQQQQQQ', header, phoff + i * entsize)
        p_type, flags, offset, va, _, filesz, memsz, align = ph
        if p_type != 1 or align != PAGE or offset % PAGE or va % PAGE or va < base or filesz != memsz:
            raise ValueError('unexpected kernel ELF segment')
        start = va - base
        if start % PAGE or filesz % PAGE or start + filesz > MAX_IMAGE:
            raise ValueError('unaligned or oversized kernel ELF segment')
        segments.append((start, offset, filesz, 'text' if flags & 1 else 'data'))
    segments.sort()
    if not segments or segments[0][0] != 0 or len({part[3] for part in segments}) != len(segments):
        raise ValueError('kernel ELF does not start at the text base')
    size = max(start + length for start, _, length, _ in segments)
    text_end = segments[0][2]
    if 'text' not in layout['segments'] or number(layout['segments']['text']['size']) != text_end:
        raise ValueError('kernel/layout.json disagrees with text ELF segment')
    if len(segments) == 2 and (segments[1][3] != 'data' or
                               segments[1][0] < text_end or
                               number(layout['segments']['data']['size']) != segments[1][2]):
        raise ValueError('kernel/layout.json disagrees with data ELF segment')
    for start, _, _, section in segments:
        if number(layout['segments'][section]['vaddr']) != base + start:
            raise ValueError(f'{section} segment vaddr differs from kernel/layout.json')
    pages = bytearray((size + PAGE - 1) // PAGE)
    with target.open('wb') as output:
        output.truncate(size)
        for start, offset, length, section in segments:
            source.seek(offset)
            output.seek(start)
            digest = hashlib.sha256()
            for pos in range(0, length, PAGE):
                chunk = source.read(PAGE)
                if len(chunk) != PAGE:
                    raise ValueError('truncated kernel ELF segment')
                output.write(chunk)
                digest.update(chunk)
                pages[(start + pos) // PAGE] = 1
            expected = layout['segments'][section]['sha256']
            if digest.hexdigest() != expected:
                raise ValueError(f'{section} segment sha256 differs from kernel/layout.json')
    return size, text_end, segments[-1][0] if len(segments) == 2 else text_end, pages


def raw_image(source, target, layout):
    """Copy a complete text-base-relative dump without manufacturing missing pages."""
    if layout.get('complete') is not True:
        raise ValueError('kernel/layout.json declares an incomplete kernel dump')
    size = number(layout['ksize'])
    written = number(layout['bytes_written'])
    if not 0 < size <= MAX_IMAGE or written != size:
        raise ValueError('kernel/layout.json has invalid ksize or bytes_written')
    digest = hashlib.sha256()
    with target.open('wb') as output:
        for offset in range(0, size, 0x4000):
            length = min(0x4000, size - offset)
            chunk = source.read(length)
            if len(chunk) != length:
                raise ValueError('truncated kernel/kernel.bin')
            output.write(chunk)
        if source.read(1):
            raise ValueError('kernel/kernel.bin exceeds kernel/layout.json ksize')
    return size


def verify_preload_base(image_path, base, text_end, image_end):
    """Independent hammer_time preload_metadata store; its value is base + image_end."""
    hammer = bytes.fromhex('48 c1 e0 1e 48 01 c7 48 89 3d')
    with image_path.open('rb') as stream, mmap.mmap(stream.fileno(), 0, access=mmap.ACCESS_READ) as data:
        first = data.find(hammer, 0, text_end)
        if first < 0 or first + len(hammer) + 4 > text_end or data.find(hammer, first + 1, text_end) >= 0:
            raise ValueError('preload_metadata store is absent or ambiguous in kernel text')
        rel = struct.unpack_from('<i', data, first + len(hammer))[0]
        global_offset = first + len(hammer) + 4 + rel
        if global_offset < text_end or global_offset + 8 > image_end:
            raise ValueError('preload_metadata global is outside kernel data')
        metadata = struct.unpack_from('<Q', data, global_offset)[0]
        if metadata < image_end or metadata - image_end != base:
            raise ValueError('preload_metadata-derived text_base differs from kernel/layout.json')


def choose_text_end(args, layout, discovered):
    """Use a firmware-specific corpus envelope, then a build-matched discovery record."""
    if args.text_end is not None:
        text_end = number(args.text_end)
    else:
        fw = number(layout['firmware'])
        corpus = json.loads((ROOT / 'ps5/fw/corpus.json').read_text())
        known = {number(row['text_end']) for row in corpus['images']
                 if number(row['firmware']) == fw and row.get('text_end')}
        if len(known) == 1:
            text_end = known.pop()
        elif (discovered and number(discovered['firmware']) == fw and layout.get('build')
              and discovered.get('build') == layout['build'] and discovered.get('text_end')):
            text_end = number(discovered['text_end'])
        else:
            raise ValueError('text_end unavailable for this firmware/build; supply --text-end')
    if text_end < PAGE or text_end % PAGE:
        raise ValueError('text_end must be positive and page-aligned')
    return text_end


def console_resolution(fw_dir, layout):
    matches = []
    for file in fw_dir.glob('*.json'):
        if not re.fullmatch(r'[0-9a-f]{64}\.json', file.name):
            continue
        entry = json.loads(file.read_text())
        identity = entry.get('identity', {})
        if identity.get('firmware') == layout['firmware'] and (
                not layout.get('soc_id') or identity.get('soc_id') == layout['soc_id']) and (
                not layout.get('build') or identity.get('build') == layout['build']):
            matches.append((file, entry))
    if not matches:
        return None
    layout_hash = layout.get('masked_text_sha256')
    matches.sort(key=lambda pair: (pair[1].get('identity', {}).get('masked_text_sha256') == layout_hash,
                                   pair[1].get('identity', {}).get('recipes_sha256') == layout.get('recipes_sha256')),
                 reverse=True)
    return matches[0]


def compare(console, offline):
    online = console.get('resolution', {}).get('ids', {}) if console else {}
    changed = []
    for rid, result in offline['ids'].items():
        earlier = online.get(rid)
        if earlier != result:
            changed.append(rid)
    return online, changed


def worksheet(path, image, registry, recipes, report, online):
    lines = [f'# Firmware {image["firmware"]} discovery worksheet', '',
             f'Image: `{image["path"]}` (sha256 `{image["sha256"]}`)', '',
             'The existing author tool has no nearest-match mode; inspect the saved image with '
             '`tools/ps5-fw-author.py sig` / `diff` and add a per-ID alternate only after validating it.', '']
    recipes_by_id = {row['id']: row for family in recipes.glob('*.json')
                     for row in json.loads(family.read_text()).get('recipes', [])}
    golden = {row['id']: row['value'] for row in registry['records']}
    for rid, result in report['ids'].items():
        if result['status'] == 'resolved':
            continue
        lines.extend([f'## {rid} — {result["status"]}', '',
                      f'- Golden 10.60: `{json.dumps(golden.get(rid))}`',
                      f'- Offline: `{json.dumps(result, sort_keys=True)}`',
                      f'- Console: `{json.dumps(online.get(rid), sort_keys=True)}`',
                      '- Recipe:', '```json', json.dumps(recipes_by_id.get(rid), indent=2, sort_keys=True), '```', ''])
    if all(row['status'] == 'resolved' for row in report['ids'].values()):
        lines.extend(['All IDs resolved with the current recipes.', ''])
    path.write_text('\n'.join(lines))


def import_archive(args):
    output = args.output_dir.expanduser()
    with tarfile.open(args.archive, 'r:gz') as archive:
        layout_file = member(archive, 'kernel/layout.json')
        layout = json.load(layout_file)
        raw_file = member(archive, 'kernel/kernel.bin', required=False)
        error_file = member(archive, 'kernel/error.json', required=False)
        error = json.load(error_file).get('error', '') if error_file else ''
        if raw_file and error_file:
            raise ValueError('kernel/error.json declares an incomplete kernel dump')
        if error and 'run discover first' not in error.lower():
            raise ValueError('kernel/error.json declares an incomplete kernel dump')
        if not layout.get('firmware') or not (layout.get('text_base') if raw_file else layout.get('base')):
            raise ValueError('kernel/layout.json lacks kernel identity')
        fw = layout['firmware']
        name = args.name or f'fw-{number(fw):08x}'
        if not NAME.fullmatch(name) or name in ('.', '..'):
            raise ValueError('invalid image name')
        output.mkdir(parents=True, exist_ok=True)
        image_path = output / f'{name}.bin'
        fw_dir = output / f'{name}.fw'
        if image_path.exists() or fw_dir.exists():
            raise ValueError(f'import destination already exists: {name}')
        fw_dir.mkdir()
        try:
            for info in archive.getmembers():
                filename = info.name.removeprefix('./')
                if not filename.startswith('core/fw/'):
                    continue
                relative = filename[len('core/fw/'):]
                if not relative or '/' in relative or not info.isfile() or len(relative) > 255:
                    raise ValueError(f'unsafe core/fw member: {filename}')
                with archive.extractfile(info) as source, (fw_dir / relative).open('xb') as dest:
                    shutil.copyfileobj(source, dest)
            discovered = json.loads((fw_dir / 'last-layout.json').read_text()) if (fw_dir / 'last-layout.json').exists() else {}
            base = number(layout['text_base'] if raw_file else layout['base'])
            if discovered and (number(discovered['firmware']) != number(fw) or
                               number(discovered['text_base']) != base or
                               (layout.get('build') and discovered.get('build') != layout['build'])):
                raise ValueError('last-layout.json identity differs from kernel/layout.json')
            if raw_file:
                if layout.get('method') != 'preload-modinfo':
                    raise ValueError('unexpected kernel/kernel.bin method')
                size = raw_image(raw_file, image_path, layout)
                text_end = choose_text_end(args, layout, discovered)
                if text_end >= size:
                    raise ValueError('text_end must precede the image end')
                verify_preload_base(image_path, base, text_end, size)
                data_start = text_end
                pages = None
            else:
                with member(archive, 'kernel/kernel.elf') as source:
                    size, text_end, data_start, pages = elf_image(source, image_path, layout)
                if error and size != text_end:
                    raise ValueError('kernel/error.json declares an incomplete kernel dump')
        except Exception:
            shutil.rmtree(fw_dir)
            image_path.unlink(missing_ok=True)
            raise
    sidecar = image_path.with_suffix('.bin.pages')
    if pages is not None and not all(pages):
        sidecar.write_bytes(pages)
    with image_path.open('rb') as stream:
        sha = hashlib.file_digest(stream, 'sha256').hexdigest()
    image = {'name': name, 'firmware': fw, 'path': str(image_path), 'sha256': sha,
             'size': size, 'base': hex(base), 'text_end': hex(text_end),
             'data_start': hex(data_start), 'soc_id': discovered.get('soc_id', layout.get('soc_id')),
             'build': discovered.get('build', layout.get('build'))}
    if sidecar.exists():
        image['pages'] = str(sidecar)
    print('Corpus entry:', json.dumps(image, sort_keys=True))
    report_path = output / f'{name}-resolved.json'
    command = [str(ROOT / 'tools/ps5-fwscan'), '--image', str(image_path),
               '--base', image['base'], '--size-check', str(size),
               '--text-end', image['text_end'], '--data-start', image['data_start'],
               '--recipes', str(ROOT / 'ps5/fw/recipes'),
               '--registry', str(ROOT / 'ps5/fw/registry.json'), '--out', str(report_path),
               '--env', f'firmware={fw}']
    if image['soc_id']:
        command += ['--env', f'soc_id={image["soc_id"]}']
    if sidecar.exists():
        command += ['--page-sidecar', str(sidecar)]
    scan = subprocess.run(command, capture_output=True, text=True)
    if scan.returncode:
        raise ValueError(f'ps5-fwscan exited {scan.returncode}: {scan.stderr.strip()}')
    report = json.loads(report_path.read_text())
    selected = console_resolution(fw_dir, discovered or {'firmware': fw})
    online, changed = compare(selected[1] if selected else None, report)
    registry = json.loads((ROOT / 'ps5/fw/registry.json').read_text())
    ownership = {}
    for path in (ROOT / 'ps5/fw/recipes').glob('*.json'):
        family = json.loads(path.read_text())
        ownership.update({row['id']: family['family'] for row in family.get('recipes', [])})
    summary = {}
    for rid, result in report['ids'].items():
        family = ownership.get(rid, '(no recipe)')
        summary.setdefault(family, {'resolved': 0, 'unresolved': 0, 'conflict': 0})[result['status']] += 1
    for family, counts in sorted(summary.items()):
        print(f'{family}: ' + ', '.join(f'{key}={counts[key]}' for key in ('resolved', 'unresolved', 'conflict')))
    print('On-console report:', selected[0] if selected else '(no matching cache entry)')
    for rid, result in report['ids'].items():
        if result['status'] != 'resolved':
            print(f'{rid}: offline={json.dumps(result, sort_keys=True)} '
                  f'console={json.dumps(online.get(rid), sort_keys=True)}')
    print(f'Console/offline diff: {len(changed)} IDs')
    for rid in changed:
        print(f'  {rid}: console={json.dumps(online.get(rid), sort_keys=True)} '
              f'offline={json.dumps(report["ids"][rid], sort_keys=True)}')
    worksheet_path = output / f'{name}-worksheet.md'
    worksheet(worksheet_path, image, registry, ROOT / 'ps5/fw/recipes', report, online)
    if args.write_corpus:
        corpus = json.loads(args.corpus.read_text())
        if any(row['name'] == name or row['path'] == image['path'] for row in corpus['images']):
            raise ValueError(f'corpus entry already exists: {name}')
        corpus['images'].append(image)
        args.corpus.write_text(json.dumps(corpus, indent=2) + '\n')
    print(f'Image: {image_path}\nOffline report: {report_path}\nWorksheet: {worksheet_path}')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('archive', type=Path)
    parser.add_argument('--name', help='unique image name (default: firmware number)')
    parser.add_argument('--write-corpus', action='store_true')
    parser.add_argument('--output-dir', type=Path, default=Path('~/ps5_kernel'))
    parser.add_argument('--text-end', type=number, help='text byte length if no matching corpus or build layout exists')
    parser.add_argument('--corpus', type=Path, default=ROOT / 'ps5/fw/corpus.json', help=argparse.SUPPRESS)
    args = parser.parse_args()
    try:
        import_archive(args)
    except (OSError, ValueError, KeyError, json.JSONDecodeError, tarfile.TarError) as exc:
        parser.exit(1, f'error: {exc}\n')


if __name__ == '__main__':
    main()
