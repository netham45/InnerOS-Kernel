"""Immutable 10.60 extraction inputs, usable without the source Git commit."""
import hashlib
import json
from functools import cache
from pathlib import Path, PurePosixPath
import subprocess

ROOT = Path(__file__).resolve().parents[1]
BASELINE = '62bc541a997d7ccd7a31bf27dc291d261209c683'
FIXTURE = ROOT / 'ps5/fw/baseline/62bc541a'


@cache
def manifest():
    data = json.loads((FIXTURE / 'MANIFEST.json').read_text())
    if data.get('source_commit') != BASELINE or not isinstance(data.get('files'), dict):
        raise ValueError('invalid 10.60 baseline manifest')
    return data['files']


def files():
    return tuple(sorted(manifest()))


@cache
def git_available():
    return subprocess.run(['git', 'cat-file', '-e', BASELINE + '^{commit}'],
                          cwd=ROOT, stdout=subprocess.DEVNULL,
                          stderr=subprocess.DEVNULL).returncode == 0


def git_bytes(path):
    return subprocess.check_output(['git', 'show', f'{BASELINE}:{path}'], cwd=ROOT)

def read_bytes(path):
    if (not isinstance(path, str) or not path or PurePosixPath(path).is_absolute()
            or '..' in PurePosixPath(path).parts or path not in manifest()):
        raise ValueError(f'not a frozen 10.60 baseline source: {path}')
    content = (FIXTURE / path).read_bytes()
    if hashlib.sha256(content).hexdigest() != manifest()[path]:
        raise ValueError(f'baseline fixture checksum mismatch: {path}')
    if git_available() and content != git_bytes(path):
        raise ValueError(f'baseline fixture differs from {BASELINE}:{path}')
    return content


def lines(path):
    return read_bytes(path).decode().splitlines()
