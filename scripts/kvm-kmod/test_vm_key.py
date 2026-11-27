#!/usr/bin/env python3
"""Key-discovery tests use disposable dummy files, never copy a real key."""

import json
from pathlib import Path
import tempfile

from vm_key import resolve_ssh_key


def main():
    count = 0
    with tempfile.TemporaryDirectory(prefix='klkl-vm-key-') as temporary:
        base = Path(temporary)
        home = base / 'home'
        home.mkdir()
        checkout = home / 'lkl-kernel'
        archived = checkout / 'artifacts/run/source'
        archived.mkdir(parents=True)
        key = checkout / 'vm/id_ed25519'
        key.parent.mkdir()
        key.write_text('DUMMY TEST KEY, NOT PRIVATE KEY MATERIAL\n')
        assert resolve_ssh_key(archived, environ={}, home=home) == key
        assert not (archived / 'vm/id_ed25519').exists()
        count += 1
        external_archive = base / 'external/source'
        external_archive.mkdir(parents=True)
        assert resolve_ssh_key(external_archive, environ={}, home=home) == key
        count += 1
        key.unlink()
        sibling = home / 'lkl-freebsd/vm/id_ed25519'
        sibling.parent.mkdir(parents=True)
        sibling.write_text('DUMMY SIBLING TEST KEY\n')
        assert resolve_ssh_key(external_archive, environ={}, home=home) == sibling
        count += 1
        config = home / '.config/kvm-kmod/key-path'
        config.parent.mkdir(parents=True)
        configured_key = config.parent / 'custom-key'
        configured_key.write_text('DUMMY CONFIGURED TEST KEY\n')
        config.write_text('custom-key\n')
        assert resolve_ssh_key(external_archive, environ={}, home=home) == configured_key
        count += 1
        explicit = base / 'explicit-key'
        explicit.write_text('DUMMY EXPLICIT TEST KEY\n')
        assert resolve_ssh_key(external_archive, environ={'KVM_KMOD_KEY': str(explicit)}, home=home) == explicit
        count += 1
        try:
            resolve_ssh_key(external_archive, environ={'KVM_KMOD_KEY': str(base / 'missing')}, home=home)
        except FileNotFoundError:
            count += 1
        else:
            raise AssertionError('missing explicit key silently fell back')
        config.unlink()
        sibling.unlink()
        try:
            resolve_ssh_key(external_archive, environ={}, home=home)
        except FileNotFoundError as error:
            assert str(sibling) in str(error) and 'tried' in str(error), error      # the message names every path tried
            count += 1
        else:
            raise AssertionError('missing default key did not fail')
    print(json.dumps({'passed': True, 'cases': count, 'real_key_copied': False}))
    return 0


if __name__ == '__main__':
    raise SystemExit(main())
