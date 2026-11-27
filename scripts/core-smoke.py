#!/usr/bin/env python3
"""Release smoke: ONE native FreeBSD VM per tier, ONE setup, the K0-K5 essentials in a handful of boots (target <= 15 min wall, tiers in parallel on separate slots).

The formal per-gate matrix (K0..K5 rows, each paying its own VM up + stage + native build + fixture compile + boot) took 79 minutes of wall on two slots; this driver is the
default release check.  It runs on the PRODUCTION blob only (the test blob is covered by the host test suites) and reuses the existing gates' functions on one shared
Qualification, so every assertion is the original one:

  setup (once)  vm up, stage, native build, fixture compile, private fixture + root images
  K0            five malformed-image kldloads (each must fail EINVAL and leak nothing), three clean load/k0/unload cycles
  boot 1        fixture PID 1 + systemd service proof: K2 (PID 1, hello, endpoint, dispatch counters), K3 (process timer ABI, threads cross-CPU futex, signal
                frames, signal lifecycle), K4 provenance + reaping, K5 tty-pty + socket lifecycle gates; then HALT, scratch e2fsck, RESET (K1 lifecycle)
  boot 2        stock Ubuntu PID 1 + network: K1 production proof (VFS spawn), K5 network-package (the unchanged probe); HALT, unload
  pagecache     K0-pagecache: two BOOTs on a guest whose RAM is mostly clean page cache (--pagecache-cycles)

Profile `memguard` (tier 14m, the only MEMGUARD kernel) runs K0, boot 1 reduced to K2, the lifecycle and boot 2 without the network probe.
The VM is always brought down and the slot reset on exit (run_guarded).
Everything else of the old matrix (TEST-blob rows, K6, K4 mm_revoke/mm_dirty, K5 rfb, five-cycle K1) is on demand: `run-nightly-matrix.py --full` / `--include-k6`.
"""
import argparse
import base64
import gzip
import hashlib
import importlib.util
import json
import os
from pathlib import Path
import shlex
import signal
import subprocess
import sys
import tempfile
import time

ROOT = Path(__file__).resolve().parents[1]


def load(name, path):
    spec = importlib.util.spec_from_file_location(name, path)
    module = importlib.util.module_from_spec(spec)
    sys.modules[name] = module
    spec.loader.exec_module(module)
    return module


common = load('core_k2', ROOT / 'scripts/core-k2.py')
k3 = load('core_k3_gates', ROOT / 'scripts/core-k3.py')
k4 = load('core_k4_gates', ROOT / 'scripts/core-k4.py')
k5 = load('core_k5_gates', ROOT / 'scripts/core-k5.py')
for module in (k3, k4, k5):
    module.common = common                     # one Failure/Blocked/objects for every gate function: Qualification.gate must catch what they raise
sys.modules['core_k2'] = common
sys.path.insert(0, str(ROOT / 'scripts/kvm-kmod'))
import pagecache_boot

GUEST = common.GUEST
HOST_E2FSCK = __import__('shutil').which('e2fsck') or '/usr/sbin/e2fsck'
REJECT_CASES = ('old-protocol', 'empty', 'short-header', 'truncated', 'bad-entry')
MALLOC_CHECK = ('vmstat -m > test/malloc.txt; while read -r type inuse rest; do if [ "$type" = lkl ]; then test "$inuse" = 0; fi; done < test/malloc.txt')


