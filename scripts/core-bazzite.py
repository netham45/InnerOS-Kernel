#!/usr/bin/env python3
"""Boot a disposable InnerOS-Images Bazzite disk in a prepared FreeBSD LKL slot.

Run under the kvmhost build lock. Stage the raw filesystem image and the core
blob in the slot, and build lklctl and lkl_loader.ko with that blob's ABI bundle
before invoking this gate. Use a disposable writable overlay of the CI export;
the gate neither injects a probe into the disk nor boots Bazzite's native kernel.
"""

import argparse
import json
from pathlib import Path, PurePosixPath
import re
import shlex
import subprocess
import sys

HARNESS = Path(__file__).with_name('kvm-kmod.py')
GUEST = '/home/builder/lkl-kernel'


def recipe(manifest):
    boot = manifest['boot']
    if manifest.get('profile') != 'bazzite' or boot.get('method') != 'ostree':
        raise ValueError('expected an InnerOS-Images Bazzite OSTree installation manifest')
    root, var = boot['root'], boot['var']
    match = re.fullmatch(r'/ostree/deploy/([a-zA-Z0-9._-]+)/deploy/[0-9a-f]{64}\.[0-9]+', root)
    ostree = [opt for opt in shlex.split(boot['options']) if opt.startswith('ostree=')]
    if (not match or var != f'/ostree/deploy/{match[1]}/var' or len(ostree) != 1 or
            not re.fullmatch(r'ostree=/ostree/boot\.[01]/[a-zA-Z0-9._-]+/[0-9a-f]{64}/[0-9]+', ostree[0])):
        raise ValueError('invalid Bazzite OSTree deployment paths or boot selection')
    return ostree[0], [
        f'mkdir,ro|/root{root}/.ostree.cfs|erofs|/cfsroot-lower|ro',
        'mkdir,ro|overlay|overlay|/newroot|lowerdir=/cfsroot-lower::/root/ostree/repo/objects,redirect_dir=on,metacopy=on',
        f'bind|/root{root}/etc||/newroot/etc|',
        f'bind|/root{var}||/newroot/var|',
        'bind|/root||/newroot/sysroot|',
        'bind|/root/boot||/newroot/boot|',
    ]


