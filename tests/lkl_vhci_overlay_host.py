#!/usr/bin/env python3
"""Drift gate for kernel/drivers/usb/usbip/vhci_sysfs.c: the overlay is a copy of the upstream file with attach and detach split out for in-kernel callers.
An upstream bump (kernel/.upstream) that changes the file fails here: redo the split on the new file and record its digest.

Usage: tests/lkl_vhci_overlay_host.py   (LKL_SOURCE: the pinned upstream checkout, default vendor/lkl, else ~/lkl-freebsd/vendor/lkl)
"""
import hashlib
import os
from pathlib import Path
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[1]
NAME = 'drivers/usb/usbip/vhci_sysfs.c'
UPSTREAM_SHA256 = 'fd4e4f13958bd06c5aad5cdeed4688f6cc3c9646c607b788d38d3d571708ffe6'


def main():
    source = os.environ.get('LKL_SOURCE') or next((p for p in (ROOT / 'vendor/lkl', Path.home() / 'lkl-freebsd/vendor/lkl') if p.is_dir()), None)
    if source is None:
        sys.exit('set LKL_SOURCE to the pinned upstream checkout')
    pin = (ROOT / 'kernel/.upstream').read_text().strip()
    upstream = subprocess.check_output(['git', '-C', str(source), 'show', f'{pin}:{NAME}'])
    digest = hashlib.sha256(upstream).hexdigest()
    if digest != UPSTREAM_SHA256:
        sys.exit(f'upstream {NAME} at {pin} changed ({digest}): rebase the overlay kernel/{NAME} on it and update UPSTREAM_SHA256')
    print('PASS')


if __name__ == '__main__':
    main()