class Smoke(common.Qualification):
    def __init__(self, profile):
        super().__init__('smoke')
        self.profile = profile
        self.scratch = None
        self.root_copy = None

    # ---- setup: everything the per-gate rows each did on their own, once --------------------------------------------------------------------------------------
    def setup(self):
        for key, value in self.args_extra.items():
            setattr(self.args, key, value)
        header = ROOT / self.relative_bundle / 'core/include/lkl_core_abi.h'
        self.check('boot-root-mount-capability', 'LKL_BOOT_F_MOUNT_ROOT' in header.read_text(), 'BOOT must mount the root and extra disk before PID 1', blocked=True)
        payload = self.build_fixtures()
        self.invoke('vm-up', 'up', '--tier', self.args.tier, *k5.up_args_for(self.args.slot), *(('--mem-mib', os.environ['SMOKE_MEM_MIB']) if os.environ.get('SMOKE_MEM_MIB') else ()), '--timeout', '300')
        self.guest_ready = True
        self.invoke('stage-inputs', 'stage-inputs', '--timeout', '600', limit=660)
        self.invoke('sync-native-and-fixtures', 'sync', 'kmod/lkl_loader', 'tools/lklctl', self.relative_bundle, self.relative_blob, payload)
        guest_bundle = GUEST + '/' + str(self.relative_bundle)
        self.run('install-matching-bundle', f'mkdir -p {GUEST} && cp -R {shlex.quote(guest_bundle + "/.")} {GUEST}/', setup_transport=True)
        self.abi = f'{GUEST}/{self.relative_bundle}/core/include'
        # K0 needs the loader's TEST ACCESS build (reject-load restores/inspects the image state; `lklctl k0`), exactly as core-k0.py builds it even for the production blob;
        # the boots below use the build that matches the blob.
        abi = shlex.quote(self.abi)
        cpp = shlex.quote('CPPFLAGS=-I' + self.abi + ' -I../../core/host -I../../core/net -I../../core/mm -I../../include -I../../host/freebsd -I../../src/lkl')
        self.run('build-k0-loader', f'cd {GUEST}/kmod/lkl_loader && make clean && make LKL_CORE_TEST=1 {shlex.quote("LKL_CORE_INCLUDE=" + self.abi)} && '
                 f'make -C ../../tools/lklctl clean all {cpp} && cc -std=gnu11 -Wall -Wextra -Werror -I{abi} test/reject_load.c -o test/reject-load', 300, setup_transport=True)
        image = shlex.quote(self.args.root_image)
        self.run('verify-root-image', f'test "$(sha256 -q {image})" = {shlex.quote(self.args.root_sha256)}', 600)
        self.scratch, self.root_copy = self.work + '/scratch.ext4', self.work + '/root.ext4'
        self.run('prepare-private-scratch', f'mkdir -p {self.work} && cp {GUEST}/{payload} {self.scratch} && chmod 600 {self.scratch} && sync', 300, setup_transport=True)
        credentials = self.run('boot-controller-credentials', 'id -u; id -g; id -ru; id -rg').get('stdout', '').splitlines()
        self.check('boot-credential-record', len(credentials) == 4 and all(value.isdecimal() for value in credentials), credentials)
        self.boot_credentials = dict(uid=int(credentials[2]), gid=int(credentials[3]), euid=int(credentials[0]), egid=int(credentials[1]))
        self.run('install-blob', f'install -m 600 {shlex.quote(GUEST + "/" + str(self.relative_blob))} /boot/modules/lkl-core.bin && '
                 f'test "$(sha256 -q /boot/modules/lkl-core.bin)" = {self.blob_sha}', setup_transport=True)
        if self.profile == 'memguard':
            # the sealed 14m kernel is verified here (the controller cannot: the VM is not up when it starts the row)
            self.run('memguard-on', 'test "$(uname -i)" = KLKLMEMGUARD && sysctl vm.memguard.desc=lkl && test "$(sysctl -n vm.memguard.desc)" = lkl')
        self.gate('k0-loader', self.k0)
        self.run('build-native', f'cd {GUEST}/kmod/lkl_loader && make clean && make LKL_CORE_TEST={self.core_test} && make -C {GUEST}/tools/lklctl clean all', 300, setup_transport=True)
        self.run('load-module', f'kldload {GUEST}/kmod/lkl_loader/lkl_loader.ko')
        self.loaded = True
        self.control('init-attach', 'init')
        self.boot_fixture_init()

    # ---- K0 ---------------------------------------------------------------------------------------------------------------------------------------------------------
    def k0(self):
        source = shlex.quote(f'{GUEST}/{self.relative_blob}')
        for case in REJECT_CASES:
            guest = self.run('k0-reject-' + case, 'set -eu; cd ' + GUEST + '/kmod/lkl_loader; ' + f'./test/reject-load {source} ./lkl_loader.ko {shlex.quote(case)}; ' + MALLOC_CHECK)
            # FreeBSD turns the modevent EINVAL into kldload ENOEXEC; the fresh serial record keeps the original errno.
            observed = any('module_register_init: MOD_LOAD (lkl_loader,' in line and line.strip().endswith('error 22') for line in guest.get('serial_log_tail', '').splitlines())
            self.check('k0-reject-' + case + '-einval', observed, guest.get('serial_log_tail', '')[-1500:])
        for cycle in range(self.args.k0_cycles):
            self.run(f'k0-cycle-{cycle}', 'set -eu; cd ' + GUEST + '/kmod/lkl_loader; kldload ./lkl_loader.ko; k0rc=0; ../../tools/lklctl/lklctl k0 || k0rc=$?; '
                     'if [ "$k0rc" -ne 0 ]; then for c in "snapshot core" "snapshot tasks" "logs"; do printf "\\nDIAG_CAPTURE %s\\n" "$c"; ../../tools/lklctl/lklctl $c 2>&1 || true; done; '
                     'kldunload lkl_loader || true; exit "$k0rc"; fi; kldunload lkl_loader; ' + MALLOC_CHECK, 120)

    # ---- boots ------------------------------------------------------------------------------------------------------------------------------------------------------
    def boot_fixture_init(self):
        """Boot 1: the fixture PID 1 (kmod_init) with the K2 systemd service proof; the fixtures image is /mnt."""
        boot = ['boot', '--ram-mib', str(self.args.ram_mib), '--cmdline', self.args.cmdline, '--mount-root', '--root-disk', '0', '--root-fstype', 'ext4', '--mount', '1:ext4:/mnt',
                '--disk-ro', self.args.root_image, '--disk-rw', self.scratch, '--init', self.args.init, '--init-arg', self.args.init,
                '--init-arg', '--service', '--init-arg', self.fixture_dir_linux + '/systemd_service_proof-linux']
        self.control('boot', *boot)
        self.booted = True
        rows = self.control('boot-state', 'state')
        self.check('core-running', any(row.get('operation') == 'state' and row.get('state') == 2 for row in rows), rows)
        deadline = time.monotonic() + 30
        while True:
            console = self.logs('pid1-ready-console')
            ready = [row for row in common.objects(console) if row.get('fixture') == 'kmod_init' and row.get('event') == 'ready']
            if ready:
                self.check('linux-pid1-ready', ready[-1].get('ok') is True and ready[-1].get('linux_pid') == 1, ready[-1])
                break
            if time.monotonic() >= deadline:
                self.check('linux-pid1-ready', False, 'PID 1 readiness marker missing: ' + console[-4000:], blocked=True)
            time.sleep(0.2)
        self.assert_no_helpers('process-tree-before')

    def boot_ubuntu(self):
        """Boot 2: the stock Ubuntu image as PID 1 with the network and the ssh forward (the K1 production / K5 network-package profile)."""
        self.run('prepare-ubuntu-root', f'cp {shlex.quote(self.args.root_image)} {self.root_copy} && cp {k5.SEED_GUEST} {self.work}/seed.img && chmod 600 {self.root_copy} {self.work}/seed.img && sync', 900, setup_transport=True)
        boot = ['boot', '--ram-mib', '512', '--cmdline', k5.KERNEL_CMDLINE, '--disk-rw', self.root_copy, '--disk-ro', self.work + '/seed.img', '--mount-root', '--root-disk', '0',
                '--root-fstype', 'ext4', '--mount', '1:vfat:/var/lib/cloud/seed/nocloud:ro,nosuid,nodev,noexec,mkdir', '--init', '/sbin/init', '--init-arg', '/sbin/init']
        for entry in k5.INIT_ENV:
            boot += ['--init-env', entry]
        boot += ['--netdev', '--forward', f'tcp:{k5.GUEST_SSH_FORWARD}:22']
        self.control('boot-ubuntu', *boot)
        rows = self.control('boot-ubuntu-state', 'state')
        self.check('ubuntu-core-running', any(row.get('operation') == 'state' and row.get('state') == 2 for row in rows), rows)

    # ---- lifecycle --------------------------------------------------------------------------------------------------------------------------------------------------
    def expect_state(self, step, expected):
        rows = self.control(step, 'state')
        self.check(step, any(row.get('operation') == 'state' and row.get('state') == expected for row in rows), rows)

    def e2fsck_scratch(self, step, image):
        """After a clean HALT the scratch image must be a consistent ext4 (e2fsck -fn exits 0, run on the workstation); the ledger keeps the image's size and digest."""
        command = [sys.executable, str(common.HARNESS), 'run', '--slot', str(self.args.slot), '--host', self.args.host, '--timeout', '300', '--', f'gzip -c {image} | b64encode -r scratch']
        try:
            result = subprocess.run(command, cwd=ROOT, capture_output=True, text=True, timeout=300 + common.RUN_RECOVERY_BUDGET_SECONDS)
            guest = next((row for row in reversed(common.objects(result.stdout)) if 'exit_status' in row), {})
            data = gzip.decompress(base64.b64decode(guest.get('stdout', '')))
        except (subprocess.TimeoutExpired, ValueError, OSError, EOFError):
            data = b''
        status, output = (None, 'could not fetch the scratch image')
        if data:
            with tempfile.TemporaryDirectory(prefix='core-smoke-fsck-') as directory:
                path = Path(directory) / 'scratch.ext4'
                path.write_bytes(data)
                fsck = subprocess.run([HOST_E2FSCK, '-fn', str(path)], capture_output=True, text=True)
                status, output = fsck.returncode, fsck.stdout + fsck.stderr
        self.check(step + '-e2fsck-scratch', status == 0, dict(e2fsck_exit=status, bytes=len(data), sha256=hashlib.sha256(data).hexdigest(), output=output[-1500:]))

    def lifecycle(self):
        """K1: HALT leaves the core halted (state 4) and the scratch image consistent; RESET returns it to bootable (state 1)."""
        self.control('lifecycle-log-drain', 'logs', '--output', self.work + '/boot1.log')
        self.control('lifecycle-halt', 'halt', required=True)
        self.expect_state('lifecycle-halted', 4)
        self.e2fsck_scratch('lifecycle', self.scratch)
        self.control('lifecycle-reset', 'reset')
        self.expect_state('lifecycle-reset-booting', 1)

    def vfs_proof(self):
        """K1 production proof on the stock Ubuntu boot: a spawned shell reads /etc/os-release from the real root."""
        spawned = self.control('vfs-spawn', 'spawn', '/bin/sh', '-c', 'cat /etc/os-release > /tmp/core-smoke-proof && grep -q "ID=ubuntu" /tmp/core-smoke-proof')
        child = next((row for row in reversed(spawned) if row.get('operation') == 'spawn'), {})
        self.check('vfs-spawned', child.get('linux_errno') == 0 and child.get('pid', 0) > 1, child)
        waited = self.control('vfs-wait', 'wait', child['pid'])
        result = next((row for row in reversed(waited) if row.get('operation') == 'wait'), {})
        self.check('vfs-proof', result.get('linux_errno') == 0 and result.get('pid') == child['pid'] and result.get('status') == 0, result)

    # ---- page-cache BOOT --------------------------------------------------------------------------------------------------------------------------------------------
    def pagecache(self):
        self.run('pagecache-fill', f'set -eu; MB=$(( $(sysctl -n hw.physmem) / 1048576 * 80 / 100 )); dd if=/dev/zero of={pagecache_boot.CACHE_FILE} bs=1m count="$MB" && sync', 600)
        try:
            for cycle in range(self.args.pagecache_cycles):
                script = pagecache_boot.CYCLE_SCRIPT.format(guest=GUEST, cache=pagecache_boot.CACHE_FILE, min_inactive=pagecache_boot.MIN_INACTIVE_PAGES, ram_mib=2048, cycle=cycle)
                row = self.run(f'pagecache-cycle-{cycle}', script, 300)
                self.check(f'pagecache-cycle-{cycle}-booted', '"boot_rc":0' in row.get('stdout', '').replace(' ', '') and 'shmem_init ok' in row.get('stdout', ''), row.get('stdout', '')[-800:])
        finally:
            self.run('pagecache-cleanup', f'rm -f {pagecache_boot.CACHE_FILE}', 60, required=False)


