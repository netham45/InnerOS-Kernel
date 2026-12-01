#!/usr/bin/env python3
"""Boot a disposable InnerOS-Images Bazzite disk in a prepared FreeBSD LKL slot.

Run under the kvmhost build lock. Stage the core blob, attach a disposable
overlay of the CI export to the FreeBSD slot, and build lklctl and
lkl_loader.ko with that blob's ABI bundle before invoking this gate.
The gate neither injects a probe into the disk nor boots Bazzite's native kernel.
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
        'mkdir|tmpfs|tmpfs|/newroot/run|mode=0755',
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
    boot_command = shlex.join(boot)
    update_probe = ''
    if args.verify_update_rollback:
        stage = shlex.quote('''set -eu
boot=
for arg in $(cat /proc/cmdline); do
  case "$arg" in ostree=*) boot=${arg#ostree=};; esac
done
test -n "$boot"
original=$(readlink -f "/sysroot$boot")
test -d "$original"
deployment=${original##*/}
checksum=${deployment%.*}
test "${#checksum}" -eq 64
printf '%s\\n' "$original" > /var/tmp/.inneros-ostree-original
printf '%s\\n' "$original" > /etc/.inneros-ostree-gate
ostree admin deploy --retain "$checksum"
printf 'STAGED_DEPLOYMENT old=%s checksum=%s\\n' "$original" "$checksum"''')
        updated = shlex.quote('''set -eu
test -s /run/ostree-booted
boot=
for arg in $(cat /proc/cmdline); do
  case "$arg" in ostree=*) boot=${arg#ostree=};; esac
done
test -n "$boot"
current=$(readlink -f "/sysroot$boot")
original=$(cat /var/tmp/.inneros-ostree-original)
test "$current" != "$original"
ostree admin status | grep -q '[*] '
printf 'UPDATED_BOOT original=%s current=%s\\n' "$original" "$current"
test "$(cat /etc/.inneros-ostree-gate)" = "$original"
printf 'ETC_MERGE_OK\\n'
printf 'updated\\n' > /etc/.inneros-ostree-gate
for attempt in $(seq 40); do
  if test -d /run/systemd/system && systemctl show --property=Version --value >/dev/null 2>&1; then
    break
  fi
  sleep 1
done
rpm-ostree status 2>&1
rpm-ostree rollback 2>&1
printf 'ROLLBACK_STAGED\\n' ''')
        rolled_back = shlex.quote('''set -eu
test -s /run/ostree-booted
boot=
for arg in $(cat /proc/cmdline); do
  case "$arg" in ostree=*) boot=${arg#ostree=};; esac
done
test -n "$boot"
current=$(readlink -f "/sysroot$boot")
original=$(cat /var/tmp/.inneros-ostree-original)
test "$current" = "$original"
ostree admin status | grep -q '[*] '
printf 'ROLLED_BACK_BOOT current=%s\\n' "$current"
test "$(cat /etc/.inneros-ostree-gate)" = "$original"
printf 'ETC_ROLLBACK_OK\\n'
for attempt in $(seq 40); do
  if test -d /run/systemd/system && systemctl show --property=Version --value >/dev/null 2>&1; then
    break
  fi
  sleep 1
done
rpm-ostree status 2>&1
rm -f /etc/.inneros-ostree-gate /var/tmp/.inneros-ostree-original''')
        update_probe = f'''run_step() {{
    printf 'PHASE %s\\n' "$1"
    step=$("$ctl" spawn --console /bin/sh -ec "$2")
    printf '%s\\n' "$step"
    step_pid=$(printf '%s\\n' "$step" | sed -n 's/.*"pid":\\([0-9][0-9]*\\),.*/\\1/p')
    test -n "$step_pid"
    step_wait=$("$ctl" wait "$step_pid")
    printf '%s\\n' "$step_wait"
    for iteration in 1 2 3 4 5 6 7 8; do
        console=$("$ctl" console read-out)
        printf '%s\\n' "$console"
        case "$console" in *'"out_len":0,'*) break;; esac
    done
    test "$step_wait" = "{{\\"operation\\":\\"wait\\",\\"pid\\":$step_pid,\\"linux_errno\\":0,\\"status\\":0}}"
}}
run_step STAGE {stage}
"$ctl" halt
"$ctl" reset
"$ctl" init
"$ctl" {boot_command}
run_step UPDATED {updated}
"$ctl" halt
"$ctl" reset
"$ctl" init
"$ctl" {boot_command}
run_step ROLLBACK {rolled_back}
'''
    probe = shlex.quote('''test "$(readlink /proc/1/exe)" = /usr/lib/systemd/systemd
. /etc/os-release
test "$ID" = bazzite
grep -q ' / / .* - overlay overlay ' /proc/self/mountinfo
grep -q ' /boot .* - ext4 ' /proc/self/mountinfo
test -d /boot/ostree
test -s /run/ostree-booted
ostree admin status
ostree admin status | grep -q '[*] '
printf 'OSTREE_BOOTED_OK\\n'
for attempt in $(seq 40); do
  if test -d /run/systemd/system && systemctl show --property=Version --value >/dev/null 2>&1; then
    break
  fi
  sleep 1
done
test -d /run/systemd/system
rpm-ostree status 2>&1''')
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
dd if=/dev/zero of="$swap" bs=1m count=256 status=none
kldload {shlex.quote(args.module)}
loaded=yes
"$ctl" init
"$ctl" {boot_command}
spawn=$("$ctl" spawn --console /bin/sh -ec {probe})
printf '%s\\n' "$spawn"
pid=$(printf '%s\\n' "$spawn" | sed -n 's/.*"pid":\\([0-9][0-9]*\\),.*/\\1/p')
test -n "$pid"
waited=$("$ctl" wait "$pid")
printf '%s\\n' "$waited"
for iteration in 1 2 3 4 5 6 7 8; do
    console=$("$ctl" console read-out)
    printf '%s\\n' "$console"
    case "$console" in *'"out_len":0,'*) break;; esac
done
test "$waited" = "{{\\"operation\\":\\"wait\\",\\"pid\\":$pid,\\"linux_errno\\":0,\\"status\\":0}}"
echo 'Bazzite systemd PID 1 on the composefs overlay with the installed ext4 /boot'
{service_probe}
{update_probe}
'''


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--slot', type=int, choices=range(1, 7), required=True)
    parser.add_argument('--host', default='kvmhost')
    parser.add_argument('--installation', type=Path, required=True, help='CI installation.json on the controller')
    parser.add_argument('--report', type=Path, help='CI report.json for an export after native first boot')
    parser.add_argument('--image', required=True, help='disposable Bazzite disk or block device path in the FreeBSD VM')
    parser.add_argument('--swap', default=f'{GUEST}/build/bazzite.swap', help='new swap backing file path in the FreeBSD VM')
    parser.add_argument('--ctl', default=f'{GUEST}/tools/lklctl/lklctl')
    parser.add_argument('--module', default=f'{GUEST}/kmod/lkl_loader/lkl_loader.ko')
    parser.add_argument('--ram-mib', type=int, default=5952)
    parser.add_argument('--service-states', action='store_true',
                        help='also sample eight Bazzite units and boot entries after 80 guest seconds')
    parser.add_argument('--service-delay', type=int, default=80,
                        help='seconds to wait before read-only unit and boot-entry sample')
    parser.add_argument('--verify-update-rollback', action='store_true',
                        help='deploy the booted commit again, reboot into it, stage rollback, and reboot into the original')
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
               '--timeout', '900' if args.verify_update_rollback else '210' if args.service_states else '120',
               '--', script]
    return subprocess.run(command, check=False).returncode


if __name__ == '__main__':
    sys.exit(main())
