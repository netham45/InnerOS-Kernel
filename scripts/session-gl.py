#!/usr/bin/env python3
"""GPU gate for an actual SDDM Plasma seat0 login, on a disposable guest overlay.

Only read-only guest probes and temporary graphical clients run here. A seatless
SSH session, missing compositor, missing tool, failed probe, software-rendering
process, or unavailable D-Bus method is a failed gate, never an assumed pass.
Use the exact sealed blob's FreeBSD-side lklctl path for GPU counters.
"""
import argparse
import json
import re
import shlex
import subprocess
import time
from pathlib import Path
from tempfile import TemporaryFile

KEY = '/home/netham45/lkl-freebsd/vm/id_ed25519'
BASE = ['ssh', '-J', 'kvmhost', '-i', KEY, '-o', 'BatchMode=yes',
        '-o', 'IdentitiesOnly=yes', '-o', 'StrictHostKeyChecking=no',
        '-o', 'UserKnownHostsFile=/dev/null', '-o', 'ConnectTimeout=15']
MAPS = r'''for f in /proc/[0-9]*/maps; do
  [ -r "$f" ] || continue
  used=$(grep -Eo '/[^ ]*/(swrast_dri|kms_swrast_dri|zink_dri|lvp_icd[^ /]*|libvulkan_lvp[^ /]*|libLLVM[^ /]*)[^ /]*' "$f" 2>/dev/null | sort -u | tr '\n' ',')
  [ -n "$used" ] || continue
  p=${f%/maps}; p=${p##*/}
  comm=$(cat "/proc/$p/comm" 2>/dev/null || :)
  printf '%s %s %s\n' "$p" "$comm" "$used"
done'''