def smoke(q):
    q.gate('k2', lambda: common.k2(q))
    if q.profile == 'full':
        q.gate('k3-process_timer_abi', lambda: k3.simple_fixture(q, 'process_timer_abi'))
        q.gate('k3-kmod_threads', lambda: k3.threads(q))
        q.gate('k3-linux_signal_frame', lambda: k3.signal_frame(q))
        q.gate('k4-provenance', lambda: k4.provenance(q))
        q.gate('k4-reaping', lambda: k4.reaping(q))
        for gate in ('tty-pty', 'socket'):
            q.gate('k5-' + gate, lambda gate=gate: k5.lifecycle_gate(q, gate))
        q.gate('k3-signal-lifecycle', lambda: k3.signals(q))
    q.gate('no-helpers', lambda: q.assert_no_helpers('no-helpers'))
    q.gate('k1-lifecycle', q.lifecycle)
    q.gate('boot-ubuntu', q.boot_ubuntu)
    q.gate('k1-vfs-proof', q.vfs_proof)
    if q.profile == 'full':
        q.args.ssh_port, q.args.ready_timeout = k5.ssh_port_for(q.args.slot), int(os.environ.get('K5_READY_TIMEOUT', 600))
        q.gate('k5-network-package', lambda: k5.network_gate(q))
    q.control('final-halt', 'halt')
    unload = q.run('final-unload', 'kldunload lkl_loader', required=False)
    q.loaded = unload.get('exit_status') != 0
    q.check('final-unload-clean', not q.loaded, unload)
    if q.args.pagecache_cycles:
        q.gate('k0-pagecache', q.pagecache)


