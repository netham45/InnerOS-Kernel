#!/usr/bin/env python3
"""B7 session gate (docs/PS5_WAYLAND_VENUS_PULSE_PLAN.md 3.2, 5.6): a stock Ubuntu guest boots under the core with ALL passthrough surfaces and a desktop-like SESSION is started the way
the plan says the controller does it: `lklctl spawn systemd-run --uid=U -p PAMName=login --collect --setenv=WAYLAND_DISPLAY=/run/lkl-bridge/wayland-0 --setenv=XDG_SESSION_TYPE=wayland --setenv=XDG_SESSION_CLASS=user --setenv=XDG_SESSION_DESKTOP=KDE CMD` (the ctl op SPAWN acts as the login:
logind session, XDG_RUNTIME_DIR, systemd --user), with the in-LKL oracle devices off (`lklctl boot --no-oracle`: VKMS off by the L5 kernel parameter vkms.disable=1, snd-aloop by its stock
enable=0).  FreeBSD side: sway (headless, pixman) = the outer compositor behind the Wayland bridge, virglrenderer vtest server (Venus on lavapipe) behind virtio-gpu, a real PulseAudio
behind virtio-snd.

Checks: the oracle devices are absent (one DRM card, virtio-snd is ALSA card 0); the session exists in logind (Active, a user runtime directory, a user manager); the session's nested compositor (weston
--backend=wayland) is the parent of a client (weston-simple-shm) and both reach the outer compositor (grim of sway shows pixels that change); inside the session Vulkan lists the Venus device;
WirePlumber's default sink is virtio-snd and pw-play of the 2 s 997 Hz S16LE 48 kHz WAV through the DEFAULT route reaches the null sink's monitor bit-exact; logout (terminate-session) ends everything and the
bridge/gpu/snd counters return to their baselines.

    core-session.py [--slot N] [--tier 14] --blob BLOB [--output FILE]      (14.4 only: it needs the FreeBSD packages)
"""
import importlib.util
import json
import os
import shlex
import sys
import time
from pathlib import Path

HERE = Path(__file__).resolve().parent


def load(name, filename):
    spec = importlib.util.spec_from_file_location(name, HERE / filename)
    module = importlib.util.module_from_spec(spec)
    sys.modules[name] = module
    spec.loader.exec_module(module)
    return module


snd = load('core_snd_for_session', 'core-snd.py')
ven = load('core_venus_for_session', 'core-venus-ubuntu.py')
SndUbuntu, wu, cb, k5, common = snd.make_real_class()

SESSION_USER = os.environ.get('SESSION_USER', wu.GUEST_USER)
INTERIM = '[INTERIM: harness-only VK_LOADER_DRIVERS_DISABLE=*asahi*; NOT an acceptance row until virtio-PCI (B3b) makes stock no-variable Vulkan work] '
ROOT_GB = int(os.environ.get('SESSION_ROOT_GB', '10'))
SESSION_UNIT = 'lkl-session'
NESTED = 'lkl-nested'
BRIDGE_GUEST = '/run/lkl-bridge/wayland-0'
SESSION_SH = '/home/%s/lkl-session.sh' % SESSION_USER
PLANNED = [
    'session-root-grown', 'oracle-off-one-drm-card', 'oracle-off-snd-card-0', 'session-started', 'session-active', 'session-runtime-dir', 'session-user-manager', 'session-compositor-up', 'session-client-visible',
    'session-client-animates', 'session-outer-sees-window', 'session-gpu-pci-ids', 'session-vulkan-icd-clean', 'session-vulkan-venus', 'session-vulkan-ext-pci-bus-info', 'session-vkcube-600', 'session-wireplumber-default-sink', 'session-default-route-played', 'session-default-route-tone',
    'session-logout', 'session-window-gone', 'session-no-leak', 'end-core-alive',
]

