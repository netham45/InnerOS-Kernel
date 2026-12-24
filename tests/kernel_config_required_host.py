#!/usr/bin/env python3
"""Host check that the shipped guests' kernel options cannot silently disappear again.

The in-kernel build layers only config/lkl-systemd.config over the upstream arch/lkl defconfig, so an option missing from the fragment is simply
off (squashfs LZO / LZ4 / ZSTD, EROFS, BPF, KEYS, AUDIT, ... were lost that way when the old runtime's full config was not carried over).  Checks:
  1. required booleans and explicit values are present in the fragment;
  2. core/build/kernel.py:missing_required() enforces those effective values;
  3. removing any required value or changing the active LSM list is rejected.
With --effective PATH the given built .config is also checked (informational for older builds: exit status reflects it).
"""
import importlib.util, json, re, sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / 'core/build'))          # kernel.py imports its sibling kernel_cache
spec = importlib.util.spec_from_file_location('lkl_kernel_build', ROOT / 'core/build/kernel.py')
kernel = importlib.util.module_from_spec(spec)
spec.loader.exec_module(kernel)


def fragment_missing(fragment, required):
    have = dict(re.findall(r'^(CONFIG_\w+)=(.*)$', fragment, re.M))
    have.update((name, 'n') for name in
                re.findall(r'^# (CONFIG_\w+) is not set$', fragment, re.M))
    return [name for name, value in required.items() if have.get(name) != value]


def main():
    required_text = (ROOT / 'config/required-kernel-options.txt').read_text()
    required = kernel.required_values(required_text)
    fragment = (ROOT / 'config/lkl-systemd.config').read_text()
    failures = []
    gone = fragment_missing(fragment, required)
    if gone:
        failures.append(f'fragment lacks required options: {gone}')
    for must in ('CONFIG_SQUASHFS_LZO', 'CONFIG_SQUASHFS_LZ4', 'CONFIG_SQUASHFS_ZSTD', 'CONFIG_SQUASHFS_XZ', 'CONFIG_BPF_SYSCALL', 'CONFIG_KEYS', 'CONFIG_COREDUMP', 'CONFIG_ELF_CORE',
                 'CONFIG_SECURITY_APPARMOR', 'CONFIG_SECURITY_YAMA', 'CONFIG_SECURITY_SAFESETID', 'CONFIG_SECURITY_LANDLOCK',
                 'CONFIG_FANOTIFY_ACCESS_PERMISSIONS', 'CONFIG_ANON_VMA_NAME', 'CONFIG_PROC_EVENTS', 'CONFIG_CONFIGFS_FS', 'CONFIG_NETCONSOLE_DYNAMIC'):
        if must not in required:
            failures.append(f'{must} is not pinned in config/required-kernel-options.txt')
    effective = '\n'.join(f'{name}={value}' for name, value in required.items())
    if kernel.missing_required(effective, required_text):
        failures.append('missing_required reports options that are present')
    for option, value in required.items():
        assignment = f'{option}={value}'
        # a pinned-off option is lost by being switched on; the fragment spells it either way
        other = f'{option}=y' if value == 'n' else f'# {option} is not set'
        without = fragment.replace(assignment, other).replace(f'# {option} is not set\n', other + '\n')
        if fragment_missing(without, required) != [option]:
            failures.append(f'mutant: fragment without {option} went unnoticed')
        without = effective.replace(assignment, other)
        if kernel.missing_required(without, required_text) != [option]:
            failures.append(f'mutant: effective config without {option} went unnoticed')
    lsm = '"landlock,lockdown,yama,integrity,apparmor"'
    if required.get('CONFIG_LSM') != lsm:
        failures.append('the active LSM order is not pinned to the Ubuntu default')
    for text in (fragment, effective):
        changed = text.replace(f'CONFIG_LSM={lsm}', 'CONFIG_LSM="capability"')
        if kernel.missing_required(changed, required_text) != ['CONFIG_LSM']:
            failures.append('mutant: replacing the active LSM list went unnoticed')
    mixed_policy = 'CONFIG_ON\nCONFIG_OFF=n\nCONFIG_HZ=1000\nCONFIG_LSM="landlock,yama"\n'
    mixed_config = 'CONFIG_ON=y\n# CONFIG_OFF is not set\nCONFIG_HZ=1000\nCONFIG_LSM="landlock,yama"\n'
    if kernel.missing_required(mixed_config, mixed_policy):
        failures.append('literal integer/string/disabled policy does not accept matching values')
    for before, after, name in (
            ('CONFIG_ON=y', '# CONFIG_ON is not set', 'CONFIG_ON'),
            ('# CONFIG_OFF is not set', 'CONFIG_OFF=y', 'CONFIG_OFF'),
            ('CONFIG_HZ=1000', 'CONFIG_HZ=100', 'CONFIG_HZ'),
            ('CONFIG_LSM="landlock,yama"', 'CONFIG_LSM="yama"', 'CONFIG_LSM')):
        if kernel.missing_required(mixed_config.replace(before, after), mixed_policy) != [name]:
            failures.append(f'mutant: literal policy change for {name} went unnoticed')
    if '--effective' in sys.argv:
        path = Path(sys.argv[sys.argv.index('--effective') + 1])
        lacking = kernel.missing_required(path.read_text(), required_text)
        if lacking:
            failures.append(f'{path}: effective config lacks {lacking}')
    print(json.dumps({'test': 'kernel_config_required_host', 'required': len(required), 'failures': len(failures), 'detail': failures}))
    return 1 if failures else 0


if __name__ == '__main__':
    sys.exit(main())