def teardown_vm(q):
    """The smoke owns its VM: bring it down and reset the slot however the run ended (a qualification, a failing step, an exception, SIGINT/SIGTERM), so no qemu is left behind.
    Errors here never replace the run's own status; each action is appended to the ledger."""
    args = getattr(q, 'args', None)
    if args is None:                      # argument parsing failed: no VM was touched
        return
    records = []
    for action in ('down', 'reset'):
        command = [sys.executable, str(common.HARNESS), action, '--slot', str(args.slot), '--host', args.host]
        try:
            result = subprocess.run(command, cwd=ROOT, capture_output=True, text=True, timeout=300)
            records.append(dict(kind='teardown', action=action, exit_status=result.returncode, stderr=result.stderr[-300:]))
        except (subprocess.TimeoutExpired, OSError) as error:
            records.append(dict(kind='teardown', action=action, exit_status=None, error=str(error)))
    try:
        with Path(args.output).open('a') as ledger:
            for record in records:
                ledger.write(json.dumps(dict(record, slot=args.slot, tier=args.tier, stage='smoke'), sort_keys=True) + '\n')
    except OSError:
        pass


def raise_exit(signum, frame):
    raise SystemExit(128 + signum)


def run_guarded(q, callback):
    """execute() under a try/finally: the VM is torn down on every exit path.  SIGTERM/SIGHUP become SystemExit (SIGINT is KeyboardInterrupt) so the finally runs."""
    previous = {number: signal.signal(number, raise_exit) for number in (signal.SIGTERM, signal.SIGHUP)}
    try:
        return q.execute(callback)
    finally:
        try:
            for number in previous:                           # a second signal during teardown must not abort it half-way
                signal.signal(number, signal.SIG_IGN)
            signal.signal(signal.SIGINT, signal.SIG_IGN)
            teardown_vm(q)
        finally:
            for number, handler in previous.items():
                signal.signal(number, handler)
            signal.signal(signal.SIGINT, signal.default_int_handler)