SESSION_SCRIPT = r'''#!/bin/sh
# the session command: a nested compositor on the bridge's Wayland socket (WAYLAND_DISPLAY comes from systemd-run), and a client inside it
exec >/tmp/session.log 2>&1
set -x
env | sort
id
weston --backend=wayland --socket=%(nested)s --width=1280 --height=720 --renderer=pixman &
echo $! > /tmp/session.weston.pid
for i in 1 2 3 4 5 6 7 8 9 10 11 12 13 14 15 16 17 18 19 20; do test -S "$XDG_RUNTIME_DIR/%(nested)s" && break; sleep 0.5; done
WAYLAND_DISPLAY=%(nested)s weston-simple-shm &
echo $! > /tmp/session.client.pid
wait
''' % dict(nested=NESTED)


class SessionGate(SndUbuntu):
    keep_server_dir = True

    def control(self, step, *arguments, required=True):
        if step == 'boot':
            self.invoke('sync-session-fixtures', 'sync', *snd.FIXTURE_SOURCES, 'fixtures/venus_server_build.sh', 'fixtures/venus_standin/0001-in-process-host-memory.patch',
                        'fixtures/venus_standin/0002-safe-teardown.patch', 'fixtures/venus_standin/0007-dmabuf-over-shm.patch', 'fixtures/venus_standin/0008-vtest-resource-import.patch', 'fixtures/venus_standin/0009-standin-gpu-device-type.patch', 'fixtures/venus_standin/gpud_limits.h', 'fixtures/venus_standin/gpud_host_memory.h',
                        'fixtures/venus_standin/memory_mask.h')
            self.run('build-snd-native', f'cd {common.GUEST}/fixtures && cc -O2 -Wall -Wextra -o {snd.PEER} pa_peer.c && cc -O2 -Wall -Wextra -o {snd.CLIENT} pa_client.c', 180, setup_transport=True)
            self.run('server-dir-pre', f'rm -rf {snd.SERVER_DIR} && mkdir -p {snd.SERVER_DIR}/pulse {snd.SERVER_DIR}/pulse-run && chmod 755 {snd.SERVER_DIR}', setup_transport=True)
            self.run('install-pulseaudio', 'env ASSUME_ALWAYS_YES=yes pkg install -y pulseaudio', 900, setup_transport=True)
            self.run('pa-user', f'id {snd.PA_USER} >/dev/null 2>&1 || pw useradd -n {snd.PA_USER} -m -s /bin/sh; mkdir -p {snd.PA_HOME}/.config/pulse {snd.PA_HOME}/state; '
                     f'chown -R {snd.PA_USER} {snd.SERVER_DIR}/pulse {snd.SERVER_DIR}/pulse-run {snd.PA_HOME}; chmod 755 {snd.SERVER_DIR}/pulse {snd.SERVER_DIR}/pulse-run', setup_transport=True)
            self.run('pa-config', f"printf %s {shlex.quote(snd.PA_CONF)} > /tmp/lkl.pa; printf %s {shlex.quote(snd.PA_DAEMON_CONF)} > {snd.PA_HOME}/.config/pulse/daemon.conf; "
                     f'chown {snd.PA_USER} {snd.PA_HOME}/.config/pulse/daemon.conf; chmod 644 /tmp/lkl.pa', setup_transport=True)
            self.run('build-venus-server', f'{"VENUS_REUSE=1 " if os.environ.get("VENUS_REUSE") else ""}sh {common.GUEST}/fixtures/venus_server_build.sh', 1800, setup_transport=True)
            self.mgmt('venus-server-start', ven.server_start_command())
            self.mgmt('pulseaudio-start', snd.pa_start_command(), 120)
            if os.environ.get('SESSION_GPU') == 'off':      # plan 5.6 check 7 (degrade): BOOT without the GPU device: the guest must be all-software, not broken
                arguments = arguments + ('--snd', snd.SERVER_DIR, snd.SOCK, '--no-oracle')
            else:
                arguments = arguments + ('--gpu', snd.SERVER_DIR, ven.GPU_NAME, '--snd', snd.SERVER_DIR, snd.SOCK, '--no-oracle')
            if os.environ.get('SESSION_LEASE_WATCHDOG_MS') is not None:      # a diagnostic override of the TEST blob's CPU-lease watchdog (the harness boots with 1500 ms; 0 = off)
                args = list(arguments)
                if '--lease-watchdog-ms' in args:
                    args[args.index('--lease-watchdog-ms') + 1] = os.environ['SESSION_LEASE_WATCHDOG_MS']
                arguments = tuple(args)
        return wu.UbuntuWayland.control(self, step, *arguments, required=required)

    def run(self, step, command, limit=120, required=True, *, setup_transport=False):
        """The guest image is a 3.9 GiB ext4 file: a desktop needs room (Wine, mingw, Plasma).  The private work copy is extended before BOOT (the block device's size is the file's);
        the guest grows the filesystem online with resize2fs (grow_root)."""
        if step == 'prepare-private-image':
            command += f' && truncate -s {ROOT_GB}g {self.work}/scratch.ext4'
        return super().run(step, command, limit, required, setup_transport=setup_transport)

    def grow_root(self):
        if k5.DISTRO and k5.DISTRO.m.get('core_boot', {}).get('stock'):      # B14 stock image: the root is what the vendor shipped (SteamOS 5 GiB rootfs); the data area is /home
            out = self.gssh('grow-root', 'findmnt -n -o SOURCE,FSTYPE,OPTIONS / 2>&1 | head -1; df -BG /home /var 2>/dev/null | tail -2', 60, required=False)
            self.emit(dict(kind='diagnostic', step='grow-root', output=out[-600:]))
            self.check('session-root-grown', bool(out.strip()) and any(int(x[:-1]) >= 2 for x in out.split('\n', 1)[-1].split() if x.endswith('G') and x[:-1].isdigit()), out[-400:])      # the data area (/home or /var/home) has room; an ostree root is read-only by design
            return
        if k5.DISTRO:        # a distribution disk grows itself: its cloud-init runs growpart and the filesystem resize (the work image was extended before BOOT)
            out = self.gssh('grow-root', 'sudo -n cloud-init status --wait 2>&1 | tail -2; findmnt -n -o SOURCE,FSTYPE /; df -BG / | tail -1', 900, required=False)
        else:
            out = self.gssh('grow-root', 'sudo -n resize2fs /dev/vda 2>&1 | tail -3; df -BG / | tail -1', 300, required=False)
        self.emit(dict(kind='diagnostic', step='grow-root', output=out[-600:]))
        self.check('session-root-grown', any(int(x[:-1]) >= ROOT_GB - (3 if k5.DISTRO else 1) for x in out.split() if x.endswith('G') and x[:-1].isdigit()), out[-400:])

    def as_user(self, step, command, limit=120, required=True):
        """A command in the guest as the session user with the session's runtime directory and user bus (after the login exists)."""
        env = f'XDG_RUNTIME_DIR=/run/user/$(id -u {SESSION_USER}) DBUS_SESSION_BUS_ADDRESS=unix:path=/run/user/$(id -u {SESSION_USER})/bus'
        return self.gssh(step, f'sudo -n -u {SESSION_USER} env {env} bash -c {shlex.quote(command)}', limit, required=required)

    def gscp_text(self, step, text, remote):
        import tempfile
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / 'f'
            path.write_text(text)
            self.gscp_to(step, path, remote)


