#!/usr/bin/env python3
"""Generate the 10.60 reference from the pinned image and registry."""
import argparse
import hashlib
import json
from pathlib import Path

ROOT = Path(__file__).resolve().parents[3]


def build_string(image):
    # Match discover.c: first printable r<digits>/releases/ build identifier.
    for i in range(len(image) - 30):
        if image[i] != ord('r') or not ord('0') <= image[i + 1] <= ord('9'):
            continue
        j = i + 1
        while j < i + 12 and ord('0') <= image[j] <= ord('9'):
            j += 1
        if j == i + 1 or j + 10 >= len(image) or image[j:j + 10] != b'/releases/':
            continue
        n = 0
        while n < 158 and i + n < len(image) and 32 <= image[i + n] < 127:
            n += 1
        if 22 <= n < 158:
            return image[i:i + n].decode('ascii')
    raise ValueError('image lacks a recognized build identifier')


def text_digest(image, base, text_end):
    text = bytearray(image[:text_end])
    for offset in range(0, text_end - 7, 8):
        pointer = int.from_bytes(text[offset:offset + 8], 'little')
        if base <= pointer < base + len(image):
            text[offset:offset + 8] = b'\x00' * 8
    return hashlib.sha256(text).hexdigest()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--registry', type=Path, default=ROOT / 'ps5/fw/registry.json')
    parser.add_argument('--corpus', type=Path, default=ROOT / 'ps5/fw/corpus.json')
    parser.add_argument('--output', type=Path, default=ROOT / 'ps5/fw/reference/10.60.json')
    args = parser.parse_args()
    images = json.loads(args.corpus.read_text())['images']
    golden = next(row for row in images if row.get('golden') and row['name'] == '10.60')
    image = Path(golden['path']).expanduser().read_bytes()
    if len(image) != golden['size'] or hashlib.sha256(image).hexdigest() != golden['sha256']:
        parser.error('10.60 image does not match pinned corpus SHA-256 and size')
    text_end = int(golden['text_end'], 16)
    registry = json.loads(args.registry.read_text())
    if registry['schema'] != 1:
        parser.error('invalid registry schema')
    rows = sorted(registry['records'], key=lambda row: row['id'])
    values = {row['id']: row['value'] for row in rows}
    if len(values) != len(rows):
        parser.error('duplicate registry ID')
    reference = {
        'schema': 1,
        'identity': {'firmware': golden['firmware'], 'soc_id': golden['soc_id'],
                     'build': build_string(image),
                     'masked_text_sha256': text_digest(image, int(golden['base'], 16), text_end)},
        'values': values,
    }
    args.output.parent.mkdir(parents=True, exist_ok=True)
    args.output.write_text(json.dumps(reference, indent=2, sort_keys=True) + '\n')
    print(f'{args.output}: {len(values)} IDs, masked text {reference["identity"]["masked_text_sha256"]}')


if __name__ == '__main__':
    main()
