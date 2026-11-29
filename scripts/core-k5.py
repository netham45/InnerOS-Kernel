#!/usr/bin/env python3
"""Plan K5 native gates on the in-kernel core: the existing acceptance gates rerun through lklctl on a slot VM.

    core-k5.py tty-pty            make probe-tty-pty-abi              -> fixtures/tty_pty_abi.S
    core-k5.py socket             independent socket gate (IMPLEMENTATION_PLAN.md 3)  -> fixtures/socket_abi.S
    core-k5.py rfb                scripts/probe-lkl-drm-rfb.sh with LKL_RFB_RUNTIME_COMMAND = `lklctl rfb` on the slot VM (FRAME_READ
                                  presenter + fixtures/desktop_guest.c), client on the workstation through an ssh tunnel
    core-k5.py network-package    scripts/probe-ubuntu-network-package.sh against a stock-PID-1 Ubuntu on the core

The gates keep their assertions.  Only the way the guest is booted and observed changes (old: build/lkl-service supervisor +
translated runner on a host process; new: lklctl boot --mount-root / spawn --console / --forward on the loaded core):

  tty-pty, socket   the same static Linux fixtures, SPAWNed and WAITed.  Old pass condition: the fixture's root exit status 0 and
                    exact lifecycle counts (tty: 2 forks, 2 exits, 2 reaps, 0 execs; socket: 1/1/1/0) plus resource reclaim ==
                    reaps.  The counts now come from SNAPSHOT core deltas around the fixture (proc_forks, proc_execs,
                    proc_exits/proc_reaped include the SPAWNed root: children + 1), reclaim = proc_handles_released.  The signal
                    counts (tty: 6 handler deliveries/returns) are asserted by the fixture itself (the handler counters in
                    tty_pty_abi.S are compared before it exits); the core has no host-visible frame-build counter, see the report.
                    Environment the old gate's host driver created is made by fixtures/k5_setup.c (devpts + ptmx nodes; lo up).
  network-package   the unchanged shell script, run from the workstation through `ssh -J kvmhost -p PORT`, against the guest's
                    sshd reached by the slot VM's `up --forward PORT:2223` hostfwd and lklctl `--forward tcp:2223:22`.  The
                    stock image, NoCloud seed and key are the staged K6 inputs.

Nothing here runs on a PS5; every run is on a kvmhost slot VM.  Ledger: artifacts/core-k5-<gate>.jsonl (or --output).
"""
import importlib.util
import base64
import json
import os
from pathlib import Path
import shlex
import subprocess
import sys
import time
import tempfile

ROOT = Path(__file__).resolve().parents[1]
_spec = importlib.util.spec_from_file_location('core_k2', Path(__file__).with_name('core-k2.py'))
common = importlib.util.module_from_spec(_spec)
sys.modules[_spec.name] = common
_spec.loader.exec_module(common)

CONSOLE = os.environ.get('K5_NO_CONSOLE') != '1'   # SPAWN --console is the plan's path; K5_NO_CONSOLE=1 only to isolate a console fault
GATES = ('tty-pty', 'socket', 'network-package', 'rfb')
FIXTURES = {'tty-pty': ('tty_pty_abi-linux', 'tty', 2), 'socket': ('socket_abi-linux', 'socket', 1)}
SEED_GUEST = '/home/builder/lkl-inputs/cidata.img'


def ssh_key():
    """The workstation VM key (signs the staged cidata.img; kvm-kmod README), through vm_key's one candidate list: KVM_KMOD_KEY, the key-path configuration, vm/ of the tree and its
    parents, ~/lkl-kernel/vm, ~/lkl-freebsd/vm.  A tree under build/ has no sibling lkl-freebsd, and the old ROOT.parent path ended in 114 silent publickey retries: now it fails at once
    with `ssh key not found: <every path tried>`."""
    sys.path.insert(0, str(Path(__file__).resolve().parent / 'kvm-kmod'))
    from vm_key import resolve_ssh_key
    try:
        return resolve_ssh_key(ROOT)
    except (FileNotFoundError, ValueError) as error:
        raise SystemExit(f'ssh key not found: {error}')