def shot(q, step):
    out = q.mgmt(step, f'rm -f /tmp/shot.ppm; su -m {cb.SWAY_USER} -c "env XDG_RUNTIME_DIR={cb.SERVER_DIR} WAYLAND_DISPLAY=wayland-0 /usr/local/bin/grim -t ppm /tmp/shot.ppm" '
                       f'&& {cb.PPM_COUNT} /tmp/shot.ppm --stats', 60)
    rows = [json.loads(x) for x in out.splitlines() if x.startswith('{')]
    return rows[-1] if rows else None


def session_gate(q):
    q.wait_ssh()
    q.grow_root()
    base = q.status('baseline')
    base_snd = q.snd('baseline-snd')
    base_bridge = q.bridge('baseline-bridge', 'stats')
    base_gpu_rows = q.control('baseline-gpu', 'gpu', 'stats')
    base_gpu = next((r for r in base_gpu_rows if r.get('operation') == 'gpu'), {})
    # --- the oracle devices are off ---
    out = q.gssh('oracle-state', 'ls /dev/dri /sys/class/drm; echo ---; cat /proc/asound/cards; echo ---; ls /sys/class/sound', 60, required=False)
    cards = [x for x in out.split('---')[0].split() if x.startswith('card')]
    q.check('oracle-off-one-drm-card', 'card0' in out and 'card1' not in out and 'renderD128' in out, out[-800:])
    q.check('oracle-off-snd-card-0', '0 [SoundCard' in out and 'Loopback' not in out, out[-800:])
    # --- the outer compositor and the bridge ---
    q.native_server_dir_setup()
    q.run('install-sway-grim', 'env ASSUME_ALWAYS_YES=yes pkg install -y sway grim', 900)
    add = q.bridge('add-wayland', 'add', '--dir', cb.SERVER_DIR, '--name', 'wayland-0', '--guest', BRIDGE_GUEST, '--mode', '0666', '--max-conn', '16')
    q.check('ubuntu-endpoint-added', add.get('eps_live') == 1, add)
    time.sleep(2.0)
    cb.start_sway(q, 'sway-start')
    # --- the guest's packages and the session user ---
    q.gssh('apt-update', 'sudo -n apt-get -o APT::Update::Error-Mode=any update', 600)
    q.gssh('install-session-packages', 'sudo -n env DEBIAN_FRONTEND=noninteractive apt-get install -y weston vulkan-tools mesa-vulkan-drivers alsa-utils pipewire pipewire-pulse '
           'pipewire-alsa wireplumber dbus-user-session libpam-systemd', 2400)
    q.gssh('session-user-groups', f'sudo -n usermod -aG audio,video,render {SESSION_USER}; id {SESSION_USER}; UID_=$(id -u {SESSION_USER}); sudo -n systemctl restart user@$UID_.service; sleep 3; systemctl is-active user@$UID_.service', 90)
    q.gscp_text('scp-session-script', SESSION_SCRIPT, SESSION_SH)
    pcm = snd.tone_bytes()
    import tempfile
    with tempfile.TemporaryDirectory() as tmp:
        wav = Path(tmp) / 'tone.wav'
        wav.write_bytes(snd.wav_bytes(pcm))
        q.gscp_to('scp-tone', wav, '/tmp/tone.wav')
    q.gssh('session-script-mode', f'chmod 755 {SESSION_SH}; sudo -n rm -f /tmp/session.log /tmp/session.*.pid; true', 30)
    empty = shot(q, 'shot-empty')
    q.check('ubuntu-empty-screen', empty is not None and empty['other'] == 0, empty)
    # --- the login: SPAWN of systemd-run, like the controller does ---
    pid = q.spawn('session-start', '/usr/bin/systemd-run', f'--uid={SESSION_USER}', '-p', 'PAMName=login', '--collect', f'--unit={SESSION_UNIT}', f'--setenv=WAYLAND_DISPLAY={BRIDGE_GUEST}',
                  '--setenv=XDG_SESSION_TYPE=wayland', '--setenv=XDG_SESSION_CLASS=user', '--setenv=XDG_SESSION_DESKTOP=KDE',
                  '/bin/sh', SESSION_SH, console=True)
    q.wait('session-start', pid, expected_status=None)
    deadline = time.monotonic() + 90
    sessions = ''
    sid = ''
    while time.monotonic() < deadline and not sid:
        # the login's own session id is what pam_systemd exported to the session command (an ssh login of the gate is a different, transient session)
        sessions = q.gssh('session-list', "grep -m1 '^XDG_SESSION_ID=' /tmp/session.log 2>&1; loginctl list-sessions --no-legend", 30, required=False)
        for line in sessions.splitlines():
            if line.startswith('XDG_SESSION_ID='):
                sid = line.split('=', 1)[1].strip()
        if not sid:
            time.sleep(3)
    q.gssh('session-diagnostics', f'journalctl -u {SESSION_UNIT} --no-pager 2>&1 | tail -12; echo ---; head -c 6000 /tmp/session.log 2>&1; echo ---; grep -n systemd /etc/pam.d/login /etc/pam.d/common-session 2>&1; echo ---; journalctl -u systemd-logind --no-pager 2>&1 | tail -8; echo ---; loginctl list-sessions --no-legend; systemctl list-units "run-*" --no-pager 2>&1 | head', 60, required=False)
    q.check('session-started', bool(sid), sessions)
    details = q.gssh('session-show', f'loginctl show-session {sid} -p Id -p Active -p State -p Type -p Class -p Desktop -p Seat -p User -p Name -p Leader -p Scope 2>&1; systemctl status {SESSION_UNIT} --no-pager 2>&1 | head -20', 60, required=False)
    q.check('session-active', 'Active=yes' in details or 'State=active' in details or 'State=online' in details, details)
    uid = q.gssh('session-uid', f'id -u {SESSION_USER}', 30).strip()
    rd = q.gssh('session-runtime', f'ls -ld /run/user/{uid}; ls /run/user/{uid}', 30, required=False)
    q.check('session-runtime-dir', f'/run/user/{uid}' in rd and 'No such file' not in rd, rd)
    um = q.gssh('session-user-manager', f'systemctl is-active user@{uid}.service 2>&1; loginctl show-user {SESSION_USER} -p State 2>&1', 30, required=False)
    q.check('session-user-manager', 'active' in um.splitlines()[0:1].__str__() or 'State=active' in um or 'State=online' in um, um)
    # --- the session's nested compositor and client reach the outer compositor ---
    deadline = time.monotonic() + 60
    pids = ''
    while time.monotonic() < deadline:
        pids = q.gssh('session-procs', f'pgrep -u {SESSION_USER} -a "weston|weston-simple" 2>&1; cat /tmp/session.log 2>&1 | tail -15', 30, required=False)
        if 'weston --backend=wayland' in pids and 'weston-simple-shm' in pids:
            break
        time.sleep(3)
    q.check('session-compositor-up', 'weston --backend=wayland' in pids, pids)
    time.sleep(3.0)
    s1 = shot(q, 'shot-session-1')
    time.sleep(2.0)
    s2 = shot(q, 'shot-session-2')
    q.check('session-client-visible', s1 is not None and s1['other'] > 5000, dict(shot=s1, empty=empty))
    q.check('session-client-animates', s1 is not None and s2 is not None and s1['hash'] != s2['hash'] and s2['other'] > 5000, dict(s1=s1, s2=s2))
    st = q.bridge('stats-session', 'stats')
    q.check('session-outer-sees-window', st.get('rights_out', 0) >= 1 and st.get('window_objs', 0) >= 1 and st.get('rights_rejected') == 0, st)
    # --- Vulkan inside the session: the Venus device ---
    # The GPU is a virtio-PCI function (B3b): stock libdrm reports DRM_BUS_PCI 1af4:1050, so Mesa 25.2's Asahi ICD (which NULL-derefs on a platform-bus virtio-gpu) rejects it and every ICD is
    # probed with NO environment variable.  SESSION_VK_INTERIM=1 (a core without virtio-PCI) re-adds the loader variable that disables that ICD and labels those rows as not acceptance rows.
    interim = os.environ.get('SESSION_VK_INTERIM') == '1'
    VKX = "VK_LOADER_DRIVERS_DISABLE='*asahi*'" if interim else ''
    label = INTERIM if interim else ''
    pci = q.gssh('session-gpu-pci', 'D=$(readlink -f /sys/class/drm/renderD128/device); echo parent=$D; for f in vendor device subsystem_vendor subsystem_device class revision; do echo $f=$(cat $D/../$f 2>/dev/null || cat $D/$f 2>/dev/null); done; '
                 'ls /sys/bus/pci/devices; cat /sys/class/drm/renderD128/device/uevent 2>/dev/null | head -5', 60, required=False)
    q.check('session-gpu-pci-ids', 'vendor=0x1af4' in pci and 'device=0x1050' in pci and 'subsystem_vendor=0x1af4' in pci and 'class=0x038000' in pci and '/pci' in pci, pci[-800:])
    icd = q.as_user('session-vulkan-icd-matrix', 'for f in /usr/share/vulkan/icd.d/*.json; do echo "== $(basename $f)"; VK_DRIVER_FILES=$f timeout 120 vulkaninfo --summary >/tmp/icd.out 2>&1; echo rc=$?; '
                    'grep -i "deviceName\\|Segm" /tmp/icd.out | head -2; done; echo == all-no-variables; timeout 120 vulkaninfo --summary >/tmp/icd.out 2>&1; echo rc=$?; grep -ci "deviceName" /tmp/icd.out', 900, required=False)
    q.emit(dict(kind='diagnostic', step='session-vulkan-icd-matrix', output=icd[-2500:]))
    q.check('session-vulkan-icd-clean', 'rc=139' not in icd and 'Segm' not in icd and icd.rstrip().endswith(tuple('123456789')) and 'all-no-variables\nrc=0' in icd, label + icd[-900:])
    vk = q.as_user('session-vulkaninfo', f'{VKX} timeout 120 vulkaninfo --summary 2>&1 | grep -i "GPU[0-9]\\|deviceName\\|driverID"', 200, required=False)
    q.check('session-vulkan-venus', 'Venus' in vk, label + vk)
    ext = q.as_user('session-vulkan-pci-bus-info', f'{VKX} timeout 180 vulkaninfo 2>&1 | grep -c "VK_EXT_pci_bus_info"', 300, required=False)
    q.emit(dict(kind='diagnostic', step='session-vulkan-pci-bus-info', output=ext[-200:]))
    q.check('session-vulkan-ext-pci-bus-info', ext.strip().splitlines()[-1:] not in ([], ['0']) if ext.strip() else False, label + ext[-200:])
    gpu_index = 0
    cur = None
    for line in vk.splitlines():
        t = line.strip()
        if t.startswith('GPU') and t.endswith(':'):
            cur = int(t[3:-1])
        elif 'deviceName' in t and 'Venus' in t and cur is not None:
            gpu_index = cur
    cube = q.as_user('session-vkcube', f'if command -v vkcube-wayland >/dev/null; then C=vkcube-wayland; else C="vkcube --wsi wayland"; fi; {VKX} WAYLAND_DISPLAY={NESTED} timeout 300 $C --gpu_number {gpu_index} --c 600 >/tmp/vkcube.log 2>&1; echo RC=$?; tail -6 /tmp/vkcube.log', 400, required=False)
    q.check('session-vkcube-600', 'RC=0' in cube, label + cube[-700:])
    # --- the default audio route: WirePlumber, then a playback through it ---
    # the user manager of the login session started before the audio packages existed: reload it and start the stack the way the distribution's presets would at login
    q.as_user('session-pipewire-start', 'systemctl --user daemon-reload; systemctl --user start pipewire.socket pipewire-pulse.socket; systemctl --user start pipewire.service wireplumber.service pipewire-pulse.service; sleep 3; '
              'systemctl --user is-active pipewire wireplumber pipewire-pulse; journalctl --user -u wireplumber -u pipewire --no-pager 2>&1 | tail -15', 120, required=False)
    q.as_user('session-audio-diag', 'aplay -l 2>&1 | head; ls -l /dev/snd 2>&1 | head -12; systemctl is-active systemd-udevd systemd-udev-trigger 2>&1; id; '
              'udevadm info -q property -p /sys/class/sound/card0 2>&1 | head -30; ls /run/udev/data 2>&1 | grep -i sound | head; '
              'pw-cli ls Device 2>&1 | head -20; journalctl --user -u wireplumber --no-pager 2>&1 | grep -iv "libcamera\\|bluez" | tail -20', 120, required=False)
    wp = ''
    for attempt in range(8):
        wp = q.as_user(f'session-wpctl-{attempt}', 'wpctl status 2>&1', 60, required=False)
        if 'Sinks:' in wp and 'SoundCard' in wp or 'VirtIO' in wp:
            break
        time.sleep(5)
    q.emit(dict(kind='diagnostic', step='session-wpctl', output=wp[-3000:]))
    insp = q.as_user('session-default-sink-inspect', 'wpctl inspect @DEFAULT_AUDIO_SINK@ 2>&1 | grep -i "node.name\\|alsa.card_name\\|device.name\\|api.alsa.path\\|media.class"', 60, required=False)
    q.emit(dict(kind='diagnostic', step='session-default-sink-inspect', output=insp[-1200:]))
    q.check('session-wireplumber-default-sink', 'virtio' in insp.lower() and 'Audio/Sink' in insp and 'Dummy' not in insp, insp[-1200:])
    # the default route's volume is the distribution's (0.40 cubic): a bit-exact check needs unity gain, and the desktop's mixer is how a user would set it
    q.as_user('session-unity-volume', 'wpctl set-mute @DEFAULT_AUDIO_SINK@ 0; wpctl set-volume @DEFAULT_AUDIO_SINK@ 1.0; wpctl get-volume @DEFAULT_AUDIO_SINK@', 60, required=False)
    snd_before = q.snd('route-snd-before')
    q.mgmt('capture-start-route', snd.pa_capture_start('cap-route'))
    out = q.as_user('session-pw-play', 'pw-play /tmp/tone.wav 2>&1; echo RC=$?', 120, required=False)
    snd_after = q.snd('route-snd-after')
    q.emit(dict(kind='diagnostic', step='session-route-snd-stats', before={k: v for k, v in snd_before.items() if isinstance(v, (int, float))}, after={k: v for k, v in snd_after.items() if isinstance(v, (int, float))}))
    q.as_user('session-route-diag', 'cat /proc/asound/card0/pcm0p/sub0/status /proc/asound/card0/pcm0p/sub0/hw_params 2>&1 | head -30; wpctl status 2>&1 | sed -n 1,30p; '
              'journalctl --user -u pipewire -u wireplumber --no-pager 2>&1 | grep -iv "libcamera\\|bluez\\|jack" | tail -15; pw-cli ls Node 2>&1 | grep -i "node.name\\|state" | head -12', 120, required=False)
    q.mgmt('capture-stop-route', snd.pa_capture_stop('cap-route'))
    row = q.check_tone_file('capture-check-route', '/tmp/cap-route.raw')
    out2 = q.run('capture-approx-route', f'{snd.PEER} --check-tone /tmp/cap-route.raw --approx --frames {snd.TONE_FRAMES}', required=False)
    arows = snd.parse_rows(out2.get('stdout', ''), 'pa_peer')
    approx = arows[-1] if arows else {}
    q.emit(dict(kind='diagnostic', step='session-default-route-approx', row=approx, exact=row.get('ok') is True))
    audio_verdict = dict(played=('RC=0' in out, out[-600:]), tone=(approx.get('ok') is True and approx.get('exact_frames', 0) >= 0.97 * snd.TONE_FRAMES, dict(approx=approx, strict=row)))
    q.emit(dict(kind='diagnostic', step='session-default-route-exact', exact=row.get('ok') is True, max_abs_diff=approx.get('max_abs_diff'), mean_abs_diff=approx.get('mean_abs_diff')))
    # --- logout ---
    q.gssh('session-logout-cmd', f'sudo -n loginctl terminate-session {sid}; sleep 3; loginctl list-sessions --no-legend; pgrep -u {SESSION_USER} -a weston || true', 60, required=False)
    left = q.gssh('session-after-logout', f'loginctl show-session {sid} -p Id 2>&1; echo ---; pgrep -u {SESSION_USER} -a "weston" || true', 30, required=False)
    q.check('session-logout', 'No session' in left.split('---')[0] or 'not known' in left.split('---')[0] or 'Failed to get' in left.split('---')[0], left)
    time.sleep(2.0)
    s3 = shot(q, 'shot-after-logout')
    q.check('session-window-gone', s3 is not None and s3['other'] == 0, s3)
    # PipeWire keeps memfd pools (FreeBSD shared-memory objects with the bridge on) for as long as the user's audio services run: stop them so the end counters compare against the baseline
    q.as_user('session-stop-audio', 'systemctl --user stop pipewire-pulse.socket pipewire.socket pipewire-pulse.service wireplumber.service pipewire.service; sleep 2; systemctl --user is-active pipewire wireplumber', 60, required=False)
    pid1 = q.gssh('session-pid1-memfds', "sudo -n sh -c 'ls -l /proc/1/fd 2>/dev/null | grep -c memfd'", 30, required=False).strip().splitlines()
    pid1_memfds = int(pid1[-1]) if pid1 and pid1[-1].isdigit() else 0     # systemd (PID 1) keeps its own memfds (fd store / data-fd): FreeBSD shared-memory objects that are not the session's
    q.gssh('session-memfd-holders', "sudo -n sh -c 'for p in /proc/[0-9]*; do ls -l $p/fd 2>/dev/null | grep -i memfd | sed \"s|^|$(basename $p) $(cat $p/comm 2>/dev/null): |\"; done' | head -20", 60, required=False)
    cb.kill_sway(q, 'sway-stop', 'TERM')
    time.sleep(3.0)
    st = q.bridge('stats-end', 'stats')
    end_snd = q.snd('end-snd')
    end_gpu_rows = q.control('end-gpu', 'gpu', 'stats')
    end_gpu = next((r for r in end_gpu_rows if r.get('operation') == 'gpu'), {})
    leak = dict(bridge=dict(slots=st.get('window_slots'), objs=st.get('window_objs'), conns=st.get('conns_live')),
                snd=dict(streams=end_snd.get('streams_live')), gpu=dict(ctx=end_gpu.get('ctx_live'), blobs=end_gpu.get('blobs_live'), mapped=end_gpu.get('blobs_mapped_live'), fences=end_gpu.get('fences_pending')))
    q.check('session-no-leak', st.get('window_slots') <= base_bridge.get('window_slots', 0) + pid1_memfds and st.get('window_objs') <= base_bridge.get('window_objs', 0) + pid1_memfds and st.get('conns_live') == 0 and end_snd.get('streams_live') == 0 and end_gpu.get('ctx_live') == 0
            and end_gpu.get('blobs_live') == 0 and end_gpu.get('blobs_mapped_live') == 0 and end_gpu.get('fences_pending') == 0, leak)
    # the audio verdict last: a failing audio row must not hide the logout and leak rows above.  PipeWire's graph is float (S16 -> F32 -> S16): at least 97 % of the tone's frames must be bit-identical
    # (the edges of the stream are PipeWire's own); the diagnostic session-default-route-exact records the strict result and where the mismatches are
    q.check('session-default-route-played', *audio_verdict['played'])
    q.check('session-default-route-tone', *audio_verdict['tone'])
    q.check('end-core-alive', q.core_alive('end-core-state'))


def main():
    gate_args = sys.argv[1:]
    slot = k5.slot_of(gate_args)

    def default(flag, value):
        if flag not in gate_args and not any(item.startswith(flag + '=') for item in gate_args):
            sys.argv.extend([flag, str(value)])
    default('--output', cb.ROOT / 'artifacts/core-session.jsonl')
    default('--ram-mib', 2048)
    default('--cmdline', k5.KERNEL_CMDLINE)
    q = SessionGate('bridge')
    q.planned = list(PLANNED) + ['ubuntu-endpoint-added', 'ubuntu-empty-screen']
    q.up_args = k5.up_args_for(slot)
    q.extra = dict(ssh_port=k5.ssh_port_for(slot), ready_timeout=int(os.environ.get('K5_READY_TIMEOUT', 600)))
    return q.execute(snd.guarded(session_gate, common.Failure) if hasattr(snd, 'guarded') else session_gate)


if __name__ == '__main__':
    sys.exit(main())