def virgl_renderer(text):
    """The guest GL renderer begins with virgl; the host Zink ICD may be llvmpipe."""
    for line in text.splitlines():
        key, sep, value = line.partition(':')
        if not sep:
            key, sep, value = line.partition('=')
        if sep and key.strip().lower() in ('opengl renderer string', 'gl_renderer'):
            if value.strip().lower().startswith('virgl'):
                return True
    return False


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument('--mode', choices=('x11', 'wayland'), required=True)
    ap.add_argument('--ctl', required=True, help='absolute FreeBSD VM path of lklctl')
    ap.add_argument('--output', type=Path, required=True)
    ap.add_argument('--clients', type=int, default=12, help='concurrent gears while testing live contexts')
    ap.add_argument('--slot', type=int, default=6)
    ap.add_argument('--cycles', type=int, default=2)
    ap.add_argument('--user', default='ubuntu')
    args = ap.parse_args()
    args.output.parent.mkdir(parents=True, exist_ok=True)
    if args.clients < 1 or args.clients > 48 or args.cycles < 1:
        ap.error('clients must be 1..48 and cycles must be positive')
    mgmt_port = 2300 + 10 * args.slot
    guest_port = mgmt_port + 2
    failed = False
    with args.output.open('x') as evidence:
        def row(step, command, port=guest_port, user=args.user, timeout=90, required=True):
            nonlocal failed
            try:
                p = subprocess.run([*BASE, '-p', str(port), user + '@127.0.0.1', command],
                                   text=True, capture_output=True, timeout=timeout)
                r = {'step': step, 'rc': p.returncode, 'stdout': p.stdout[-12000:],
                     'stderr': p.stderr[-3000:], 'timeout': False}
            except subprocess.TimeoutExpired as ex:
                r = {'step': step, 'rc': None, 'stdout': (ex.stdout or b'').decode(errors='replace')[-12000:],
                     'stderr': (ex.stderr or b'').decode(errors='replace')[-3000:], 'timeout': True}
            evidence.write(json.dumps(r) + '\n'); evidence.flush()
            if required and r['rc'] != 0:
                failed = True
            return r

        def gpu(step):
            return row(step, shlex.quote(args.ctl) + ' gpu stats', mgmt_port, 'root', 30)

        def maps(step):
            nonlocal failed
            r = row(step, 'sudo -n sh -c ' + shlex.quote(MAPS))
            for line in r['stdout'].splitlines():
                parts = line.split(None, 2)
                if len(parts) != 3:
                    failed = True
                    continue
                pid, comm, paths = parts
                if any(x in paths for x in ('swrast_dri', 'kms_swrast_dri')):
                    failed = True
                if not any(x in paths for x in ('lvp_icd', 'libvulkan_lvp')):
                    continue
                if comm not in ('vkcube', 'vkcube-wayland', 'vulkaninfo'):
                    failed = True
                    continue
                # The stock Vulkan loader dlopens *all* installed ICDs while
                # enumerating devices. A mapped libvulkan_lvp is not a lavapipe
                # VkDevice: the selected GPU, rasterizer threads, render-node
                # fd and anonymous memory distinguish actual software use.
                task = ('p=' + str(int(pid)) + '; test -d /proc/$p/task || exit 1; '
                        'for f in /proc/$p/task/*/comm; do '
                        'printf "thread "; cat "$f"; done; '
                        "grep -E '^(RssAnon|VmRSS|Threads):' /proc/$p/status; "
                        "readlink /proc/$p/fd/* 2>/dev/null | grep -F '/dev/dri/' || :")
                proof = row('vulkan-loader-' + step + '-' + pid,
                            'sudo -n sh -c ' + shlex.quote(task), timeout=25)
                names = re.findall(r'(?m)^thread (.+)$', proof['stdout'])
                anon = re.search(r'(?m)^RssAnon:\s+(\d+)\s+kB$', proof['stdout'])
                if (not names or any(name.startswith(('llvmpipe', 'lp-')) for name in names)
                        or anon is None or int(anon.group(1)) >= 128 * 1024
                        or '/dev/dri/renderD128' not in proof['stdout']):
                    failed = True
            return r

        gpu('gpu-baseline')
        session = row('login-session', 'id; loginctl list-sessions; '
                      'loginctl list-sessions --no-legend | while read -r s rest; do '
                      'loginctl show-session \"$s\" -p Name -p Seat -p Service -p Type -p State; done; '
                      'pgrep -a -u $(id -u) -x kwin_x11 || :; '
                      'pgrep -a -u $(id -u) -x kwin_wayland || :; '
                      'pgrep -a -u $(id -u) -x plasmashell || :')
        want = 'kwin_x11' if args.mode == 'x11' else 'kwin_wayland'
        if (want not in session['stdout'] or 'plasmashell' not in session['stdout']
                or 'Seat=seat0' not in session['stdout'] or 'Service=sddm' not in session['stdout']
                or 'Type=' + args.mode not in session['stdout']):
            evidence.write(json.dumps({'step': 'summary', 'mode': args.mode, 'failed': True,
                                       'reason': 'SDDM compositor or desktop session not running'}) + '\n')
            return 1
        env = 'XDG_RUNTIME_DIR=/run/user/$(id -u) DBUS_SESSION_BUS_ADDRESS=unix:path=/run/user/$(id -u)/bus DISPLAY= '
        if args.mode == 'x11':
            # Read the real Xauthority path and DISPLAY from the logged-in KWin process;
            # neither a copied cookie nor the SDDM greeter's credentials are accepted.
            e = row('session-environment', "p=$(pgrep -n -u $(id -u) -x kwin_x11); test -n \"$p\" && sudo -n cat /proc/$p/environ | tr '\\000' '\\n' | grep -E '^(DISPLAY|XAUTHORITY|DBUS_SESSION_BUS_ADDRESS)='", required=True)
            values = dict(line.split('=', 1) for line in e['stdout'].splitlines() if '=' in line)
            if not values.get('XAUTHORITY'):
                failed = True
            else:
                env += 'XAUTHORITY=' + shlex.quote(values['XAUTHORITY']) + ' '
                env = env.replace('DISPLAY= ', 'DISPLAY=' + shlex.quote(values.get('DISPLAY', ':0')) + ' ')
        else:
            # The Wayland server creates its socket; it does not inherit
            # WAYLAND_DISPLAY. The SDDM user client also carries the Xwayland
            # display and authentication cookie required by GLX probes.
            e = row('session-environment', "p=$(pgrep -n -u $(id -u) -x plasmashell); test -n \"$p\" && sudo -n cat /proc/$p/environ | tr '\\000' '\\n' | grep -E '^(WAYLAND_DISPLAY|DISPLAY|XAUTHORITY|XDG_RUNTIME_DIR|DBUS_SESSION_BUS_ADDRESS)='", required=True)
            values = dict(line.split('=', 1) for line in e['stdout'].splitlines() if '=' in line)
            if not all(values.get(name) for name in ('WAYLAND_DISPLAY', 'DISPLAY', 'XAUTHORITY')):
                failed = True
            else:
                env += 'WAYLAND_DISPLAY=' + shlex.quote(values['WAYLAND_DISPLAY']) + ' '
                env += 'XAUTHORITY=' + shlex.quote(values['XAUTHORITY']) + ' '
                env = env.replace('DISPLAY= ', 'DISPLAY=' + shlex.quote(values['DISPLAY']) + ' ')
        if failed:
            evidence.write(json.dumps({'step': 'summary', 'mode': args.mode, 'failed': True,
                                       'reason': 'Cannot read SDDM session display credentials'}) + '\n')
            return 1
        kwin = 'timeout 45 qdbus org.kde.KWin /KWin supportInformation'
        support = row('kwin-support', env + kwin)
        if not virgl_renderer(support['stdout']):
            evidence.write(json.dumps({'step': 'summary', 'mode': args.mode, 'failed': True,
                                       'reason': 'KWin has no virgl hardware renderer'}) + '\n')
            return 1
        row('krunner-start', env + 'nohup krunner >/tmp/wb-krunner.log 2>&1 </dev/null & '
            'sleep 5; pgrep -a -u $(id -u) -x krunner', timeout=35)
        for cycle in range(args.cycles):
            if cycle:
                if args.mode == 'x11':
                    row('kwin-restart-' + str(cycle),
                        env + 'nohup kwin_x11 --replace >/tmp/wb-kwin-replace.log 2>&1 </dev/null & '
                        'sleep 6; pgrep -a -u $(id -u) -x kwin_x11', timeout=40)
                row('plasmashell-restart-' + str(cycle),
                    env + 'sh -c ' + shlex.quote(
                        'timeout 15 kquitapp5 plasmashell; '
                        'nohup plasmashell --no-respawn >/tmp/wb-plasmashell.log 2>&1 </dev/null & '
                        'sleep 6; pgrep -a -u $(id -u) -x plasmashell'), timeout=45)
                maps('maps-restart-' + str(cycle))
            gpu('gpu-before-' + str(cycle))
            maps('maps-before-' + str(cycle))
            if failed:
                evidence.write(json.dumps({'step': 'summary', 'mode': args.mode, 'failed': True,
                                           'reason': 'Software renderer or restart failure before probes'}) + '\n')
                return 1
            for name, command, needle in (
                ('vulkaninfo', 'timeout 75 vulkaninfo --summary', 'Virtio-GPU Venus'),
                ('glxinfo', 'timeout 60 glxinfo -B', 'virgl'),
                ('eglinfo-gbm', 'timeout 60 eglinfo -B -p gbm', 'virgl'),
                ('es2-info', 'timeout 60 es2_info', 'virgl'),
                ('eglinfo-wsi', 'timeout 60 eglinfo -B -p x11' if args.mode == 'x11' else 'timeout 60 eglinfo -B -p wayland', 'virgl'),
                ('vkcube', 'timeout 90 vkcube --gpu_number 0 --c 30' if args.mode == 'x11' else 'timeout 90 vkcube-wayland --gpu_number 0 --c 30', 'Virtio-GPU Venus'),
            ):
                r = row(name + '-' + str(cycle), env + command, timeout=120)
                probe_failed = r['rc'] != 0 or needle.lower() not in (r['stdout'] + r['stderr']).lower()
                if name in ('glxinfo', 'es2-info') and not virgl_renderer(r['stdout']):
                    probe_failed = True
                if name == 'vulkaninfo':
                    gpu0 = r['stdout'].split('GPU0:', 1)
                    if len(gpu0) != 2 or 'Virtio-GPU Venus' not in gpu0[1].split('GPU1:', 1)[0]:
                        probe_failed = True
                if probe_failed:
                    evidence.write(json.dumps({'step': 'summary', 'mode': args.mode, 'failed': True,
                                               'reason': name + ' hardware probe failed'}) + '\n')
                    return 1
            if args.mode == 'wayland':
                row('xwayland-process-' + str(cycle),
                    'pgrep -a -u $(id -u) -x Xwayland')
            row('render-node-fds-' + str(cycle),
                'sudo -n lsof -nP /dev/dri/card0 /dev/dri/renderD128',
                timeout=35, required=False)
            # One guest SSH session launches the workload as the logged-in user.
            # Opening a separate ProxyJump connection per client exceeds the
            # VM host sshd's admission limit before it tests the GPU.
            script = ('clients=' + str(args.clients) + '\n'
                      'es2=' + shlex.quote('es2gears_x11' if args.mode == 'x11'
                                          else 'es2gears_wayland') + '\n'
                      'cube=' + shlex.quote('vkcube' if args.mode == 'x11'
                                            else 'vkcube-wayland') + '\n'
                      + r'''set -u
dir=$(mktemp -d /tmp/wb-session-gl.XXXXXX) || exit 1
trap 'rm -rf "$dir"' EXIT
n=0
while [ "$n" -lt "$clients" ]; do
  i=$n
  (
    if [ "$((i % 2))" -eq 0 ]; then
      timeout 40 glxgears -info
    else
      timeout 40 "$es2"
    fi
    printf '__WB_RC__ %s\n' "$?"
  ) >"$dir/gears.$i" 2>&1 &
  n=$((n + 1))
done
(
  sleep 12
  timeout 30 firefox --new-window about:support
  printf '__WB_RC__ %s\n' "$?"
) >"$dir/firefox" 2>&1 &
(
  sleep 12
  timeout 25 "$cube" --gpu_number 0 --c 100000
  printf '__WB_RC__ %s\n' "$?"
) >"$dir/vkcube" 2>&1 &
wait
printf '__WB_BEGIN__ firefox\n'
cat "$dir/firefox"
printf '__WB_BEGIN__ vkcube\n'
cat "$dir/vkcube"
n=0
while [ "$n" -lt "$clients" ]; do
  printf '__WB_BEGIN__ gears.%s\n' "$n"
  cat "$dir/gears.$n"
  n=$((n + 1))
done''')
            batch_log = TemporaryFile()
            batch = subprocess.Popen(
                [*BASE, '-p', str(guest_port), args.user + '@127.0.0.1',
                 env + 'sh -c ' + shlex.quote(script)],
                stdout=batch_log, stderr=subprocess.STDOUT)
            try:
                # Sample while all clients hold contexts; each timeout and the
                # guest shell's wait ensure none survives the evidence window.
                time.sleep(8)
                g = gpu('gpu-concurrent-' + str(cycle))
                if g['rc'] == 0:
                    stats = json.loads(g['stdout'])
                    if stats.get('ctx_live', 0) < args.clients // 2:
                        failed = True
                maps('maps-concurrent-' + str(cycle))
                time.sleep(10)
                browser = row('firefox-process-' + str(cycle),
                              'pgrep -a -u $(id -u) -x firefox', required=False)
                if browser['rc'] != 0:
                    failed = True
                maps('maps-browser-' + str(cycle))
                live = gpu('gpu-venus-concurrent-' + str(cycle))
                if g['rc'] == 0 and live['rc'] == 0:
                    before, after = json.loads(g['stdout']), json.loads(live['stdout'])
                    # New SHM imports require a real Venus swapchain presenting
                    # through Xorg; submit/fence growth and a live core context
                    # prove this is not only Vulkan loader ICD enumeration.
                    if (after['imports'] <= before['imports'] or
                            after['submits'] <= before['submits'] or
                            after['fences_submitted'] <= before['fences_submitted'] or
                            after['fences_completed'] <= before['fences_completed'] or
                            after['ctx_live'] < args.clients // 2):
                        failed = True
                first_fds = row('firefox-node-fds-' + str(cycle),
                    "sudo -n lsof -nP /dev/dri/card0 /dev/dri/renderD128 | "
                    "grep -Ei 'firefox|GPU Process|Web Content'", required=False)
                time.sleep(6)
                browser_fds = row('firefox-hardware-' + str(cycle),
                                  "sudo -n lsof -nP /dev/dri/card0 /dev/dri/renderD128 | "
                                  "grep -Ei 'firefox|GPU Process|Web Content'", required=False)
                if first_fds['rc'] != 0 and browser_fds['rc'] != 0:
                    failed = True
                row('processes-concurrent-' + str(cycle),
                    'ps -u $(id -u) -o pid,comm,args | grep -E "kwin|plasma|gears|vkcube|firefox"')
            finally:
                try:
                    batch_rc = batch.wait(timeout=80)
                except subprocess.TimeoutExpired:
                    batch.terminate()
                    batch_rc = batch.wait(timeout=10)
                batch_log.seek(0)
                text = batch_log.read().decode(errors='replace')
                batch_log.close()
                sections = {}
                section = None
                for line in text.splitlines(keepends=True):
                    if line.startswith('__WB_BEGIN__ '):
                        section = line.split(None, 1)[1].strip()
                        sections[section] = []
                    elif section is not None:
                        sections[section].append(line)
                def record_client(name):
                    nonlocal failed
                    output = ''.join(sections.get(name, []))
                    marker = [line for line in output.splitlines()
                              if line.startswith('__WB_RC__ ')]
                    rc = int(marker[-1].split()[-1]) if marker else None
                    step = ('gears-' + str(cycle) + '-' + name[6:]
                            if name.startswith('gears.') else name + '-' + str(cycle))
                    record = {'step': step, 'rc': rc, 'stdout': output[-6000:],
                              'batch_rc': batch_rc}
                    evidence.write(json.dumps(record) + '\n'); evidence.flush()
                    if rc not in (0, 124) or batch_rc != 0:
                        failed = True
                    if ('DRM_IOCTL_VIRTGPU_CONTEXT_INIT failed' in output or
                            'failed to create dri2 screen' in output or
                            'failed to create dri3 screen' in output):
                        failed = True
                    return output
                record_client('firefox')
                cube_output = record_client('vkcube')
                if 'Virtio-GPU Venus' not in cube_output:
                    failed = True
                for n in range(args.clients):
                    output = record_client('gears.' + str(n))
                    if n % 2 == 0 and not virgl_renderer(output):
                        failed = True
            support = row('kwin-after-' + str(cycle), env + kwin)
            if not virgl_renderer(support['stdout']):
                failed = True
            maps('maps-after-' + str(cycle))
            gpu('gpu-after-' + str(cycle))
        evidence.write(json.dumps({'step': 'summary', 'mode': args.mode, 'failed': failed,
                                   'timestamp': time.time()}) + '\n')
    return 1 if failed else 0


if __name__ == '__main__':
    raise SystemExit(main())
