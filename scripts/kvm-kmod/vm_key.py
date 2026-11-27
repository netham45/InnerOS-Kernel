"""Discover the workstation VM key without copying it into frozen run trees."""

import os
from pathlib import Path


def resolve_ssh_key(root, *, environ=None, home=None):
    environment = os.environ if environ is None else environ
    home = Path.home() if home is None else Path(home)
    root = Path(root).resolve()

    def required(value, origin, relative_to=None):
        path = Path(value).expanduser()
        if not path.is_absolute() and relative_to is not None:
            path = relative_to / path
        if not path.is_file():
            raise FileNotFoundError(f'{origin} selects a missing VM key: {path}')
        return path.resolve()

    configured = environment.get('KVM_KMOD_KEY')
    if configured:
        return required(configured, 'KVM_KMOD_KEY')
    configuration = Path(environment.get('XDG_CONFIG_HOME', str(home / '.config'))).expanduser() / 'kvm-kmod/key-path'
    if configuration.is_file():
        value = configuration.read_text().strip()
        if not value:
            raise ValueError(f'VM key path configuration is empty: {configuration}')
        return required(value, str(configuration), configuration.parent)

    candidates = [directory / 'vm/id_ed25519' for directory in (root, *root.parents)]
    candidates += [home / 'lkl-kernel/vm/id_ed25519', home / 'lkl-freebsd/vm/id_ed25519',
                   root.parent / 'lkl-freebsd/vm/id_ed25519']
    for candidate in candidates:
        if candidate.is_file():
            return candidate.resolve()
    raise FileNotFoundError('VM SSH key not found; tried ' + ', '.join(str(candidate) for candidate in candidates) + '; set KVM_KMOD_KEY or put its path in '
                            + str(configuration) + ' (the key itself is never copied or committed)')