GUEST_SSH_FORWARD = 2223
KERNEL_CMDLINE = 'loglevel=7 ds=nocloud;s=file:///var/lib/cloud/seed/nocloud/'
# K5_DISTRO=NAME: a stock distribution disk (GPT root, scripts/distro/guest_image.py) instead of the staged Ubuntu ext4 image
_distro_spec = importlib.util.spec_from_file_location('distro_guest_image', Path(__file__).with_name('distro') / 'guest_image.py')
_distro_module = importlib.util.module_from_spec(_distro_spec)
_distro_spec.loader.exec_module(_distro_module)
DISTRO = _distro_module.from_env()
if DISTRO:
    KERNEL_CMDLINE = DISTRO.cmdline
INIT_ENV = ('PATH=/usr/sbin:/usr/bin:/sbin:/bin', 'SYSTEMD_LOG_LEVEL=info', 'SYSTEMD_LOG_TARGET=kmsg')

def capture_fixture_crash(q, console):
    """Copy the private writable fixture disk and extract Linux cores before it is deleted."""
    from vm_key import resolve_ssh_key

    directory = q.args.output.parent / 'linux-crash-capture'
    directory.mkdir(parents=True, exist_ok=False)
    lines = [line for line in console.splitlines()
             if any(token in line.lower() for token in ('segfault', 'segmentation fault', 'sigsegv', 'general protection'))]
    (directory / 'dmesg-segfault.log').write_text('\n'.join(lines) + ('\n' if lines else ''))
    key = resolve_ssh_key(ROOT)
    ssh = ['ssh', '-T', '-i', str(key), '-o', 'BatchMode=yes', '-o', 'IdentitiesOnly=yes',
           '-o', 'StrictHostKeyChecking=no', '-o', 'UserKnownHostsFile=/dev/null',
           '-o', f'ProxyCommand=ssh {q.args.host} -W %h:%p',
           '-p', str(2300 + q.args.slot * 10), 'root@127.0.0.1',
           'cat ' + shlex.quote(q.work + '/scratch.ext4')]
    with tempfile.TemporaryDirectory(prefix='fixture-disk-', dir=directory) as temporary:
        image = Path(temporary) / 'scratch.ext4'
        with image.open('xb') as output:
            copied = subprocess.run(ssh, stdout=output, stderr=subprocess.PIPE, timeout=300, check=False)
        result = dict(image_copy_exit_status=copied.returncode, image_copy_stderr=copied.stderr.decode(errors='replace'),
                      image_bytes=image.stat().st_size, dmesg_segfault_lines=lines,
                      ncpus=getattr(q.args, 'ncpus', None))
        if copied.returncode == 0:
            extracted = subprocess.run(['debugfs', '-R', f'rdump /crash {directory}', str(image)],
                                       capture_output=True, text=True, timeout=120, check=False)
            result.update(extract_exit_status=extracted.returncode, extract_stdout=extracted.stdout,
                          extract_stderr=extracted.stderr)
        else:
            result['extract_exit_status'] = None
    result['core_files'] = [{'path': str(path), 'bytes': path.stat().st_size, 'sha256': common.sha(path)}
                            for path in sorted(directory.rglob('core.*')) if path.is_file()]
    result['passed'] = result['image_copy_exit_status'] == 0 and result['extract_exit_status'] == 0
    (directory / 'capture.json').write_text(json.dumps(result, indent=2) + '\n')
    q.emit(dict(kind='diagnostic', step='linux-core-capture', **result))



def counter(row, key):
    value = row.get(key)
    return value if type(value) is int else None