def main():
    argv = sys.argv[1:]

    def option(flag, default):
        value = default
        if flag in argv:
            value = argv[argv.index(flag) + 1]
        return value
    # smoke-only options are consumed here; the rest is the common harness parser (--slot --tier --blob --output --root-image ...)
    profile = option('--profile', 'full')
    pagecache_cycles = int(option('--pagecache-cycles', 0 if profile == 'memguard' else 2))        # never on the MEMGUARD kernel (as the K0-pagecache rows)
    k0_cycles = int(option('--k0-cycles', 3))
    for flag in ('--profile', '--pagecache-cycles', '--k0-cycles'):
        if flag in argv:
            index = argv.index(flag)
            del argv[index:index + 2]
    sys.argv[1:] = argv
    if profile not in ('full', 'memguard'):
        sys.exit('--profile must be full or memguard')
    os.environ.setdefault('LKL_NETWORK_PACKAGE_APT', '0')        # smoke: DNS/dig/wget/curl over the guest network; the apt update/install is the on-demand full probe
    q = Smoke(profile)
    q.args_extra = dict(pagecache_cycles=pagecache_cycles, k0_cycles=k0_cycles)
    q.planned = ['k0-loader', 'k2', 'k1-lifecycle', 'boot-ubuntu', 'k1-vfs-proof', 'final-unload-clean', 'no-helpers']
    if profile == 'full':
        q.planned += ['k3-process_timer_abi', 'k3-kmod_threads', 'k3-linux_signal_frame', 'k3-signal-lifecycle', 'k4-provenance', 'k4-reaping', 'k5-tty-pty', 'k5-socket', 'k5-network-package']
    if pagecache_cycles:
        q.planned.append('k0-pagecache')
    return run_guarded(q, lambda value: smoke(value))


if __name__ == '__main__':
    sys.exit(main())
