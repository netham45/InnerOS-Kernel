#!/usr/bin/env python3
"""Stock WoW64 Wine on the stock Ubuntu guest (booted like core-k5.py network-package): the transition cost with and without lkl_wine_patch=1.

    core-segemu-wine.py --slot N --tier 14|11 --blob BLOB [--wine-patch] [--fastcall] [--output F]

Wine is the unmodified upstream WoW64 build Wine 11.0 amd64-wow64 of Kron4ek/Wine-Builds (sha256 pinned, the same tarball fixtures/wineapps/wine-venus-guest.sh
uses; a pure WoW64 build: 32-bit Windows programs run as 64-bit Linux processes through wow64cpu, the code docs/KERNEL_LKL_SEGMENT_ABI.md section 14 is about).
Its ntdll.so and wow64cpu.dll carry exactly the kernel's templates (3 FS sites, 2 CS sites).  A 32-bit test program (fixtures/wineapps/wine32_syscalls.c,
built in the guest with the distribution's i686 mingw) times NT syscalls from 32-bit code; Wine's own prefix creation (wineboot --init) is timed too.  Every step
is bracketed by SNAPSHOT core / ext-user: emulated #GPs (vec_segemu_done), the patch counters, arch_prctl fast hits.  Rows: kind 'segemu-wine'.
"""
import base64
import importlib.util
import json
import os
import re
import shlex
import sys
import time
from pathlib import Path

HERE = Path(__file__).resolve().parent
ROOT = HERE.parent


def load(name, filename):
    spec = importlib.util.spec_from_file_location(name, HERE / filename)
    module = importlib.util.module_from_spec(spec)
    sys.modules[name] = module
    spec.loader.exec_module(module)
    return module


wu = load('core_wayland_ubuntu_for_segemu', 'core-wayland-ubuntu.py')
k5, common = wu.k5, wu.common

WINE_PATCH = '--wine-patch' in sys.argv
FASTCALL = '--fastcall' in sys.argv
for flag in ('--wine-patch', '--fastcall'):
    while flag in sys.argv:
        sys.argv.remove(flag)
if FASTCALL:
    os.environ['K2_BOOT_EXTRA'] = (os.environ.get('K2_BOOT_EXTRA', '') + ' --fastcall').strip()
ROOT_GB = 10
WINE_URL = 'https://github.com/Kron4ek/Wine-Builds/releases/download/11.0/wine-11.0-amd64-wow64.tar.xz'
WINE_SHA = '39574efa1132c3ca0d5c77dd2eddbe4a49cca0d6cc2c290ff4924493a1c40314'
WINE = '/opt/wine-11.0-amd64-wow64/bin/wine'
SRC = ROOT / 'fixtures/wineapps/wine32_syscalls.c'
CALLS = int(os.environ.get('SEGEMU_WINE_CALLS', '100000'))
CORE_FIELDS = ('vec_segemu_done', 'vec_exceptions', 'vec_syscalls', 'fast_setfs_hits', 'fast_setfs_refused')
EXT_FIELDS = ('wine_patch_enabled', 'wine_patch_fs', 'wine_patch_cs', 'wine_patch_declined', 'wine_patch_failed', 'wine_tls_reserved')


class WineGate(wu.UbuntuWayland):
    def run(self, step, command, limit=120, required=True, *, setup_transport=False):
        if step == 'prepare-private-image':          # room for Wine: the work copy grows before BOOT, the guest grows the filesystem online
            command += f' && truncate -s {ROOT_GB}g {self.work}/scratch.ext4'
        return super().run(step, command, limit, required, setup_transport=setup_transport)

    def control(self, step, *arguments, required=True):
        if arguments[:1] == ('boot',):
            arguments += tuple(os.environ.get('K2_BOOT_EXTRA', '').split())
        return super().control(step, *arguments, required=required)

    def counters(self, step):
        core = self.snapshot(step + '-core', 'core')
        ext = self.snapshot(step + '-ext-user', 'ext-user')
        out = {name: core[name] for name in CORE_FIELDS if isinstance(core.get(name), int)}
        out.update({name: ext[name] for name in EXT_FIELDS if isinstance(ext.get(name), int)})
        return out


def measured(q, label, command, limit):
    before = q.counters('wine-' + label + '-before')
    started = time.monotonic()
    out = q.gssh('wine-' + label, command, limit, required=False)
    seconds = time.monotonic() - started
    after = q.counters('wine-' + label + '-after')
    delta = {k: after[k] - before[k] for k in after if k in before and k != 'wine_patch_enabled'}
    row = dict(kind='segemu-wine', step='wine-' + label, label=label, wine_patch=WINE_PATCH, fastcall=FASTCALL, seconds=seconds, counters_delta=delta,
               counters_after=after, output=out[-3000:])
    m = re.findall(r'WINE32_SYSCALLS (\w+) calls=(\d+) us_per_call=([0-9.]+)', out)
    if m:
        row['us_per_call'] = {name: float(us) for name, _, us in m}
    q.emit(row)
    return out, delta, after