def lifecycle_gate(q, gate):
    """SPAWN k5_setup, then the gate fixture; judge exit status and lifecycle deltas."""
    fixture, mode, children = FIXTURES[gate]
    setup = q.spawn('setup-' + mode, q.fixture_dir_linux + '/k5_setup-linux', mode, console=CONSOLE)
    q.wait('setup-' + mode, setup)
    before = q.snapshot('lifecycle-before', 'core')
    keys = ('proc_forks', 'proc_vforks', 'proc_execs', 'proc_exits', 'proc_reaped', 'proc_handles_released',
            'proc_spawn_ok', 'proc_endpoints_failed', 'proc_fork_failed', 'proc_exec_failed', 'proc_live', 'vec_ext_errors')
    pid = q.spawn('spawn-' + gate, q.fixture_dir_linux + '/' + fixture, console=CONSOLE)
    q.wait(gate + '-root-exit-status', pid)      # root_exit_status == 0: WAIT status is the Linux wait status
    after = q.snapshot('lifecycle-after', 'core')
    for key in keys:
        q.check('lifecycle-schema-' + key, counter(before, key) is not None and counter(after, key) is not None,
                dict(before=before, after=after), blocked=True)
    delta = {key: after[key] - before[key] for key in keys}
    q.check(gate + '-forks', delta['proc_forks'] == children and delta['proc_vforks'] == 0, delta)
    q.check(gate + '-execs', delta['proc_execs'] == 0, delta)
    q.check(gate + '-exits', delta['proc_exits'] == children + 1, delta)       # children + the SPAWNed root endpoint
    q.check(gate + '-reaps', delta['proc_reaped'] == children + 1, delta)      # fixture wait4 x children + the controller's WAIT
    q.check(gate + '-resource-reclaims', delta['proc_handles_released'] == delta['proc_reaped'], delta)
    q.check(gate + '-no-failures', delta['proc_endpoints_failed'] == 0 and delta['proc_fork_failed'] == 0
            and delta['proc_exec_failed'] == 0 and delta['vec_ext_errors'] == 0, delta)
    q.check(gate + '-nothing-live', delta['proc_live'] == 0, delta)
    q.assert_no_helpers('no-helpers')