def guest_script(args, manifest):
    ostree, mounts = recipe(manifest)
    service_probe = ''
    if args.service_states:
        script = shlex.quote('''for unit in cardwired.service rpm-ostreed.service rpm-ostree-fix-shadow-mode.service bazzite-hardware-setup.service bootloader-update.service lm_sensors.service greenboot-healthcheck.service NetworkManager-wait-online.service; do
  printf 'SERVICE %s\\n' "$unit"
  systemctl show "$unit" --no-pager -p Id -p ActiveState -p SubState -p Result -p ExecMainStatus || :
  journalctl -b -u "$unit" -n 5 --no-pager -o short-monotonic || :
done
find /boot/loader.0/entries /boot/loader.1/entries -maxdepth 1 -type f -name '*.conf' -print 2>&1 || :
printf 'BOOT_METADATA\\n'
ls -ld /boot/loader /boot/loader.0 /boot/loader.1 /boot/loader/entries 2>&1 || :
for entry in /boot/loader.0/entries/*.conf /boot/loader.1/entries/*.conf; do
  test -f "$entry" || continue
  printf 'BLS_ENTRY %s\\n' "$entry"
  grep -E '^(title|version|options|linux|initrd) ' "$entry" || :
done
cat /proc/cmdline
printf 'OSTREE_MARKER\\n'
stat -Lc '%n dev=%D inode=%i size=%s' / /run/ostree-booted 2>&1 || :
od -An -tx1 -N128 /run/ostree-booted 2>&1 || :
for arg in $(cat /proc/cmdline); do
  case "$arg" in ostree=*) stat -Lc '%n dev=%D inode=%i' "/sysroot${arg#ostree=}" 2>&1 || :;; esac
done''')
        service_probe = f'''sleep {args.service_delay}
service=$("$ctl" spawn --console /usr/bin/timeout 45s /bin/sh -ec {script})
printf '%s\\n' "$service"
service_pid=$(printf '%s\\n' "$service" | sed -n 's/.*"pid":\\([0-9][0-9]*\\),.*/\\1/p')
test -n "$service_pid"
service_wait=$("$ctl" wait "$service_pid")
printf '%s\\n' "$service_wait"
test "$service_wait" = "{{\\"operation\\":\\"wait\\",\\"pid\\":$service_pid,\\"linux_errno\\":0,\\"status\\":0}}"
for iteration in 1 2 3 4 5 6 7 8; do
    console=$("$ctl" console read-out)
    printf '%s\\n' "$console"
    case "$console" in *'"out_len":0,'*) break;; esac
done
'''
    boot = ['boot', '--ram-mib', str(args.ram_mib), '--ncpus', str(args.ncpus),
            '--cmdline', f'loglevel=7 printk.devkmsg=on console=ttyLKL0 {ostree}',
            '--disk-rw', args.image, '--disk-grow', '--disk-rw', args.swap, '--disk-swap',
            '--mount-root', '--root-disk', '0', '--root-fstype', 'ext4', '--early-mounts',
            '--newroot', '/newroot', '--init', '/sbin/init', '--init-env', 'SYSTEMD_LOG_TARGET=kmsg']
    for mount in mounts:
        boot += ['--xmount', mount]
    probe = shlex.quote('''test "$(readlink /proc/1/exe)" = /usr/lib/systemd/systemd
. /etc/os-release
test "$ID" = bazzite
grep -q ' / / .* - overlay overlay ' /proc/self/mountinfo
grep -q ' /boot .* - ext4 ' /proc/self/mountinfo
test -d /boot/ostree''')
    return f'''set -eu
ctl={shlex.quote(args.ctl)}
swap={shlex.quote(args.swap)}
# The gate owns this new scratch disk, not the staged root or an existing swap.
mkdir -p "$(dirname "$swap")"
(umask 077; set -C; : > "$swap")
cleanup() {{
    rc=$?
    trap - EXIT
    if [ "$loaded" = yes ]; then
        "$ctl" state || :
        "$ctl" logs || rc=1
        "$ctl" halt || rc=1
        "$ctl" reset || rc=1
        kldunload lkl_loader || rc=1
    fi
    rm -f "$swap"
    exit "$rc"
}}
loaded=no
trap cleanup EXIT
truncate -s 8g "$swap"
kldload {shlex.quote(args.module)}
loaded=yes
"$ctl" init
"$ctl" {shlex.join(boot)}
spawn=$("$ctl" spawn /bin/sh -ec {probe})
printf '%s\\n' "$spawn"
pid=$(printf '%s\\n' "$spawn" | sed -n 's/.*"pid":\\([0-9][0-9]*\\),.*/\\1/p')
test -n "$pid"
waited=$("$ctl" wait "$pid")
printf '%s\\n' "$waited"
test "$waited" = "{{\\"operation\\":\\"wait\\",\\"pid\\":$pid,\\"linux_errno\\":0,\\"status\\":0}}"
echo 'Bazzite systemd PID 1 on the composefs overlay with the installed ext4 /boot'
{service_probe}
'''


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--slot', type=int, choices=range(1, 7), required=True)
    parser.add_argument('--host', default='kvmhost')
    parser.add_argument('--installation', type=Path, required=True, help='CI installation.json on the controller')
    parser.add_argument('--report', type=Path, help='CI report.json for an export after native first boot')
    parser.add_argument('--image', required=True, help='disposable raw Bazzite ext4 image path in the FreeBSD VM')
    parser.add_argument('--swap', default=f'{GUEST}/build/bazzite.swap', help='new swap backing file path in the FreeBSD VM')
    parser.add_argument('--ctl', default=f'{GUEST}/tools/lklctl/lklctl')
    parser.add_argument('--module', default=f'{GUEST}/kmod/lkl_loader/lkl_loader.ko')
    parser.add_argument('--ram-mib', type=int, default=5952)
    parser.add_argument('--service-states', action='store_true',
                        help='also sample eight Bazzite units and boot entries after 80 guest seconds')
    parser.add_argument('--service-delay', type=int, default=80,
                        help='seconds to wait before read-only unit and boot-entry sample')
    parser.add_argument('--ncpus', type=int, default=8)
    args = parser.parse_args()
    if not PurePosixPath(args.image).is_absolute() or not PurePosixPath(args.swap).is_absolute():
        parser.error('--image and --swap are absolute paths in the FreeBSD VM')
    try:
        manifest = json.loads(args.installation.read_text())
        if args.report:
            report = json.loads(args.report.read_text())
            last = report['boot_attempts'][-1]
            if report.get('status') != 'passed' or last.get('outcome') != 'passed':
                raise ValueError('CI report does not identify a successfully booted export')
            manifest['boot'] = {**manifest['boot'], **last['selection']}
        script = guest_script(args, manifest)
    except (OSError, KeyError, ValueError) as error:
        parser.error(str(error))
    command = [sys.executable, str(HARNESS), 'run', '--slot', str(args.slot), '--host', args.host,
               '--timeout', '210' if args.service_states else '120', '--', script]
    return subprocess.run(command, check=False).returncode


if __name__ == '__main__':
    sys.exit(main())
