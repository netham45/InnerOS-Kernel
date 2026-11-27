#!/usr/bin/env python3
"""UNIT: the K5 drivers find the VM key through vm_key's candidate list and fail LOUDLY when there is none.

A matrix/gate tree under build/ has no sibling lkl-freebsd (scripts/core-k5.py used ROOT.parent/'lkl-freebsd/vm/id_ed25519'), so ssh ran with a missing identity file and
retried publickey 114 times ("the guest never answered").  Disposable dummy keys only; never a real key."""
import importlib.util
import json
import os
from pathlib import Path
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[1]


def load(name, path):
    spec = importlib.util.spec_from_file_location(name, path)
    module = importlib.util.module_from_spec(spec)
    sys.modules[name] = module
    spec.loader.exec_module(module)
    return module


def main():
    checks = {}
    k5 = load('core_k5_under_test', ROOT / 'scripts/core-k5.py')
    saved_env = dict(os.environ)
    try:
        with tempfile.TemporaryDirectory(prefix='klkl-k5-key-') as temporary:
            home = Path(temporary) / 'home'
            tree = home / 'lkl-kernel/build/wb-run2'                    # a gate tree under build/: ROOT.parent has no lkl-freebsd
            tree.mkdir(parents=True)
            key = home / 'lkl-freebsd/vm/id_ed25519'
            key.parent.mkdir(parents=True)
            key.write_text('DUMMY TEST KEY\n')
            k5.ROOT = tree
            os.environ.pop('KVM_KMOD_KEY', None)
            os.environ['HOME'] = str(home)
            os.environ['XDG_CONFIG_HOME'] = str(home / '.config')
            checks['finds ~/lkl-freebsd/vm key from a tree under build/'] = k5.ssh_key() == key.resolve()
            os.environ['KVM_KMOD_KEY'] = str(home / 'missing-key')
            try:
                k5.ssh_key()
                checks['a missing KVM_KMOD_KEY fails loudly'] = False
            except SystemExit as error:
                checks['a missing KVM_KMOD_KEY fails loudly'] = str(error).startswith('ssh key not found:') and 'missing-key' in str(error)
            os.environ.pop('KVM_KMOD_KEY')
            key.unlink()
            try:
                k5.ssh_key()
                checks['no key at all fails loudly with every path tried'] = False
            except SystemExit as error:
                checks['no key at all fails loudly with every path tried'] = (str(error).startswith('ssh key not found:') and str(key) in str(error)
                                                                               and 'tried' in str(error))
    finally:
        os.environ.clear()
        os.environ.update(saved_env)
    ok = all(checks.values())
    print(json.dumps(dict(test='k5_ssh_key_host', scope='unit', checks=checks, ok=ok, real_key_used=False)))
    return 0 if ok else 1


if __name__ == '__main__':
    sys.exit(main())