def gate(q):
    q.wait_ssh()
    out = q.gssh('grow-root', 'sudo -n resize2fs /dev/vda 2>&1 | tail -2; df -BG / | tail -1', 300, required=False)
    q.check('segemu-wine-root-grown', any(int(x[:-1]) >= ROOT_GB - 1 for x in out.split() if x.endswith('G') and x[:-1].isdigit()), out[-400:])
    q.gssh('apt-update', 'sudo -n apt-get -o APT::Update::Error-Mode=any update', 900)
    q.gssh('apt-install', 'sudo -n env DEBIAN_FRONTEND=noninteractive apt-get install -y gcc-mingw-w64-i686 xz-utils xvfb xauth', 3600)
    q.gssh('wine-fetch', f'cd /tmp && (test -s w.tar.xz || curl -fsSL -o w.tar.xz {WINE_URL}) && test "$(sha256sum w.tar.xz | cut -c1-64)" = {WINE_SHA} '
                         f'&& sudo tar -xf w.tar.xz -C /opt && {WINE} --version', 1800)
    q.gssh('wine32-syscalls-src', f'echo {base64.b64encode(SRC.read_bytes()).decode()} | base64 -d > /tmp/wine32_syscalls.c', 60)
    q.gssh('wine32-syscalls-build', 'cd /tmp && i686-w64-mingw32-gcc -O2 -o wine32_syscalls.exe wine32_syscalls.c && file wine32_syscalls.exe', 300)
    env = 'WINEDEBUG=-all WINEPREFIX=$HOME/.wine-segemu'
    out, d_boot, after = measured(q, 'wineboot', f'rm -rf $HOME/.wine-segemu; {env} timeout 1800 xvfb-run -a {WINE} wineboot --init >/tmp/wineboot.log 2>&1; echo rc=$?; '
                                                 f'{env} /opt/wine-11.0-amd64-wow64/bin/wineserver -w; ls $HOME/.wine-segemu/drive_c/windows/syswow64 | wc -l', 2000)
    q.gate('segemu-wine-prefix-created', lambda: q.check('segemu-wine-prefix-created', 'rc=0' in out, out[-600:]))
    out, d_run, after = measured(q, 'syscalls', f'cd /tmp && {env} timeout 1800 {WINE} wine32_syscalls.exe {CALLS} 2>&1; echo rc=$?; {env} /opt/wine-11.0-amd64-wow64/bin/wineserver -w', 2000)
    q.gate('segemu-wine-32bit-runs', lambda: q.check('segemu-wine-32bit-runs', 'rc=0' in out and 'WINE32_SYSCALLS_DONE' in out, out[-800:]))
    if WINE_PATCH and 'wine_patch_fs' in after:
        q.gate('segemu-wine-patched-sites', lambda: q.check('segemu-wine-patched-sites', after['wine_patch_cs'] >= 1 and after['wine_patch_fs'] >= 1 and after['wine_patch_failed'] == 0, after))
        # the 32-bit program's syscalls (4 x CALLS NT syscalls, about two transitions each unpatched) must not each pay an emulated #GP any more
        q.gate('segemu-wine-syscalls-not-emulated', lambda: q.check('segemu-wine-syscalls-not-emulated', d_run['vec_segemu_done'] < CALLS // 10, d_run))
    else:
        q.gate('segemu-wine-syscalls-emulated', lambda: q.check('segemu-wine-syscalls-emulated', d_run['vec_segemu_done'] >= 2 * CALLS, d_run))


def main():
    args = sys.argv[1:]
    slot = k5.slot_of(args)

    def default(flag, value):
        if flag not in args and not any(item.startswith(flag + '=') for item in args):
            sys.argv.extend([flag, str(value)])
    default('--output', ROOT / 'artifacts/core-segemu-wine.jsonl')
    default('--ram-mib', 2048)
    default('--cmdline', k5.KERNEL_CMDLINE + ('' if WINE_PATCH else ' lkl_wine_patch=0'))
    q = WineGate('segemu-wine')
    q.planned = ['segemu-wine-root-grown', 'segemu-wine-prefix-created', 'segemu-wine-32bit-runs'] + \
        (['segemu-wine-patched-sites', 'segemu-wine-syscalls-not-emulated'] if WINE_PATCH else ['segemu-wine-syscalls-emulated'])
    q.up_args = k5.up_args_for(slot)
    q.extra = dict(ssh_port=k5.ssh_port_for(slot), ready_timeout=int(os.environ.get('K5_READY_TIMEOUT', 900)))
    return q.execute(gate)


if __name__ == '__main__':
    sys.exit(main())
