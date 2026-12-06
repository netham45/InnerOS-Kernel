"""Corpus-backed images for host tests; missing inputs skip, corrupt inputs fail."""
import hashlib
import json
from pathlib import Path
import sys
import unittest

CORPUS = json.loads((Path(__file__).resolve().parents[1] / 'ps5/fw/corpus.json').read_text())
IMAGES = {image['name']: image for image in CORPUS['images']}


def require_image(name):
    image = IMAGES[name]
    path = Path(image['path']).expanduser()
    if not path.is_file():
        message = f'{name}: image unavailable: {path}'
        print(f'SKIP {message}', file=sys.stderr)
        raise unittest.SkipTest(message)
    size = path.stat().st_size
    if size != image['size']:
        raise AssertionError(f'{name}: image size mismatch: {size} != {image["size"]} ({path})')
    with path.open('rb') as stream:
        digest = hashlib.file_digest(stream, 'sha256').hexdigest()
    if digest.lower() != image['sha256'].lower():
        raise AssertionError(f'{name}: image sha256 mismatch: {digest} != {image["sha256"]} ({path})')
    return image, path
