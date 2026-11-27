#!/usr/bin/env python3
"""Checkout locked source revisions without modifying existing checkouts."""
import argparse
import json
from pathlib import Path
import subprocess

ROOT = Path(__file__).resolve().parents[1]

parser = argparse.ArgumentParser()
source = parser.add_mutually_exclusive_group()
source.add_argument(
    '--freebsd', action='store_true',
    help='fetch the locked FreeBSD source instead of the default LKL source',
)
source.add_argument(
    '--image-tools', action='store_true',
    help='fetch the locked archive-to-ext4 builder for image provisioning',
)
args = parser.parse_args()
locks = json.loads((ROOT / 'sources.lock.json').read_text())


def ensure_checkout(name: str, path: Path, url: str, expected: str) -> str:
    if path.is_dir() and not any(path.iterdir()):
        path.rmdir()
    if not path.exists():
        path.parent.mkdir(parents=True, exist_ok=True)
        subprocess.run(['git', 'init', str(path)], check=True)
        subprocess.run(
            ['git', '-C', str(path), 'remote', 'add', 'origin', url],
            check=True,
        )
        subprocess.run(
            ['git', '-C', str(path), 'fetch', '--depth', '1', 'origin', expected],
            check=True,
        )
        subprocess.run(
            ['git', '-C', str(path), 'checkout', '--detach', 'FETCH_HEAD'],
            check=True,
        )
    try:
        actual = subprocess.check_output(
            ['git', '-C', str(path), 'rev-parse', 'HEAD'],
            text=True,
            stderr=subprocess.STDOUT,
        ).strip()
    except subprocess.CalledProcessError as error:
        detail = error.output.strip()
        raise SystemExit(
            f'existing path is not a usable {name} checkout: {path}'
            + (f'\n{detail}' if detail else '')
        ) from error
    if actual != expected:
        raise SystemExit(
            f'existing checkout is {actual}, expected {expected}; '
            'refusing to modify it'
        )
    print(f'{name.upper()}_SOURCE_PIN_OK {actual}')
    return actual


if args.freebsd:
    lock = locks['freebsd']
    ensure_checkout(
        'freebsd', ROOT / 'vendor/freebsd-src', lock['source_url'],
        lock['source_commit'],
    )
elif args.image_tools:
    lock = locks['image_builder']
    ensure_checkout(
        'e2fsprogs', ROOT / 'vendor/e2fsprogs', lock['url'], lock['commit'],
    )
else:
    lock = locks['lkl']
    ensure_checkout('lkl', ROOT / 'vendor/lkl', lock['url'], lock['commit'])