def rfb_gate(q):
    """Run the unchanged RFB probe (scripts/probe-lkl-drm-rfb.sh) with the core backend: lklctl rfb in the VM, tunnel, client here."""
    port = int(os.environ.get('K5_RFB_PORT', 15900 + q.args.slot))
    artifacts = ROOT / f'artifacts/core-k5-rfb-slot{q.args.slot}'
    artifacts.mkdir(parents=True, exist_ok=True)
    key = ssh_key()
    q.check('probe-key-present', key.is_file(), str(key), blocked=True)
    setup = q.spawn('setup-desktop', q.fixture_dir_linux + '/k5_setup-linux', 'desktop', console=CONSOLE)
    q.wait('setup-desktop', setup)
    guest_png, guest_wav = '/tmp/lkl-display-vkms.png', '/tmp/lkl-audio-loopback.wav'
    harness = [sys.executable, str(ROOT / 'scripts/kvm-kmod.py')]
    common_args = ['--slot', str(q.args.slot), '--host', q.args.host]
    runtime = shlex.join([*harness, 'run', *common_args, '--timeout', '240', '--', shlex.join(
        [q.ctl_path, 'rfb', '--port', str(port), '--png', guest_png, '--wav', guest_wav, '--guest', q.fixture_dir_linux + '/desktop_guest-linux'])])
    # The runtime's harness run owns the slot lock until lklctl exits. A
    # concurrent harness run here would wait behind it, preventing the client
    # from connecting until the presenter has already timed out.
    management = ['ssh', '-i', str(key), '-o', 'IdentitiesOnly=yes', '-o', 'BatchMode=yes',
                  '-o', 'StrictHostKeyChecking=no', '-o', 'UserKnownHostsFile=/dev/null',
                  '-o', f'ProxyCommand=ssh {q.args.host} -W %h:%p',
                  '-p', str(2300 + q.args.slot * 10), 'root@127.0.0.1']
    ready = shlex.join([*management, f'sockstat -4 -l -p {port} | grep -q lklctl'])
    tunnel = subprocess.Popen(['ssh', '-N', '-i', str(key), '-o', 'IdentitiesOnly=yes', '-o', 'BatchMode=yes', '-o', 'StrictHostKeyChecking=no',
                               '-o', 'UserKnownHostsFile=/dev/null', '-o', 'ExitOnForwardFailure=yes', '-o', f'ProxyCommand=ssh {q.args.host} -W %h:%p',
                               '-p', str(2300 + q.args.slot * 10), '-L', f'127.0.0.1:{port}:127.0.0.1:{port}', 'root@127.0.0.1'],
                              stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    try:
        time.sleep(3)
        q.check('tunnel-up', tunnel.poll() is None, f'ssh tunnel exited with {tunnel.poll()}')
        environment = dict(os.environ, LKL_RFB_PORT=str(port), LKL_RFB_ARTIFACTS=str(artifacts), LKL_RFB_RUNTIME_COMMAND=runtime,
                           LKL_RFB_READY_COMMAND=ready)
        started = time.monotonic()
        try:
            result = subprocess.run(['sh', 'scripts/probe-lkl-drm-rfb.sh'], cwd=ROOT, env=environment, capture_output=True, text=True, timeout=600)
            status, timed_out, stdout, stderr = result.returncode, False, result.stdout, result.stderr
        except subprocess.TimeoutExpired as error:
            status, timed_out, stdout, stderr = None, True, str(error.stdout or ''), str(error.stderr or '')
    finally:
        tunnel.terminate()
        tunnel.wait()
    q.any_timeout |= timed_out
    q.emit(dict(kind='command', step='probe-lkl-drm-rfb', command=['scripts/probe-lkl-drm-rfb.sh'], exit_status=status, timed_out=timed_out,
                stdout=stdout[-8000:], stderr=stderr[-4000:], elapsed_seconds=time.monotonic() - started))
    if status != 0 or timed_out or 'RFB_RUNTIME_STATUS=0' not in stdout:
        # The runtime already exited but the core is still loaded: take the ring and the snapshots BEFORE the cleanup/unload erases them.
        q.run('rfb-failure-capture', common.halt_failure_capture_command(q.ctl_path), 60, required=False)
    q.check('probe-exit-status', status == 0 and not timed_out, dict(status=status, timed_out=timed_out))
    q.check('probe-client-status', 'RFB_CLIENT_STATUS=0' in stdout, stdout[-2000:])
    q.check('probe-runtime-status', 'RFB_RUNTIME_STATUS=0' in stdout, stdout[-2000:])
    runtime_log = artifacts / 'lkl-drm-rfb-runtime.log'
    inner = ''.join(str(row.get('stdout', '')) for row in common.objects(runtime_log.read_text() if runtime_log.is_file() else ''))
    record = next((row for row in reversed(common.objects(inner)) if row.get('operation') == 'rfb'), None)
    q.check('presenter-record', record is not None, inner[-3000:])
    q.check('presenter-ok', record.get('ok') is True and record.get('guest_wait_status') == 0, record)
    q.check('frame-read-matches-guest-scanout', record.get('frame_checksum') == record.get('scanout_checksum'), record)
    q.check('page-flip-followed', record.get('fb_flip') != record.get('fb_initial') and record.get('seq_flip') != record.get('seq_first')
            and record.get('flip_checksum') != record.get('frame_checksum'), record)
    q.check('rfb-input-and-updates', record.get('rfb_frames', 0) >= 2 and record.get('rfb_updates', 0) >= 2 and record.get('pointer_events', 0) >= 1
            and record.get('key_events', 0) >= 2, record)
    q.check('evdev-and-audio', record.get('evdev_ok') == 1 and record.get('audio_frames') == 1024, record)
    for name, guest_path, magic in (('png', guest_png, b'\x89PNG\r\n\x1a\n'), ('wav', guest_wav, b'RIFF')):
        text = q.run('fetch-' + name, f'b64encode -r {guest_path} x').get('stdout', '')
        data = base64.b64decode(''.join(text.split()))
        (artifacts / f'lkl-{name}-from-core').write_bytes(data)
        q.check('artifact-' + name, data.startswith(magic) and len(data) > 1000, dict(bytes=len(data)))
    probe_record = artifacts / 'lkl-drm-rfb.json'
    q.check('rfb-client-record', probe_record.is_file() and json.loads(probe_record.read_text()).get('width') == record.get('width'), str(probe_record))


class NetworkQualification(common.Qualification):
    """Boots the stock Ubuntu image as PID 1 (K6 profile) instead of the fixture PID 1; the probe runs on the workstation."""

    def setup(self):
        for key, value in self.extra.items():
            setattr(self.args, key, value)
        header = ROOT / self.relative_bundle / 'core/include/lkl_core_abi.h'
        self.check('boot-root-mount-capability', 'LKL_BOOT_F_MOUNT_ROOT' in header.read_text(), 'BOOT must mount the root first', blocked=True)
        self.invoke('vm-up', 'up', '--tier', self.args.tier, *self.up_args, '--timeout', '300')
        self.guest_ready = True
        self.invoke('stage-inputs', 'stage-inputs', '--timeout', '600', limit=660)
        if DISTRO and DISTRO.m.get('core_boot', {}).get('stock'):      # a stock immutable image is 14-15 GB allocated on a 22 GB slot disk: drop what the gate does not use (kernel debug symbols, the pkg cache, the unused Ubuntu base image)
            self.run('free-slot-disk', 'rm -rf /usr/lib/debug /var/cache/pkg/* /var/cache/ccache; rm -f /home/builder/lkl-inputs/rootfs.base.ext4; df -h / | tail -1', 120, setup_transport=True)
        if DISTRO:
            self.args.root_image, self.args.root_sha256 = DISTRO.root_image, DISTRO.root_sha256
            started = time.monotonic()
            DISTRO.stage(self.args.slot, self.args.host)
            self.emit(dict(kind='diagnostic', step='stage-distro-image', distro=DISTRO.name, root_image=DISTRO.root_image, sha256=DISTRO.root_sha256, elapsed_seconds=time.monotonic() - started))
        self.invoke('sync-native', 'sync', 'kmod/lkl_loader', 'tools/lklctl', self.relative_bundle, self.relative_blob)
        self.run('install-matching-bundle',
                 f'cp -R {shlex.quote(common.GUEST + "/" + str(self.relative_bundle) + "/.")} {common.GUEST}/', setup_transport=True)
        self.run('build-native', f'cd {common.GUEST}/kmod/lkl_loader && make clean && make LKL_CORE_TEST={self.core_test} && make -C {common.GUEST}/tools/lklctl clean all', 300, setup_transport=True)
        image = shlex.quote(self.args.root_image)
        self.run('verify-root-image', f'test "$(sha256 -q {image})" = {shlex.quote(self.args.root_sha256)}', 600)
        # The work image is named scratch.ext4 so the harness's cleanup removes it with the module unloaded.
        seed_guest = DISTRO.seed_image if DISTRO and DISTRO.seed_image else SEED_GUEST
        move = 'mv' if DISTRO and DISTRO.m.get('core_boot', {}).get('stock') else 'cp'      # a stock immutable image fills most of the slot disk: one copy only (staged again on every run)
        self.run('prepare-private-image', f'mkdir -p {self.work} && {move} {image} {self.work}/scratch.ext4 && cp {seed_guest} {self.work}/seed.img && chmod 600 {self.work}/scratch.ext4 {self.work}/seed.img && sync', 900, setup_transport=True)
        self.run('install-blob', f'install -m 600 {shlex.quote(common.GUEST + "/" + str(self.relative_blob))} /boot/modules/lkl-core.bin', setup_transport=True)
        self.run('load-module', f'kldload {common.GUEST}/kmod/lkl_loader/lkl_loader.ko')
        self.loaded = True
        self.control('init-attach', 'init')
        boot = ['boot', '--ram-mib', str(self.args.ram_mib), '--cmdline', self.args.cmdline,
                '--disk-rw', self.work + '/scratch.ext4', '--disk-ro', self.work + '/seed.img',
                '--mount-root', '--root-disk', '0', '--root-fstype', 'ext4',
                '--mount', '1:vfat:/var/lib/cloud/seed/nocloud:ro,nosuid,nodev,noexec,mkdir',
                '--init', '/sbin/init', '--init-arg', '/sbin/init']
        if DISTRO:        # the last duplicate option wins in lklctl
            boot += DISTRO.root_args()
            seed_mount = boot.index('1:vfat:/var/lib/cloud/seed/nocloud:ro,nosuid,nodev,noexec,mkdir')
            if DISTRO.mount_arg() is None:      # no cloud-init in this distribution: no seed mount (the disk stays attached, unused)
                del boot[seed_mount - 1:seed_mount + 1]
            else:
                boot[seed_mount] = DISTRO.mount_arg()
            boot += DISTRO.assembly_args()
            if DISTRO.init_args():
                path, argv = DISTRO.init_args()
                for k in ('--init', '--init-arg'):
                    while k in boot:
                        i = boot.index(k); del boot[i:i + 2]
                boot += ['--init', path]
                for item in argv:
                    boot += ['--init-arg', item]
        if self.core_test:
            boot += ['--lease-watchdog-ms', '1500']
        for entry in INIT_ENV:
            boot += ['--init-env', entry]
        boot += ['--netdev', '--forward', f'tcp:{GUEST_SSH_FORWARD}:22']
        self.control('boot', *boot)
        self.booted = True
        rows = self.control('boot-state', 'state')
        self.check('core-running', any(row.get('operation') == 'state' and row.get('state') == 2 for row in rows), rows)


def network_gate(q):
    """Run the unchanged probe against the booted guest; the script owns readiness (600 s ssh retry) and the assertions."""
    transcript = ROOT / f'artifacts/core-k5-network-package-slot{q.args.slot}.log'
    status_record = ROOT / f'artifacts/core-k5-network-package-slot{q.args.slot}-status.txt'
    key = ssh_key()
    q.check('probe-key-present', key.is_file(), str(key), blocked=True)
    environment = dict(os.environ,
                       LKL_SSH_JUMP_HOST=q.args.host, LKL_HOST_SOCKET_SSH_PORT=str(q.args.ssh_port),
                       LKL_SSH_PROBE_KEY=str(key), LKL_NETWORK_PACKAGE_TRANSCRIPT=str(transcript),
                       LKL_NETWORK_PACKAGE_STATUS_RECORD=str(status_record),
                       LKL_NETWORK_READY_TIMEOUT_SECONDS=str(q.args.ready_timeout),
                       LKL_CORE_CAPTURE_DIR=str(q.args.output.parent / 'crash-capture'))
    started = time.monotonic()
    try:
        result = subprocess.run(['sh', 'scripts/probe-ubuntu-network-package.sh'], cwd=ROOT, env=environment,
                                capture_output=True, text=True, timeout=q.args.ready_timeout + 900)
        status, timed_out, stdout, stderr = result.returncode, False, result.stdout, result.stderr
    except subprocess.TimeoutExpired as error:
        status, timed_out, stdout, stderr = None, True, str(error.stdout or ''), str(error.stderr or '')
    q.any_timeout |= timed_out
    q.emit(dict(kind='command', step='probe-ubuntu-network-package', command=['scripts/probe-ubuntu-network-package.sh'],
                exit_status=status, timed_out=timed_out, stdout=stdout[-20000:], stderr=stderr[-4000:],
                elapsed_seconds=time.monotonic() - started))
    q.check('probe-exit-status', status == 0 and not timed_out, dict(status=status, timed_out=timed_out))
    text = transcript.read_text() if transcript.is_file() else ''
    statuses = {line.split()[1]: line.split()[2] for line in text.splitlines() if line.startswith('NETWORK_PACKAGE_STATUS ')}
    required = ('getent', 'resolvectl', 'dns_udp_1_1_1_1', 'dig', 'wget', 'curl_https') + (('apt_update', 'apt_install_sl', 'dpkg_sl') if os.environ.get('LKL_NETWORK_PACKAGE_APT', '1') == '1' else ())
    q.check('probe-required-operations', all(statuses.get(name) == '0' for name in required), statuses)
    q.check('probe-required-result', 'NETWORK_PACKAGE_REQUIRED_RESULT 0' in text, text[-2000:])
    status_text = status_record.read_text() if status_record.is_file() else ''
    q.check('probe-final-status', 'NETWORK_PACKAGE_FINAL_STATUS=0' in status_text, status_text)


def slot_of(options):
    """The --slot value of the harness options (`--slot N` or `--slot=N`; the harness default is slot 1)."""
    for index, item in enumerate(options):
        if item == '--slot' and index + 1 < len(options):
            return int(options[index + 1])
        if item.startswith('--slot='):
            return int(item.split('=', 1)[1])
    return 1


def ssh_port_for(slot):
    return int(os.environ.get('K5_SSH_PORT', 2300 + slot * 10 + 2))


def up_args_for(slot):
    mem = os.environ.get('K5_SLOT_MEM_MIB')      # B14: a larger FreeBSD slot VM (kvm-kmod.py up --mem-mib) for the heavy stock desktops (SteamOS + Steam need a 3 GiB guest plus the host side)
    return ('--forward', f'{ssh_port_for(slot)}:{GUEST_SSH_FORWARD}') + (('--mem-mib', mem) if mem else ())


def main():
    if len(sys.argv) < 2 or sys.argv[1] not in GATES:
        sys.exit('usage: core-k5.py {%s} [harness options: --slot N --smp N --tier 11|11.0|14 '
                 '--blob ... --ncpus N --output ...]' % '|'.join(GATES))
    gate = sys.argv.pop(1)
    options = sys.argv[1:]

    def default(flag, value):
        if flag not in options and not any(item.startswith(flag + '=') for item in options):
            sys.argv.extend([flag, str(value)])
    default('--output', ROOT / f'artifacts/core-k5-{gate}.jsonl')
    slot = slot_of(options)
    # EVERY gate brings its slot up with the same hostfwd: the harness refuses `up` on a running slot with different forwards, so
    # with identical forwards the gates can run in any order on one slot (network-package needs the forward, the others ignore it).
    up_args = up_args_for(slot)
    if gate == 'network-package':
        default('--ram-mib', 512)
        default('--cmdline', KERNEL_CMDLINE)
        q = NetworkQualification('k5')
        q.planned = ['probe-exit-status', 'probe-required-operations', 'probe-required-result', 'probe-final-status']
        # execute() owns the common parser; gate-specific values come from the environment and are merged into args in setup().
        q.up_args = up_args
        q.extra = dict(ssh_port=ssh_port_for(slot), ready_timeout=int(os.environ.get('K5_READY_TIMEOUT', 600)))
        return q.execute(network_gate)
    if gate == 'rfb':
        default('--ram-mib', 512)
        q = common.Qualification('k5')
        q.up_args = up_args
        q.crash_capture_hook = lambda console: capture_fixture_crash(q, console)
        q.planned = ['probe-exit-status', 'probe-client-status', 'probe-runtime-status', 'presenter-ok', 'frame-read-matches-guest-scanout',
                     'page-flip-followed', 'rfb-input-and-updates', 'evdev-and-audio']
        return q.execute(rfb_gate)
    q = common.Qualification('k5')
    q.up_args = up_args
    q.crash_capture_hook = lambda console: capture_fixture_crash(q, console)
    q.planned = [f'setup-{FIXTURES[gate][1]}-status', f'{gate}-root-exit-status-status', f'{gate}-forks', f'{gate}-execs', f'{gate}-exits',
                 f'{gate}-reaps', f'{gate}-resource-reclaims', f'{gate}-no-failures', f'{gate}-nothing-live', 'no-helpers']
    return q.execute(lambda value: lifecycle_gate(value, gate))


if __name__ == '__main__':
    sys.exit(main())
