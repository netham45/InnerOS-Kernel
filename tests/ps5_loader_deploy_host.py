#!/usr/bin/env python3
"""Host-only gates for the standalone module loader path. No PS5 contact: a fake Payload Manager and a fake FTP
server on 127.0.0.1 stand in for the console, and the REAL loader_ack_channel1060.inc runs as a host program.

Covers: loader.lock.json vs the user's tree, patch application in every supported order, `make host-smoke` for
unpatched and patched trees, knobs-off section equivalence + reproducible ELF builds (needs the pinned SDK),
the Python validator port vs the loader's C validator, the segment-permission function, the ack protocol, and the
console deploy/launch gates (idle baseline, allowlist, run record, kill/cleanup, exit status).
"""
import hashlib
import http.server
import json
import os
from pathlib import Path
import shutil
import socket
import socketserver
import struct
import subprocess
import sys
import threading
import time
import unittest
from unittest import mock

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'ps5'))
import build_module_loader as bml  # noqa: E402
import console  # noqa: E402
import loader_ack_collector  # noqa: E402
import loader_blob  # noqa: E402
import loader_run  # noqa: E402
import loader_session  # noqa: E402

SOURCE = bml.DEFAULT_SOURCE
WORK = ROOT / 'build/ps5loader-tests'
ALL_PATCHES = ['00-build-knobs', '10-ack-channel', '20-iface-test-mode', '30-segment-permissions']
ORDERS = [['00-build-knobs'], ['00-build-knobs', '10-ack-channel'],
          ['00-build-knobs', '10-ack-channel', '20-iface-test-mode'], ['00-build-knobs', '30-segment-permissions'],
          ['00-build-knobs', '10-ack-channel', '30-segment-permissions'], ALL_PATCHES,
          ['00-build-knobs', '10-ack-channel', '40-core-mode'],
          ['00-build-knobs', '10-ack-channel', '30-segment-permissions', '40-core-mode'],
          ['00-build-knobs', '10-ack-channel', '40-core-mode', '50-klog-capture'],
          ['00-build-knobs', '10-ack-channel', '60-reinit'],
          ['00-build-knobs', '10-ack-channel', '20-iface-test-mode', '30-segment-permissions', '50-klog-capture', '60-reinit'],
          ['00-build-knobs', '10-ack-channel', '30-segment-permissions', '40-core-mode', '50-klog-capture', '60-reinit'],
          ['00-build-knobs', '10-ack-channel', '40-core-mode', '60-reinit', '70-session-mode'],
          ['00-build-knobs', '10-ack-channel', '40-core-mode', '60-reinit', '70-session-mode', '80-session-loop'],
          ['00-build-knobs', '10-ack-channel', '30-segment-permissions', '40-core-mode', '50-klog-capture', '60-reinit',
           '70-session-mode']]


def free_port():
    with socket.socket() as s:
        s.bind(('127.0.0.1', 0))
        return s.getsockname()[1]


def run(*args, **kwargs):
    return subprocess.run(args, check=True, capture_output=True, text=True, **kwargs)


def stage(name, patches):
    out = WORK / name
    if out.exists():
        shutil.rmtree(out)
    out.mkdir(parents=True)
    src, _lock = bml.stage_source(SOURCE, out)
    bml.apply_patches(src, patches)
    return src


@unittest.skipUnless((SOURCE / 'SHA256SUMS').is_file(), 'user loader tree not installed on this host')
class LoaderHost(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        WORK.mkdir(parents=True, exist_ok=True)
        cls.pristine = stage('pristine', ['00-build-knobs'])
        run('make', '-C', str(cls.pristine), 'phase3_hello.blob')
        cls.hello = (cls.pristine / 'phase3_hello.blob').read_bytes()

    def test_lock_matches_user_tree_and_records_readme_mismatch(self):
        lock = json.loads(bml.LOCK.read_text())
        for name, digest in lock['files'].items():
            self.assertEqual(hashlib.sha256((SOURCE / name).read_bytes()).hexdigest(), digest, name)
        self.assertEqual(hashlib.sha256((SOURCE / 'SHA256SUMS').read_bytes()).hexdigest(),
                         lock['sha256sums_file_sha256'])
        self.assertEqual(hashlib.sha256(self.hello).hexdigest(), lock['phase3_hello_blob_sha256'])
        self.assertNotEqual(lock['readme']['sha256_listed'], lock['readme']['sha256_actual'])

    def test_patches_apply_in_every_supported_order_and_host_smoke_passes(self):
        for index, patches in enumerate(ORDERS):
            src = stage(f'order{index}', patches)
            smoke = run('make', '-C', str(src), 'host-smoke').stdout
            self.assertIn('phase3-smoke: PASS', smoke, patches)
        self.assertIn('phase3-smoke: PASS', run('make', '-C', str(self.pristine), 'host-smoke').stdout)

    def test_iface_mode_without_ack_channel_is_refused(self):
        src = stage('iface-no-ack', ALL_PATCHES)
        text = (src / 'phase3_runtime1060.c').read_text()
        self.assertIn('#error "PHASE3_IFACE_MODE requires PHASE3_ACK_CHANNEL', text)
        with self.assertRaises(SystemExit):
            bml.main(['--label', 'host-test-refused', '--patch', '20-iface-test-mode',
                      '--enable-knob', 'PHASE3_IFACE_MODE'])

    def test_blob_validator_port_matches_the_loader_c_validator(self):
        src = stage('ref', ['00-build-knobs'])
        ref = WORK / 'blob_ref'
        run('cc', '-std=c11', '-Wall', '-Werror', '-I' + str(src / 'include'), '-o', str(ref),
            str(ROOT / 'tests/ps5_loader_blob_ref.c'), str(src / 'phase3_module1060.c'),
            str(src / 'phase2_router1060.c'), str(src / 'firmware_profile1060.c'))

        def resign(blob):
            blob[96:128] = bytes(32)
            blob[96:128] = loader_blob.blob_digest(bytes(blob))
            return blob

        def mutate(change, sign=True):
            blob = bytearray(self.hello)
            change(blob)
            return bytes(resign(blob) if sign else blob)

        cases = {
            'good': self.hello,
            'digest': mutate(lambda b: b.__setitem__(len(b) - 1, b[-1] ^ 1), sign=False),
            'size': mutate(lambda b: b.__setitem__(slice(16, 24), struct.pack('<Q', 2 ** 64 - 1))),
            'table': mutate(lambda b: b.__setitem__(slice(56, 64), struct.pack('<Q', 2 ** 64 - 9))),
            'segment': mutate(lambda b: b.__setitem__(slice(144, 152), struct.pack('<Q', 2 ** 64 - 1))),
            'entry': mutate(lambda b: b.__setitem__(slice(72, 80), struct.pack('<Q', 64 * 1024 * 1024))),
            'version': mutate(lambda b: b.__setitem__(slice(10, 12), struct.pack('<H', 2))),
            'caps': mutate(lambda b: b.__setitem__(slice(32, 40), struct.pack('<Q', 1))),
            'fw': mutate(lambda b: b.__setitem__(slice(40, 48), struct.pack('<Q', 2))),
            'syscall': mutate(lambda b: b.__setitem__(slice(176, 180), struct.pack('<I', 700))),
            'magic': mutate(lambda b: b.__setitem__(slice(0, 1), b'X')),
            'truncated': self.hello[:100],
        }
        for name, blob in cases.items():
            path = WORK / f'blob-{name}.bin'
            path.write_bytes(blob)
            fields = run(str(ref), str(path)).stdout.split()
            code, view = loader_blob.validate(blob, require_table=False)
            self.assertEqual(int(fields[0]), code, name)
            if code == 0:
                self.assertEqual([int(x) for x in fields[1:]], list(loader_blob.prealloc_layout(view['image_size'])), name)
        self.assertEqual(loader_blob.validate(cases['good'], require_table=False)[0], 0)
        self.assertEqual(loader_blob.validate(cases['digest'], require_table=False)[0], loader_blob.DIGEST_ERROR)
        # two valid segments sharing one 4 KiB leaf with different permissions: LEAF_CONFLICT (-11)
        two = bytearray(273)
        two[0:8] = b'PS5BLB1\0'
        struct.pack_into('<HHIQQQQII', two, 8, 1, 1, 128, 273, 32, 0, 1, 2, 2)
        struct.pack_into('<QQQQ', two, 56, 128, 216, 0, 0)
        struct.pack_into('<Q', two, 88, 0)
        struct.pack_into('<QQQQQI', two, 128, 256, 0, 1, 16, 16, 5)
        struct.pack_into('<QQQQQI', two, 172, 272, 16, 1, 16, 16, 3)
        struct.pack_into('<IHHII', two, 216, 500, 0, 0, 1, 1)
        struct.pack_into('<IHHII', two, 232, 504, 0, 0, 2, 2)
        two[256] = 0xc3
        resign(two)
        self.assertEqual(loader_blob.validate(bytes(two), require_table=False)[0], loader_blob.LEAF_CONFLICT)

    def test_segment_permission_function(self):
        src = stage('segperm', ['00-build-knobs', '30-segment-permissions'])
        binary = WORK / 'segperm_host'
        run('cc', '-std=c11', '-Wall', '-Werror', '-I' + str(src), '-I' + str(src / 'include'), '-o', str(binary),
            str(ROOT / 'tests/ps5_loader_segperm_host.c'), str(src / 'phase3_module1060.c'))
        self.assertIn('segperm-host: PASS', run(str(binary)).stdout)

    @unittest.skipUnless((ROOT / '.sdk').is_dir() or os.environ.get('LKLFB_PS5_SDK') or
                         Path.home().joinpath('lkl-ps5-launch/.sdk/bin').is_dir(), 'pinned PS5 SDK not installed')
    def test_knobs_off_build_is_section_identical_and_reproducible(self):
        os.environ.setdefault('LKLFB_PS5_SDK', str(Path.home() / 'lkl-ps5-launch/.sdk'))
        try:
            base = bml.main(['--label', 'host-test-base', '--verify-reproducible'])
            off = bml.main(['--label', 'host-test-off', '--patch', '10-ack-channel', '--patch', '20-iface-test-mode',
                            '--patch', '30-segment-permissions', '--verify-reproducible',
                            '--compare-sections', str(ROOT / 'build/ps5loader-host-test-base/module_loader.elf')])
            self.assertEqual(base, 0)
            self.assertEqual(off, 0)
            receipt = json.loads((ROOT / 'build/ps5loader-host-test-off/receipt.json').read_text())
            self.assertTrue(receipt['reproducible']['identical'])
            self.assertTrue(all(c['equal'] for c in receipt['section_comparisons'].values()))
            self.assertEqual(receipt['knobs'], [])
            off40 = bml.main(['--label', 'host-test-off40', '--patch', '10-ack-channel', '--patch',
                              '30-segment-permissions', '--patch', '40-core-mode', '--patch', '50-klog-capture',
                              '--patch', '60-reinit', '--patch', '70-session-mode', '--patch', '80-session-loop',
                              '--verify-reproducible',
                              '--compare-sections', str(ROOT / 'build/ps5loader-host-test-base/module_loader.elf')])
            self.assertEqual(off40, 0)
            self.assertTrue(all(c['equal'] for c in json.loads(
                (ROOT / 'build/ps5loader-host-test-off40/receipt.json').read_text())['section_comparisons'].values()))
            for knobs in (['PHASE3_ACK_CHANNEL'], ['PHASE3_SEGMENT_PERMISSIONS'],
                          ['PHASE3_ACK_CHANNEL', 'PHASE3_CORE_MODE', 'PHASE3_CORE_STAGE=2'],
                          ['PHASE3_ACK_CHANNEL', 'PHASE3_KLOG_CAPTURE'],
                          ['PHASE3_ACK_CHANNEL', 'PHASE3_REINIT'],
                          ['PHASE3_ACK_CHANNEL', 'PHASE3_CORE_MODE', 'PHASE3_REINIT', 'PHASE3_SEGMENT_PERMISSIONS'],
                          ['PHASE3_ACK_CHANNEL', 'PHASE3_CORE_MODE', 'PHASE3_REINIT', 'PHASE3_SEGMENT_PERMISSIONS',
                           'PHASE3_SESSION_MODE'],
                          ['PHASE3_ACK_CHANNEL', 'PHASE3_CORE_MODE', 'PHASE3_REINIT', 'PHASE3_SEGMENT_PERMISSIONS',
                           'PHASE3_SESSION_MODE', 'PHASE3_IFACE_CALLBACKS'],
                          ['PHASE3_ACK_CHANNEL', 'PHASE3_CORE_MODE', 'PHASE3_REINIT', 'PHASE3_SEGMENT_PERMISSIONS',
                           'PHASE3_SESSION_MODE', 'PHASE3_SESSION_LOOP']):
                label = 'host-test-' + '-'.join(k[7:11].lower() + str(len(k)) for k in knobs)
                core = any('CORE' in k for k in knobs)
                session = 'PHASE3_SESSION_MODE' in knobs
                if session:
                    # The current interface callback code consumes the verified table.
                    # Exercise it in the release chain, which stages the wire ABI.
                    argv = ['--label', label]
                    for patch in json.loads((ROOT / 'ps5/release/loader.json').read_text())['patches']:
                        argv += ['--patch', patch]
                else:
                    argv = ['--label', label, '--patch', '10-ack-channel', '--patch',
                            '40-core-mode' if core else '20-iface-test-mode', '--patch', '30-segment-permissions',
                            '--patch', '50-klog-capture', '--patch', '60-reinit']
                for knob in knobs:
                    argv += ['--enable-knob', knob]
                self.assertEqual(bml.main(argv), 0, knobs)
                on = json.loads((ROOT / f'build/ps5loader-{label}/receipt.json').read_text())
                self.assertNotEqual(on['sections']['.text'], receipt['sections']['.text'], knobs)
            with self.assertRaises(SystemExit):  # the two modes both own the hello call
                bml.main(['--label', 'host-test-both', '--patch', '10-ack-channel', '--patch', '20-iface-test-mode',
                          '--patch', '40-core-mode'])
            for bad in (['--patch', '10-ack-channel', '--patch', '40-core-mode', '--patch', '60-reinit',
                         '--patch', '80-session-loop'],                                                       # no session mode
                        ['--patch', '10-ack-channel', '--patch', '40-core-mode', '--patch', '70-session-mode'],  # no reinit
                        ['--patch', '10-ack-channel', '--patch', '20-iface-test-mode', '--patch', '60-reinit',
                         '--patch', '70-session-mode'],                                                      # no core mode
                        ['--patch', '10-ack-channel', '--patch', '40-core-mode', '--patch', '60-reinit',
                         '--patch', '70-session-mode', '--enable-knob', 'PHASE3_ACK_CHANNEL',
                         '--enable-knob', 'PHASE3_CORE_MODE', '--enable-knob', 'PHASE3_REINIT',
                         '--enable-knob', 'PHASE3_SESSION_MODE', '--enable-knob', 'PHASE3_CORE_STAGE=1']):
                with self.assertRaises(SystemExit, msg=bad):
                    bml.main(['--label', 'host-test-bad', *bad])
        finally:
            for path in ROOT.joinpath('build').glob('ps5loader-host-test-*'):
                shutil.rmtree(path, ignore_errors=True)


@unittest.skipUnless((SOURCE / 'SHA256SUMS').is_file(), 'user loader tree not installed on this host')
class AckProtocolHost(unittest.TestCase):
    """The patched loader's real ack code against the real collector."""

    @classmethod
    def setUpClass(cls):
        WORK.mkdir(parents=True, exist_ok=True)
        cls.src = stage('ack', ['00-build-knobs', '10-ack-channel'])

    def build(self, port, accept_ms=15000):
        binary = WORK / f'ack_host_{port}'
        run('cc', '-std=c11', '-D_GNU_SOURCE', '-Wall', '-Werror', '-Wno-unused-function', '-I' + str(self.src), '-I' + str(self.src / 'include'),
            f'-DLOADER_ACK_PORT={port}', f'-DLOADER_ACK_ACCEPT_MS={accept_ms}', '-o', str(binary),
            str(ROOT / 'tests/ps5_loader_ack_host.c'))
        return binary

    def collect(self, mode, silence=30.0, port=None):
        port = port or free_port()
        binary = self.build(port)
        log = WORK / f'ack-{mode}-{port}.log'
        log.unlink(missing_ok=True)
        process = subprocess.Popen([str(binary), mode])
        collector = loader_ack_collector.AckCollector('127.0.0.1', log, port=port, connect_window=10,
                                                      connect_interval=0.1, silence=silence)
        collector.start()
        collector.join(40)
        try:
            process.wait(timeout=15)
        except subprocess.TimeoutExpired:
            process.kill()
        return collector, process, log

    def test_markers_are_durable_and_result_closes_the_run(self):
        collector, process, log = self.collect('ok')
        self.assertEqual(collector.outcome, 'result')
        self.assertEqual(collector.loader_status, 0)
        self.assertEqual(process.returncode, 0)
        names = [m.split()[1] for m in collector.markers]
        self.assertEqual(names, ['profile-preflight', 'bootstrap-pmap', 'bootstrap-plan'])
        text = log.read_text()
        self.assertIn('CONNECTED', text)
        self.assertIn('PHASE3_RESULT status=0', text)

    def test_nonzero_loader_status_is_preserved(self):
        collector, process, _ = self.collect('fail')
        self.assertEqual((collector.outcome, collector.loader_status, process.returncode), ('result', 17, 17))

    def test_eof_without_result_is_not_success(self):
        collector, process, _ = self.collect('eof')
        self.assertEqual(collector.outcome, 'eof')
        self.assertIsNone(collector.loader_status)
        self.assertEqual(process.returncode, 40)

    def test_silence_is_reported_for_the_owned_stop(self):
        collector, process, _ = self.collect('sleep', silence=1.5)
        self.assertEqual(collector.outcome, 'silence')

    def test_loader_without_collector_exits_20_before_any_kernel_access(self):
        port = free_port()
        binary = self.build(port, accept_ms=1500)
        self.assertEqual(subprocess.run([str(binary), 'ok']).returncode, 20)

    def test_vanished_collector_fails_the_gate(self):
        port = free_port()
        binary = self.build(port)
        process = subprocess.Popen([str(binary), 'ok'])
        for _ in range(100):
            try:
                conn = socket.create_connection(('127.0.0.1', port), timeout=2)
                break
            except OSError:
                time.sleep(0.05)
        conn.close()  # connect and vanish before the first marker is acknowledged
        self.assertEqual(process.wait(timeout=20), 30)


@unittest.skipUnless((SOURCE / 'SHA256SUMS').is_file(), 'user loader tree not installed on this host')
class CoreModeHost(unittest.TestCase):
    """Loader patch 40: the REAL ring read-out code against the REAL collector, fake retained image."""

    @classmethod
    def setUpClass(cls):
        WORK.mkdir(parents=True, exist_ok=True)
        cls.src = stage('core', ['00-build-knobs', '10-ack-channel', '40-core-mode'])

    def collect(self, mode):
        port = free_port()
        binary = WORK / f'core_host_{port}'
        run('cc', '-std=c11', '-D_GNU_SOURCE', '-Wall', '-Werror', '-Wno-unused-function', '-I' + str(self.src),
            '-I' + str(self.src / 'include'), f'-DLOADER_ACK_PORT={port}', '-DLOADER_ACK_ACCEPT_MS=15000',
            '-o', str(binary), str(ROOT / 'tests/ps5_loader_core_host.c'))
        log = WORK / f'core-{mode}-{port}.log'
        log.unlink(missing_ok=True)
        process = subprocess.Popen([str(binary), mode])
        collector = loader_ack_collector.AckCollector('127.0.0.1', log, port=port, connect_window=10,
                                                      connect_interval=0.1, silence=30)
        collector.start()
        collector.join(40)
        process.wait(timeout=15)
        return collector, log

    @staticmethod
    def pattern(start, length):
        return bytes(((start + i) * 7 + 3) & 0xff for i in range(length))

    def test_ring_is_read_in_acknowledged_chunks_and_is_byte_exact(self):
        collector, log = self.collect('ok')
        self.assertEqual(collector.outcome, 'result')
        self.assertEqual(len(collector.ring_header), 0x130)
        self.assertEqual(collector.ring_header[:8], (0x0045524F434C4B4C).to_bytes(8, 'little'))
        self.assertEqual([(o, len(c)) for o, c in collector.ring_chunks], [(0x1000, 0x1000), (0x2000, 0x1000), (0x3000, 0x400)])
        self.assertEqual(b''.join(c for _o, c in collector.ring_chunks), self.pattern(0x1000, 0x2400))
        self.assertTrue(collector.markers[-1].startswith('PHASE3_ACK ring-done'))
        self.assertIn('ring off=0000000000001000 len=1000 ', log.read_text())  # durable raw lines

    def test_bad_magic_sends_the_header_only(self):
        collector, _ = self.collect('badmagic')
        self.assertEqual(collector.outcome, 'result')
        self.assertEqual(len(collector.ring_header), 0x130)
        self.assertEqual(collector.ring_chunks, [])
        self.assertTrue(any('ring-bad-magic' in m for m in collector.markers))

    def test_out_of_bounds_or_oversized_ring_is_refused(self):
        for mode in ('bounds', 'big'):
            collector, _ = self.collect(mode)
            self.assertEqual(collector.ring_chunks, [], mode)
            self.assertTrue(any('ring-bounds' in m for m in collector.markers), mode)

    def test_read_failure_mid_ring_keeps_what_was_read_and_reports_it(self):
        collector, _ = self.collect('copyfail')
        self.assertEqual(collector.outcome, 'result')
        self.assertEqual(len(collector.ring_chunks), 2)
        self.assertTrue(any('ring-read-failed' in m for m in collector.markers))

    def test_data_base_is_checked_read_only_before_the_core_runs(self):
        collector, _ = self.collect('ok')
        marks = {m.split()[1]: m for m in collector.markers if m.startswith('PHASE3_ACK core-data-')}
        self.assertEqual(sorted(marks), ['core-data-hz', 'core-data-mp-ncpus', 'core-data-ticks'])
        self.assertIn('a=00000000000003e8', marks['core-data-hz'])
        self.assertIn('a=0000000000000010', marks['core-data-mp-ncpus'])
        self.assertIn('a=0000000001234567', marks['core-data-ticks'])
        self.assertTrue(all('b=0000000000000000' in m for m in marks.values()))

    def test_unreadable_data_base_aborts_before_any_ring_or_core_step(self):
        collector, _ = self.collect('datafail')
        self.assertTrue(any('core-data-base-unreadable' in m for m in collector.markers))
        self.assertFalse(collector.ring_header)
        self.assertFalse(any('core-image' in m or 'core-ring-location' in m for m in collector.markers))

    def test_header_offsets_match_the_core_abi_when_the_core_layout_header_exists(self):
        layout = ROOT / 'ps5/core_ring_layout.h'
        if not layout.is_file():
            self.skipTest('ps5/core_ring_layout.h not shipped yet')
        text = layout.read_text()
        for needle in ('0xc0', '0xc8', '0x130'):
            self.assertIn(needle, text.lower())


@unittest.skipUnless((SOURCE / 'SHA256SUMS').is_file(), 'user loader tree not installed on this host')
class KlogCaptureHost(unittest.TestCase):
    """Loader patch 50: the REAL bounded /dev/klog reader against a fake device and the real collector."""

    @classmethod
    def setUpClass(cls):
        WORK.mkdir(parents=True, exist_ok=True)
        cls.src = stage('klog', ['00-build-knobs', '10-ack-channel', '50-klog-capture'])

    def collect(self, device, extra=()):
        port = free_port()
        binary = WORK / f'klog_host_{port}'
        run('cc', '-std=c11', '-D_GNU_SOURCE', '-Wall', '-Werror', '-Wno-unused-function', '-I' + str(self.src),
            '-I' + str(self.src / 'include'), f'-DLOADER_ACK_PORT={port}', '-DLOADER_ACK_ACCEPT_MS=15000',
            '-DPHASE3_KLOG_CAPTURE', f'-DPHASE3_KLOG_PATH="{device}"', *extra, '-o', str(binary),
            str(ROOT / 'tests/ps5_loader_klog_host.c'))
        log = WORK / f'klog-{port}.log'
        log.unlink(missing_ok=True)
        process = subprocess.Popen([str(binary)])
        collector = loader_ack_collector.AckCollector('127.0.0.1', log, port=port, connect_window=10,
                                                      connect_interval=0.1, silence=30)
        collector.start()
        collector.join(40)
        process.wait(timeout=15)
        return collector

    def test_device_contents_arrive_before_and_after_in_acknowledged_chunks(self):
        device = WORK / 'fake-klog.bin'
        data = os.urandom(0x2800)
        device.write_bytes(data)
        collector = self.collect(device)
        self.assertEqual(collector.outcome, 'result')
        for tag in ('klog-pre', 'klog-post'):
            self.assertEqual([(o, len(c)) for o, c in collector.klog[tag]],
                             [(0, 0x1000), (0x1000, 0x1000), (0x2000, 0x800)], tag)
            self.assertEqual(b''.join(c for _o, c in collector.klog[tag]), data, tag)
        self.assertTrue(any(m.startswith('PHASE3_ACK klog-pre-done a=0000000000002800 b=0000000000000003')
                            for m in collector.markers))

    def test_the_byte_cap_bounds_the_capture(self):
        device = WORK / 'fake-klog-big.bin'
        device.write_bytes(os.urandom(0x6000))
        collector = self.collect(device, ['-DPHASE3_KLOG_MAX_BYTES=0x1800U'])
        self.assertEqual(sum(len(c) for _o, c in collector.klog['klog-pre']), 0x1800)

    def test_missing_device_is_reported_not_fatal(self):
        collector = self.collect(WORK / 'no-such-klog-device')
        self.assertEqual(collector.outcome, 'result')
        self.assertTrue(any('klog-pre-open-failed a=0000000000000002' in m for m in collector.markers))

    def test_an_empty_live_device_does_not_block(self):
        fifo = WORK / 'fake-klog.fifo'
        fifo.unlink(missing_ok=True)
        os.mkfifo(fifo)
        keep = os.open(fifo, os.O_RDWR)   # a writer exists and sends nothing: a blocking read would hang
        try:
            started = time.monotonic()
            collector = self.collect(fifo)
            self.assertLess(time.monotonic() - started, 20)
            self.assertEqual(collector.outcome, 'result')
            self.assertEqual(collector.klog['klog-pre'], [])
            self.assertTrue(any('klog-pre-done a=0000000000000000' in m for m in collector.markers))
        finally:
            os.close(keep)


@unittest.skipUnless((SOURCE / 'SHA256SUMS').is_file(), 'user loader tree not installed on this host')
class ReinitHost(unittest.TestCase):
    """Loader patch 60: router machine code EXECUTED on the host, and the REAL re-init orchestration against a fake kernel."""

    @classmethod
    def setUpClass(cls):
        WORK.mkdir(parents=True, exist_ok=True)
        cls.src = stage('reinit', ['00-build-knobs', '10-ack-channel', '60-reinit'])

    def compile(self, name, test, include=None, extra=()):
        include = include or self.src
        binary = WORK / name
        run('cc', '-std=gnu11', '-D_GNU_SOURCE', '-DPHASE3_REINIT', '-Wall', '-Wextra', '-Werror', '-Wno-unused-function',
            '-I' + str(include / 'include'), '-I' + str(self.src / 'include'), '-o', str(binary), str(ROOT / test),
            str(self.src / 'phase2_router1060.c'), str(self.src / 'phase3_module1060.c'),
            str(self.src / 'firmware_profile1060.c'), *extra)
        return binary

    def test_router_machine_code_runs_correctly_on_the_host(self):
        out = run(str(self.compile('router_host', 'tests/ps5_loader_router_host.c'))).stdout
        self.assertIn('router-host: PASS', out)

    def test_reinit_orchestration_passes_scenarios_and_the_kill_sweep(self):
        out = run(str(self.compile('reinit_host', 'tests/ps5_loader_reinit_host.c'))).stdout
        self.assertIn('reinit-host: PASS', out)

    def test_the_tests_fail_when_a_safety_rule_is_removed(self):
        header = (self.src / 'include/loader_reinit1060.h').read_text()
        mutations = {
            'no drain': ('if (o->landings(o->ctx, 0) || reinit_drain(o, e)) {', 'if (o->landings(o->ctx, 0)) {'),
            'any FINI result accepted': ('fini.rax == PHASE3_FINI_RESULT', '1'),
            'no landing restore before overwrite': ('if (o->landings(o->ctx, 0) || reinit_drain(o, e)) {',
                                                    'if (reinit_drain(o, e)) {'),
            'image not wiped': ('static const uint8_t zero[0x1000];\n  for (uint64_t at = 0; at < blob->header.image_size;) {',
                                'static const uint8_t zero[0x1000];\n  for (uint64_t at = 1; at < 1;) {'),
            'ebusy overwrites': ('if (!issued || (fini.carry && fini.rax == PHASE3_EBUSY)) {',
                                 'if (0) {'),
            'leaves not restored': ('if (o->landings(o->ctx, 0) || o->leaves(o->ctx, 0))', 'if (o->landings(o->ctx, 0))'),
        }
        for name, (old, new) in mutations.items():
            self.assertIn(old, header, name)
            mutant = WORK / 'reinit-mutant'
            if mutant.exists():
                shutil.rmtree(mutant)
            (mutant / 'include').mkdir(parents=True)
            (mutant / 'include/loader_reinit1060.h').write_text(header.replace(old, new, 1))
            binary = self.compile('reinit_mutant', 'tests/ps5_loader_reinit_host.c', include=mutant)
            done = subprocess.run([str(binary)], capture_output=True, text=True)
            self.assertNotEqual(done.returncode, 0, f'mutation survived: {name}')


@unittest.skipUnless((SOURCE / 'SHA256SUMS').is_file(), 'user loader tree not installed on this host')
class SessionHost(unittest.TestCase):
    """Loader patch 70: the REAL config parser against the Python mirror."""

    @classmethod
    def setUpClass(cls):
        WORK.mkdir(parents=True, exist_ok=True)
        cls.src = stage('session', ['00-build-knobs', '10-ack-channel', '40-core-mode', '60-reinit', '70-session-mode',
                                    '80-session-loop', '98-core-stage3', '99-session-syscall'])

    def test_dead_attachment_recovery_only_for_a_live_router_with_one_stale_attachment(self):
        src = stage('dead', ['00-build-knobs', '10-ack-channel', '40-core-mode', '60-reinit', '70-session-mode', '80-session-loop',
                             '95-unquarantine', '96-dead-attachment', '98-core-stage3', '99-session-syscall'])
        text = (src / 'loader_reinit1060.inc').read_text()
        self.assertIn('g.state == PHASE2_ROUTER_QUARANTINED ||\n      (g.state == PHASE2_ROUTER_LIVE && g.attachment_count == 1 && g.attached_proc && !g.inflight && !g.quarantined)', text)
        # the recovery body (allproc walk: the attached process must be gone or off the clone vector) is the unchanged quarantine one
        self.assertIn('unquarantine-attached-proc', text)
        self.assertIn('why = 4;                       /* the attached process is alive and still on the module', text)

    def test_bootstrap_harden_landing_decodes_and_skips_identical_stores(self):
        """Patch 93: the sync landing passes kernel_pmap in rdi (decoded with capstone from the bytes the C code builds) and unchanged PTE entries are not rewritten."""
        import struct
        import capstone
        src = stage('harden', ['00-build-knobs', '10-ack-channel', '97-sync-before-marker', '93-bootstrap-harden'])
        text = (src / 'loader_bootstrap1060.inc').read_text()
        self.assertIn('#ifdef PHASE3_BOOTSTRAP_HARDEN', text)
        self.assertIn('if (changes[i].original == changes[i].requested)\n      continue;', text)
        # byte layout exactly as the C code writes it: movabs rdi,K ; movabs rax,T ; jmp rax ; int3 padding up to 32
        kpmap, target = 0xfffff3ef00112233, 0xffffffffc2f08ef0
        landing = bytearray(b'\xcc' * 32)
        landing[0:2] = b'\x48\xbf'; landing[2:10] = struct.pack('<Q', kpmap)
        landing[10:12] = b'\x48\xb8'; landing[12:20] = struct.pack('<Q', target)
        landing[20:22] = b'\xff\xe0'
        for needle in ('installed_landing[1] = 0xbf;', 'memcpy(installed_landing + 2, &kernel_pmap_arg', 'installed_landing[10] = 0x48;',
                       'installed_landing[11] = 0xb8;', 'memcpy(installed_landing + 12, &sync_targets[i]', 'installed_landing[20] = 0xff;', 'installed_landing[21] = 0xe0;'):
            self.assertIn(needle, text)
        md = capstone.Cs(capstone.CS_ARCH_X86, capstone.CS_MODE_64)
        decoded = [(i.mnemonic, i.op_str) for i in md.disasm(bytes(landing[:22]), 0)]
        self.assertEqual(decoded, [('movabs', f'rdi, {kpmap:#x}'), ('movabs', f'rax, {target:#x}'), ('jmp', 'rax')])

    @staticmethod
    def _vis_text(text):
        import re
        return re.search(r'static size_t build_visibility_handler\(.*?\n}\n', text, re.S).group(0)

    SYNC_PMAP_PATCHES = ['00-build-knobs', '10-ack-channel', '30-segment-permissions', '40-core-mode', '60-reinit', '70-session-mode', '80-session-loop',
                         '89-ml-lib', '90-cfi-diag', '93-bootstrap-harden', '94-prev-ring', '95-unquarantine', '96-dead-attachment', '97-sync-before-marker',
                         '98-core-stage3', '99-session-syscall', '92-sync-pmap-arg']

    def _sync_handlers(self, src, knob):
        """Compile the REAL build_visibility_handler / build_permission_handler text of the staged loader with stubs for their environment and return the bytes
        each emits (with or without -DPHASE3_SYNC_PMAP)."""
        import re
        p3 = (src / 'phase3_runtime1060.c').read_text()
        rs = (src / 'loader_runtime_support1060.inc').read_text()
        vis = re.search(r'(#ifdef PHASE3_SYNC_PMAP\nstatic size_t build_visibility_handler\(uint8_t out\[TEMP_HANDLER_MAX\],uint64_t kpmap\)\{\n#else\n)?static size_t build_visibility_handler\(.*?\n}\n', p3, re.S).group(0)
        perm = re.search(r'static size_t build_permission_handler\(.*?\n}\n', rs, re.S).group(0)
        harness = (
            '#include <stdint.h>\n#include <stdio.h>\n#include <string.h>\n#include <stddef.h>\n'
            '#define TEMP_HANDLER_MAX 192U\n#define KERNEL_ADDRESS_TEXT_BASE 0xffffffff82200000ULL\n'
            'static struct { uint64_t all_core_guest_tlb_offset, all_core_instruction_offset; uint32_t thread_retval0_offset; } g_fw1060_profile = {0x8e2ef0, 0x8e3140, 0x400};\n'
            'static size_t append(uint8_t *out, size_t at, const void *b, size_t n) { memcpy(out + at, b, n); return at + n; }\n'
            + vis + perm +
            'static void dump(const char *name, size_t n, const uint8_t *b) { printf("%s ", name); for (size_t i = 0; i < n; i++) printf("%02x", b[i]); printf("\\n"); }\n'
            '#ifdef PHASE3_SYNC_PMAP\n#define KP , 0xfffff3ef00112233ULL\n#else\n#define KP\n#endif\n'
            'int main(void) { uint8_t a[192] = {0}, b[192] = {0}; size_t na = build_visibility_handler(a KP), nb = build_permission_handler(b, 0x1111, 0x2222 KP);\n'
            ' dump("vis", na, a); dump("perm", nb, b); return 0; }\n')
        c = WORK / f'sync_pmap_{knob}.c'
        c.write_text(harness)
        binary = WORK / f'sync_pmap_{knob}'
        flags = ['-DPHASE3_SYNC_PMAP'] if knob == 'on' else []
        run('cc', '-std=gnu11', '-Wall', '-Wextra', '-Werror', '-Wno-unused-function', '-Wno-unused-variable', *flags, '-o', str(binary), str(c))
        out = {}
        for line in run(str(binary)).stdout.splitlines():
            name, hexstr = line.split()
            out[name] = bytes.fromhex(hexstr)
        return out

    def test_sync_handlers_pass_kernel_pmap_not_the_thread_to_pmap_invalidate_all(self):
        """Patch 92 (the root cause of the loader's all-core-sync freezes, ps5/open-issue-bootstrap-repeat-freeze.md): both temporary-route handlers entered with rdi = td
        used to call 0x8e2ef0 = pmap_invalidate_all(pmap_t) with that td; with the knob the call gets the real kernel_pmap. Decoded with capstone from the bytes the REAL C
        builders emit."""
        import capstone
        src = stage('syncpmap', self.SYNC_PMAP_PATCHES)
        kpmap = 0xfffff3ef00112233
        tlb, insn = 0xffffffff82200000 + 0x8e2ef0, 0xffffffff82200000 + 0x8e3140
        md = capstone.Cs(capstone.CS_ARCH_X86, capstone.CS_MODE_64)

        def rdi_at_calls(code):
            """Symbolic rdi/rax over the straight-line handler: the value of rdi at each `call rax` and the rax target."""
            rdi, rax, rbx, calls = 'rdi_in', None, None, []
            for i in md.disasm(code, 0):
                m, o = i.mnemonic, i.op_str
                if m == 'push':
                    continue
                if m == 'mov' and o == 'rbx, rdi':
                    rbx = rdi
                elif m == 'mov' and o == 'rdi, rbx':
                    rdi = rbx
                elif m == 'movabs' and o.startswith('rdi, '):
                    rdi = int(o[5:], 16)
                elif m == 'movabs' and o.startswith('rax, '):
                    rax = int(o[5:], 16)
                elif m == 'call' and o == 'rax':
                    calls.append((rax, rdi))
            return calls

        off = self._sync_handlers(src, 'off')
        on = self._sync_handlers(src, 'on')
        for name in ('vis', 'perm'):
            self.assertEqual(rdi_at_calls(off[name]), [(tlb, 'rdi_in'), (insn, 'rdi_in')], f'{name}: the stock bytes pass the thread (the bug this test documents)')
            self.assertEqual(rdi_at_calls(on[name]), [(tlb, kpmap), (insn, 'rdi_in')], f'{name}: kernel_pmap must reach pmap_invalidate_all')
            self.assertLessEqual(len(on[name]), 192)
        # the knob only changes these handlers: the visibility handler grows by exactly 7 bytes (mov rdi,rbx 3 -> movabs rdi,imm64 10)
        self.assertEqual(len(on['vis']) - len(off['vis']), 7)
        # a mutant that keeps the stale `mov rdi, rbx` is caught by the decode above
        mutant = on['vis'].replace(b'\x48\xbf' + struct.pack('<Q', kpmap), b'\x48\x89\xdf' + b'\x90' * 7, 1)
        self.assertNotEqual(rdi_at_calls(mutant), [(tlb, kpmap), (insn, 'rdi_in')])
        # the callers refuse a handler that could not be built (no kernel_pmap): never run stale bytes
        p3 = (src / 'phase3_runtime1060.c').read_text()
        self.assertEqual(p3.count('p3phase(client,"visibility-handler-built",handler_size,pmap)||!handler_size)goto rollback;'), 1)
        self.assertIn('if(!handler_size){route.quarantined=1;}else', p3)
        self.assertEqual(p3.count('build_visibility_handler(handler,pmap)'), 2)
        reinit = (src / 'loader_reinit1060.inc').read_text()
        self.assertIn('build_visibility_handler(handler, rp->pmap);\n  if (!size)\n    return -1;', reinit)
        # the pmap is resolved ONCE, before the temporary route is live: the builders never read the kernel themselves
        self.assertNotIn('resolve_kernel_pmap', self._vis_text(p3))

    def test_c_grammar_test_passes(self):
        binary = WORK / 'session_host'
        run('cc', '-std=gnu11', '-Wall', '-Wextra', '-Werror', '-Wno-unused-function', '-I' + str(self.src / 'include'),
            '-o', str(binary), str(ROOT / 'tests/ps5_loader_session_host.c'))
        self.assertIn('session-host: PASS', run(str(binary)).stdout)

    def test_python_mirror_accepts_and_refuses_exactly_what_the_c_parser_does(self):
        binary = WORK / 'session_cli'
        run('cc', '-std=gnu11', '-Wall', '-Wextra', '-Werror', '-Wno-unused-function', '-I' + str(self.src / 'include'),
            '-o', str(binary), str(ROOT / 'tests/ps5_loader_session_cli.c'))
        digest = hashlib.sha256(b'x').hexdigest()
        valid = [loader_session.spec_to_text(s, digest) for s in ('iface', 'core:0', 'core:1', 'core:2', 'core:4:mib=64', 'core:5:mib=4095:bind=1:prepare=1', 'core:4:mib=64:noreap=1', 'core:3:mib=64:memproj=1:ramtest=1', 'core:2:blkprobe=1', 'core:6:rung=100', 'core:none', 'core:3:mib=64:memproj=1:linger=1:route=1:attach=1',
                                                    'core:3:mib=512:keep=1:cpus=all', 'core:4:cpus=game',
                                                    'sys:210:4:32', 'sys:210:4:32:20000000', 'sys:923:65535:4096',
                                                    'core:2:attach=1:drv=210.4.32.20000000/210.12.56.38000000', 'core:2:drv=1.0.0', 'core:3:drv=210.4.4.01020304/20.0.8/210.15.0/923.65535.4096')]
        samples = list(valid)
        for text in valid:
            samples += [text[:-1], text + '\n', text.replace(' ', '  ', 1), text.upper(), text.replace('digest', 'Digest'),
                        text[:-2], text[:-2] + 'g\n', text.replace('mode=', 'mode= '), ' ' + text, text.rstrip('\n') + '\r\n',
                        text[:10] + '\x00' + text[11:], text[:12] + '\t' + text[13:], text * 2]
            samples += [text[:n] for n in range(0, len(text), 7)]
        samples += ['mode=end\n', 'mode=end', 'mode=end\n\n', 'mode=end \n', 'mode=end digest=' + digest + '\n', 'mode=End\n', 'mode=en\n',
                    '', '\n', 'mode=hello digest=' + digest + '\n', 'mode=core stage=7 digest=' + digest + '\n',
                    'mode=core stage=-1 digest=' + digest + '\n', 'mode=core stage=1 digest=' + digest.upper() + '\n',
                    'mode=iface digest=' + digest + 'ab\n', 'a' * 300 + '\n']
        samples += [f'mode=core stage={stage} cpus={cpus} digest={digest}\n'
                    for stage, cpus in ((2, 'all'), (5, 'game'), (3, '13'), (3, 'ALL'), (4, ''))]
        samples += [f'mode=core stage=3 ncpus=4 digest={digest}\n']
        for text in samples:
            c = subprocess.run([str(binary)], input=text.encode('latin-1', 'replace'), capture_output=True, check=True)
            c_out = c.stdout.decode().strip()
            try:
                parsed = loader_session.parse(text)
                py = f"ok {parsed['mode']} {parsed['stage'] if parsed['stage'] is not None else '-'} {parsed['digest'] or '-'}"
                if parsed['mode'] == 'core':
                    items = parsed['drv'].split('/') if parsed.get('drv') else []
                    py += f' drv={len(items)}' + ''.join(' ' + '.'.join([i.split('.')[0], i.split('.')[1], i.split('.')[2], str(len(i.split('.')[3]) // 2 if len(i.split('.')) > 3 else 0)]) for i in items)
                if parsed['mode'] == 'sys':
                    py += f" {parsed['call']} {parsed['op']} {parsed['buf']} {len(parsed['init'] or '') // 2}"
            except ValueError:
                py = 'bad'
            self.assertEqual(c_out, py, repr(text))
        self.assertEqual(sum(1 for text in samples if text in valid), len(valid))
        self.assertEqual(loader_session.parse('mode=end\n')['mode'], 'end')

    def test_spec_to_text_refuses_unknown_specs(self):
        digest = '0' * 64
        for spec in ('', 'iface ', 'core', 'core:7', 'core:none:keep=1', 'core:5:rung=100', 'core:3:mib=4097', 'core:3:keep=2', 'core:None', 'hello', 'CORE:1'):
            with self.assertRaises(ValueError):
                loader_session.spec_to_text(spec, digest)
        with self.assertRaises(ValueError):
            loader_session.spec_to_text('iface', 'A' * 64)
        self.assertEqual(loader_session.spec_to_text('end', None), 'mode=end\n')


class FakeFtp(socketserver.ThreadingTCPServer):
    allow_reuse_address = True
    daemon_threads = True

    def __init__(self, files, log):
        super().__init__(('127.0.0.1', 0), FakeFtpHandler)
        self.files, self.log = files, log
        self.truncate_stores = False
        self.no_size = False


class FakeFtpHandler(socketserver.StreamRequestHandler):
    def reply(self, text):
        self.wfile.write(text.encode() + b'\r\n')

    def handle(self):
        server, data_listener = self.server, None
        self.reply('220 fake ftp')
        for raw in self.rfile:
            line = raw.decode().strip()
            command, _, arg = line.partition(' ')
            command = command.upper()
            server.log.append(command + (' ' + arg if command in ('STOR', 'RETR', 'MKD', 'SIZE') else ''))
            if command == 'USER':
                self.reply('331 ok')
            elif command == 'PASS':
                self.reply('230 ok')
            elif command == 'TYPE':
                self.reply('200 ok')
            elif command == 'MKD':
                self.reply('257 created')
            elif command == 'SIZE':
                if server.no_size or arg not in server.files:
                    self.reply('550 no size')
                else:
                    self.reply(f'213 {len(server.files[arg])}')
            elif command == 'PASV':
                data_listener = socket.socket()
                data_listener.bind(('127.0.0.1', 0))
                data_listener.listen(1)
                port = data_listener.getsockname()[1]
                self.reply(f'227 Entering Passive Mode (127,0,0,1,{port >> 8},{port & 255})')
            elif command in ('STOR', 'RETR'):
                self.reply('150 go')
                conn, _ = data_listener.accept()
                with conn:
                    if command == 'STOR':
                        buffer = b''
                        while True:
                            chunk = conn.recv(65536)
                            if not chunk:
                                break
                            buffer += chunk
                        server.files[arg] = buffer[:-1] if (server.truncate_stores is True or (
                            server.truncate_stores and arg in server.truncate_stores)) else buffer
                    else:
                        conn.sendall(server.files[arg])
                data_listener.close()
                self.reply('226 done')
            elif command == 'QUIT':
                self.reply('221 bye')
                return
            else:
                self.reply('502 unsupported')


class FakeConsole:
    """Payload Manager + FTP on 127.0.0.1; launching starts the host ack program as a 'module_loader' process."""

    def __init__(self, base_count=80, loader_binary=None, loader_mode='ok', extra=(), after_launch=()):
        self.base_count, self.extra, self.after_launch = base_count, list(extra), list(after_launch)
        self.files, self.ftp_log, self.http_log = {}, [], []
        self.loader_binary, self.loader_mode, self.loader = loader_binary, loader_mode, None
        self.ftp = FakeFtp(self.files, self.ftp_log)
        owner = self

        class Handler(http.server.BaseHTTPRequestHandler):
            def log_message(self, *args):
                pass

            def respond(self, text, status=200):
                body = text.encode()
                self.send_response(status)
                self.send_header('Content-Length', str(len(body)))
                self.end_headers()
                self.wfile.write(body)

            def do_GET(self):
                owner.http_log.append('GET ' + self.path)
                if self.path == '/processes_list':
                    self.respond(json.dumps({'processes': owner.processes()}))
                else:
                    self.respond('not found', 404)

            def do_POST(self):
                owner.http_log.append('POST ' + self.path)
                if self.path == '/loadpayload:' + console.LOADER_ELF_PATH and console.LOADER_ELF_PATH in owner.files:
                    if owner.loader_binary:
                        owner.loader = subprocess.Popen([str(owner.loader_binary), owner.loader_mode])
                    owner.extra.extend(owner.after_launch)  # processes the run leaves behind
                    self.respond('OK')
                else:
                    self.respond('unknown payload', 404)

        self.http = http.server.ThreadingHTTPServer(('127.0.0.1', 0), Handler)
        self.http.daemon_threads = True
        for server in (self.ftp, self.http):
            threading.Thread(target=server.serve_forever, daemon=True).start()

    def processes(self):
        rows = [{'pid': 100 + i, 'name': f'SceProc{i}'} for i in range(self.base_count)]
        rows += self.extra
        if self.loader is not None and self.loader.poll() is None:
            rows.append({'pid': self.loader.pid, 'name': 'module_loader.elf'})
        return rows

    def close(self):
        for server in (self.ftp, self.http):
            server.shutdown()
            server.server_close()
        if self.loader is not None and self.loader.poll() is None:
            self.loader.kill()


class ConsoleDeployBase(unittest.TestCase):
    def setUp(self):
        WORK.mkdir(parents=True, exist_ok=True)
        self.tmp = WORK / f'run-{self._testMethodName}'
        if self.tmp.exists():
            shutil.rmtree(self.tmp)
        self.tmp.mkdir(parents=True)
        self.elf = b'\x7fELF fake loader ' + os.urandom(64)
        self.elf_path = self.tmp / 'module_loader.elf'
        self.elf_path.write_bytes(self.elf)
        self.elf_sha = hashlib.sha256(self.elf).hexdigest()
        self.blob = self.hello_blob()
        self.blob_path = self.tmp / 'phase3_hello.blob'
        self.blob_path.write_bytes(self.blob)
        self.blob_sha = hashlib.sha256(self.blob).hexdigest()
        self.safe = self.tmp / 'loader-safe.json'
        self.write_safe({self.elf_sha: {'blobs': [self.blob_sha], 'source_state': 'test-state'}})
        self.write_baseline({'idle_process_counts': [80, 81], 'resident': {}, 'confirmed_by': 'unit-test'})
        for target, value in (('RECEIPTS', self.tmp / 'receipts.json'), ('LAST_LAUNCH', self.tmp / 'last.json'),
                              ('LOADER_BASELINE', self.tmp / 'baseline-loader.json')):
            patcher = mock.patch.object(console, target, value)
            patcher.start()
            self.addCleanup(patcher.stop)
        self.consoles = []
        self.addCleanup(lambda: [c.close() for c in self.consoles])

    def write_safe(self, data):
        self.safe.write_text(json.dumps(data))

    def write_baseline(self, data):
        (self.tmp / 'baseline-loader.json').write_text(json.dumps(data))

    @staticmethod
    def hello_blob():
        pristine = WORK / 'pristine/phase3_hello.blob'
        if not pristine.is_file():
            data = bytearray(0x2000)
            data[:128] = struct.pack('<8sHHIQQQQIIQQQQQ32s', b'PS5BLB1\0', 1, 1, 128, len(data), len(data), 0, loader_blob.table_id_tag(), 1, 2,
                                     128, 176, 0, 0, 16, bytes(32))
            data[128:172] = struct.pack('<QQQQQI', 0x1000, 0, 0x1000, 0x2000 - 0x1000, 16, 5)
            data[176:208] = struct.pack('<IHHII', 500, 0, 0, 1, 1) + struct.pack('<IHHII', 504, 0, 0, 2, 2)
            data[96:128] = loader_blob.blob_digest(bytes(data))
            return bytes(data)
        data = bytearray(pristine.read_bytes())
        struct.pack_into('<Q', data, 40, loader_blob.table_id_tag())
        data[96:128] = loader_blob.blob_digest(data)
        return bytes(data)

    def console(self, **kwargs):
        fake = FakeConsole(**kwargs)
        self.consoles.append(fake)
        env = mock.patch.dict(os.environ, {'PS5_HOST': '127.0.0.1', 'PLDMGR_PORT': str(fake.http.server_address[1])})
        env.start()
        self.addCleanup(env.stop)
        patcher = mock.patch.object(console, 'LOADER_FTP_PORT', fake.ftp.server_address[1])
        patcher.start()
        self.addCleanup(patcher.stop)
        return fake


class ConsoleDeployGates(ConsoleDeployBase):
    def deploy(self):
        console.Client().upload_loader(self.elf_path, self.blob_path, self.safe)

    def test_happy_path_uploads_both_files_to_the_users_paths_then_launches(self):
        fake = self.console()
        client = console.Client()
        client.upload_loader(self.elf_path, self.blob_path, self.safe)
        self.assertEqual(fake.files[console.LOADER_BLOB_PATH], self.blob)
        self.assertEqual(fake.files[console.LOADER_ELF_PATH], self.elf)
        self.assertIn('MKD /data', ' '.join(fake.ftp_log))
        self.assertIn('MKD /data/module-loader', fake.ftp_log)
        self.assertIn('MKD /data/pldmgr/payloads/module_loader', fake.ftp_log)
        client.launch_loader(self.safe)
        self.assertIn('POST /loadpayload:/data/pldmgr/payloads/module_loader/module_loader.elf', fake.http_log)
        self.assertTrue(console.LAST_LAUNCH.is_file())
        self.assertEqual(json.loads(console.LAST_LAUNCH.read_text())['sha256'], self.elf_sha)

    def test_closed_ftp_launches_only_the_users_ftpsrv_after_the_idle_gate(self):
        self.console()
        client = console.Client()
        launched, real = [], client.request

        def request(path, **kwargs):
            if path == '/list_payloads':
                return json.dumps({'payloads': [console.FTPSRV_PATH, console.LOADER_ELF_PATH]})
            if path.startswith('/loadpayload:'):
                launched.append(path)
                return 'OK'
            return real(path, **kwargs)
        ready = iter([False, False, True])
        with mock.patch.object(client, 'request', request), mock.patch.object(client, 'ftp_ready', lambda timeout=3: next(ready)), \
                mock.patch('time.sleep'):
            self.assertEqual(client.ensure_ftp(), 'launched')
        self.assertEqual(launched, ['/loadpayload:' + console.FTPSRV_PATH])
        with mock.patch.object(client, 'ftp_ready', lambda timeout=3: True):
            self.assertEqual(client.ensure_ftp(), 'up')          # open port: nothing is launched
        self.assertEqual(len(launched), 1)

    @unittest.skip('process-baseline gate removed on the user\'s order: the only launch condition is a working FTP session')
    def test_ftpsrv_is_not_launched_when_the_console_is_not_idle_or_it_is_not_installed(self):
        for kwargs, payloads in ((dict(base_count=70), [console.FTPSRV_PATH]), ({}, [console.LOADER_ELF_PATH])):
            with self.subTest(kwargs=kwargs):
                self.console(**kwargs)
                client = console.Client()
                launched, real = [], client.request

                def request(path, **kw):
                    if path == '/list_payloads':
                        return json.dumps({'payloads': payloads})
                    if path.startswith('/loadpayload:'):
                        launched.append(path)
                        return 'OK'
                    return real(path, **kw)
                with mock.patch.object(client, 'request', request), mock.patch.object(client, 'ftp_ready', lambda timeout=3: False):
                    with self.assertRaises(console.ConsoleError):
                        client.ensure_ftp()
                self.assertEqual(launched, [])

    @unittest.skip('process-baseline gate removed on the user\'s order: the only launch condition is a working FTP session')
    def test_resident_ftpsrv_companion_shifts_the_idle_count_but_other_extras_still_refuse(self):
        baseline = ([82, 83], {'payload.elf': 1})
        base = [{'pid': i, 'name': f'p{i}'} for i in range(81)] + [{'pid': 85, 'name': 'payload.elf'}]
        companions = {'ftpsrv-ps5.elf': 1}
        with_ftp = base + [{'pid': 90, 'name': 'ftpsrv-ps5.elf'}]
        self.assertIsNone(console.loader_baseline_problem(base, baseline, companions))
        self.assertIsNone(console.loader_baseline_problem(with_ftp, baseline, companions))
        self.assertIsNone(console.loader_baseline_problem(with_ftp + [{'pid': 91, 'name': 'SceNKWebProcess'}], baseline, companions))
        self.assertIsNotNone(console.loader_baseline_problem(with_ftp + [{'pid': 92, 'name': 'ftpsrv-ps5.elf'}], baseline, companions))
        self.assertIsNotNone(console.loader_baseline_problem(with_ftp + [{'pid': 93, 'name': 'module_loader.elf'}], baseline, companions))
        self.assertIsNotNone(console.loader_baseline_problem(with_ftp + [{'pid': 91, 'name': 'x'}, {'pid': 94, 'name': 'y'}], baseline, companions))

    @unittest.skip('process-baseline gate removed on the user\'s order: the only launch condition is a working FTP session')
    def test_every_refusal_happens_before_any_upload_or_launch(self):
        cases = {
            'baseline-low': dict(base_count=70),
            'baseline-high': dict(base_count=82),
            'payload-running': dict(extra=[{'pid': 9, 'name': 'linux-6.12.0+'}]),
            'loader-running': dict(extra=[{'pid': 9, 'name': 'module_loader.elf'}]),
            'lklfb-running': dict(extra=[{'pid': 9, 'name': 'lklfb-ubuntu.elf'}]),
        }
        for name, kwargs in cases.items():
            with self.subTest(name):
                fake = self.console(**kwargs)
                with self.assertRaises(console.ConsoleError):
                    self.deploy()
                with self.assertRaises(console.ConsoleError):
                    console.Client().launch_loader(self.safe)
                self.assertEqual([c for c in fake.ftp_log if c.startswith(('STOR', 'MKD'))], [], name)
                self.assertEqual([c for c in fake.http_log if c.startswith('POST')], [], name)
        self.assertEqual(console.Client().owned, {})

    @unittest.skip('process-baseline gate removed on the user\'s order: the only launch condition is a working FTP session')
    def test_baseline_81_is_idle(self):
        self.console(base_count=81)
        self.deploy()

    @unittest.skip('process-baseline gate removed on the user\'s order: the only launch condition is a working FTP session')
    def test_unconfirmed_baseline_refuses_everything(self):
        fake = self.console()
        self.write_baseline({'idle_process_counts': [80, 81], 'resident': {}, 'confirmed_by': ''})
        with self.assertRaisesRegex(console.ConsoleError, 'not confirmed'):
            self.deploy()
        self.assertEqual(fake.ftp_log, [])

    @unittest.skip('process-baseline gate removed on the user\'s order: the only launch condition is a working FTP session')
    def test_resident_hypervisor_payload_is_part_of_the_baseline(self):
        # the observed real console: 82 processes including one resident payload.elf daemon
        self.write_baseline({'idle_process_counts': [82, 83], 'resident': {'payload.elf': 1},
                             'confirmed_by': 'unit-test'})
        resident = {'pid': 85, 'name': 'payload.elf'}
        fake = self.console(base_count=81, extra=[resident])
        self.deploy()
        self.assertIn(console.LOADER_ELF_PATH, fake.files)
        for name, kwargs in {'second-payload': dict(base_count=80, extra=[resident, {'pid': 86, 'name': 'payload.elf'}]),
                             'resident-missing': dict(base_count=82),
                             'loader-too': dict(base_count=80, extra=[resident, {'pid': 9, 'name': 'module_loader.elf'}])}.items():
            with self.subTest(name):
                other = self.console(**kwargs)
                with self.assertRaises(console.ConsoleError):
                    self.deploy()
                self.assertEqual([c for c in other.ftp_log if c.startswith(('STOR', 'MKD'))], [], name)

    @unittest.skip('process-baseline gate removed on the user\'s order: the only launch condition is a working FTP session')
    def test_repo_loader_baseline_is_well_formed_and_fails_closed_until_confirmed(self):
        path = ROOT / 'ps5/live/baseline-loader.json'
        data = json.loads(path.read_text())
        self.assertEqual(sorted(data), ['companions', 'companions_note', 'confirmed_by', 'idle_process_counts', 'observed',
                                        'resident'])
        self.assertEqual(data['companions'], {'ftpsrv-ps5.elf': 1})
        if not data['confirmed_by'].strip():
            with self.assertRaisesRegex(ValueError, 'not confirmed'):
                console.loader_baseline(path)
        else:
            counts, resident = console.loader_baseline(path)
            self.assertTrue(counts and isinstance(resident, dict))

    def test_there_is_no_allowlist_any_elf_and_blob_are_uploaded(self):
        fake = self.console()
        self.write_safe({})
        self.deploy()
        self.assertEqual(fake.files[console.LOADER_BLOB_PATH], self.blob)
        self.assertEqual(fake.files[console.LOADER_ELF_PATH], self.elf)

    def test_invalid_blob_is_refused_even_when_listed(self):
        fake = self.console()
        bad = bytearray(self.blob)
        bad[-1] ^= 1
        self.blob_path.write_bytes(bytes(bad))
        self.write_safe({self.elf_sha: {'blobs': [hashlib.sha256(bytes(bad)).hexdigest()]}})
        with self.assertRaisesRegex(console.ConsoleError, 'validator offline: DIGEST'):
            self.deploy()
        self.assertEqual(fake.ftp_log + fake.http_log, [])

    def test_truncated_upload_is_detected_and_nothing_is_launched(self):
        fake = self.console()
        fake.ftp.truncate_stores = True
        with self.assertRaisesRegex(console.ConsoleError, 'upload verification failed'):
            self.deploy()
        self.assertEqual([c for c in fake.http_log if c.startswith('POST')], [])

    def test_server_without_size_falls_back_to_hash_readback(self):
        fake = self.console()
        fake.ftp.no_size = True
        self.deploy()
        self.assertTrue(any(c.startswith('RETR') for c in fake.ftp_log))

    def test_launch_refuses_an_elf_this_checkout_did_not_upload(self):
        self.console()
        with self.assertRaisesRegex(console.ConsoleError, 'did not upload'):
            console.Client().launch_loader(self.safe)

    @unittest.skip('process-baseline gate removed on the user\'s order: the only launch condition is a working FTP session')
    def test_launch_rechecks_the_baseline_after_the_upload(self):
        fake = self.console()
        self.deploy()
        fake.extra.append({'pid': 7, 'name': 'payload.elf'})
        with self.assertRaises(console.ConsoleError):
            console.Client().launch_loader(self.safe)
        self.assertEqual([c for c in fake.http_log if c.startswith('POST')], [])


@unittest.skipUnless((SOURCE / 'SHA256SUMS').is_file(), 'user loader tree not installed on this host')
class SessionConsoleDeploy(ConsoleDeployBase):
    """The session config rides with the blob: digest-bound, uploaded between blob and ELF, never given to other ELFs."""

    def setUp(self):
        super().setUp()
        self.digest = loader_blob.validate(self.blob)[1]['digest']
        self.write_safe({self.elf_sha: {'blobs': [self.blob_sha], 'source_state': 'test-state', 'session': True}})
        self.cfg = self.tmp / 'session.cfg'
        self.cfg.write_text(loader_session.spec_to_text('core:1', self.digest))

    def upload(self, cfg):
        console.Client().upload_loader(self.elf_path, self.blob_path, self.safe, cfg)

    def test_session_config_is_uploaded_after_the_blob_and_before_the_elf(self):
        fake = self.console()
        self.upload(self.cfg)
        self.assertEqual(fake.files[console.LOADER_SESSION_PATH].decode(), f'mode=core stage=1 digest={self.digest}\n')
        stors = [c for c in fake.ftp_log if c.startswith('STOR')]
        self.assertEqual([s.split()[1] for s in stors],
                         [console.LOADER_BLOB_PATH, console.LOADER_SESSION_PATH, console.LOADER_ELF_PATH])

    def test_config_for_another_blob_or_with_bad_grammar_is_refused_before_any_upload(self):
        fake = self.console()
        for text in (loader_session.spec_to_text('core:1', '1' * 64), f'mode=core stage=9 digest={self.digest}\n',
                     f'mode=iface digest={self.digest}', ''):
            self.cfg.write_text(text)
            with self.subTest(text=text):
                with self.assertRaises(console.ConsoleError):
                    self.upload(self.cfg)
        self.assertEqual([c for c in fake.ftp_log if c.startswith(('STOR', 'MKD'))], [])

    def test_truncated_config_upload_is_detected(self):
        fake = self.console()
        fake.ftp.truncate_stores = {console.LOADER_SESSION_PATH}   # only the config loses its last byte
        with self.assertRaises(console.ConsoleError):
            self.upload(self.cfg)
        self.assertNotIn(console.LOADER_ELF_PATH, fake.files)
        self.assertIn(console.LOADER_BLOB_PATH, fake.files)


class SessionRunPlan(ConsoleDeployBase):
    """loader_run.py: --session is required for exactly the ELFs built with PHASE3_SESSION_MODE."""

    def argv(self, knobs, extra):
        receipt = {'elf': str(self.elf_path), 'elf_sha256': self.elf_sha, 'source_state': 'test-state', 'knobs': knobs,
                   'patches': [{'name': 'standalone-9b-fw-table.patch', 'sha256': '0'}], 'toolchain': {'kind': 'test'}}
        (self.tmp / 'receipt.json').write_text(json.dumps(receipt))
        return ['--receipt', str(self.tmp / 'receipt.json'), '--blob', str(self.blob_path), '--label', 'unit',
                '--question', 'q?', '--evidence', 'e', '--safe', str(self.safe),
                '--runs-tsv', str(self.tmp / 'RUNS.tsv'), '--evidence-root', str(self.tmp / 'evidence'), *extra]

    def test_session_requirements(self):
        session = ['PHASE3_ACK_CHANNEL', 'PHASE3_CORE_MODE', 'PHASE3_REINIT', 'PHASE3_SEGMENT_PERMISSIONS',
                   'PHASE3_SESSION_MODE']
        fake = self.console()
        refusals = [
            (session, ['--collector', 'ack']),                                          # session ELF, no --session
            (['PHASE3_ACK_CHANNEL'], ['--collector', 'ack', '--session', 'core:0']),    # plain ELF with --session
            (session, ['--collector', 'ack', '--session', 'core:9']),
            (session, ['--collector', 'gateway', '--gateway-cmd', 'true', '--session', 'core:1']),
            (session, ['--collector', 'ack', '--session', 'iface']),
        ]
        for knobs, extra in refusals:
            with self.subTest(knobs=knobs, extra=extra):
                self.assertEqual(loader_run.main(self.argv(knobs, extra)), loader_run.EXIT_GATE)
        self.assertEqual(fake.ftp_log + fake.http_log, [])

    def test_session_dry_run_shows_the_exact_config_and_contacts_nothing(self):
        self.write_safe({self.elf_sha: {'blobs': [self.blob_sha], 'source_state': 'test-state', 'session': True}})
        fake = self.console()
        knobs = ['PHASE3_ACK_CHANNEL', 'PHASE3_CORE_MODE', 'PHASE3_REINIT', 'PHASE3_SESSION_MODE']
        import io
        import contextlib
        out = io.StringIO()
        with contextlib.redirect_stdout(out):
            self.assertEqual(loader_run.main(self.argv(knobs, ['--collector', 'ack', '--session', 'core:2'])), 0)
        digest = loader_blob.validate(self.blob)[1]['digest']
        self.assertIn(f'mode=core stage=2 digest={digest}', out.getvalue())
        self.assertIn(console.LOADER_SESSION_PATH, out.getvalue())
        self.assertEqual(fake.ftp_log + fake.http_log, [])


    def test_release_loader_refuses_wrong_table_id_set_before_upload(self):
        import build_iface_module
        valid = build_iface_module.package(bytes([0xc3]) * 32, 0, 16)
        self.assertEqual(loader_blob.validate(valid)[0], loader_blob.OK)
        fake = self.console()
        knobs = []
        argv = self.argv(knobs, ['--collector', 'none'])
        receipt_path = self.tmp / 'receipt.json'
        receipt = json.loads(receipt_path.read_text())
        receipt['patches'] = [{'name': 'standalone-9b-fw-table.patch', 'sha256': '0'}]
        receipt_path.write_text(json.dumps(receipt))
        for tag in (1, loader_blob.table_id_tag() ^ 1, loader_blob.table_id_tag() ^ (1 << 56)):
            wrong = bytearray(valid)
            struct.pack_into('<Q', wrong, 40, tag)
            wrong[96:128] = loader_blob.blob_digest(wrong)
            self.blob_path.write_bytes(wrong)
            self.assertEqual(loader_run.main(argv), loader_run.EXIT_GATE)
        self.assertEqual(fake.ftp_log + fake.http_log, [])
        self.blob_path.write_bytes(valid)
        self.blob_sha = hashlib.sha256(valid).hexdigest()
        self.write_safe({self.elf_sha: {'blobs': [self.blob_sha], 'source_state': 'test-state'}})
        self.assertEqual(loader_run.main(argv), 0)
        self.assertEqual(fake.ftp_log + fake.http_log, [])


class SessionLoopConsole(ConsoleDeployBase):
    """Session LOOP loader: one resident loader process, later steps upload blob+config only (no ELF, no launch)."""

    def setUp(self):
        super().setUp()
        self.digest = loader_blob.validate(self.blob)[1]['digest']
        self.write_safe({self.elf_sha: {'blobs': [self.blob_sha], 'source_state': 'test-state', 'session': True}})
        self.cfg = self.tmp / 'session.cfg'
        self.cfg.write_text(loader_session.spec_to_text('core:1', self.digest))
        self.end = self.tmp / 'end.cfg'
        self.end.write_text(loader_session.spec_to_text('end', None))
        self.resident = [{'pid': 9, 'name': 'module_loader.elf'}]

    def own(self):
        """This checkout's receipt of the running loader (keyed by the console host, so after self.console())."""
        client = console.Client()
        client.owned[console.LOADER_ELF_NAME] = {'path': console.LOADER_ELF_PATH, 'sha256': self.elf_sha,
                                                 'size': len(self.elf)}
        client.save()

    def test_next_step_uploads_blob_and_config_only(self):
        fake = self.console(extra=self.resident)
        self.own()
        console.Client().upload_continue(self.blob_path, self.cfg, self.safe)
        self.assertEqual(fake.files[console.LOADER_BLOB_PATH], self.blob)
        self.assertIn(console.LOADER_SESSION_PATH, fake.files)
        self.assertNotIn(console.LOADER_ELF_PATH, fake.files)
        self.assertEqual([c for c in fake.http_log if c.startswith('POST')], [])

    def test_end_step_uploads_only_the_end_config(self):
        fake = self.console(extra=self.resident)
        self.own()
        console.Client().upload_continue(None, self.end, self.safe)
        self.assertEqual(fake.files[console.LOADER_SESSION_PATH], b'mode=end\n')
        self.assertNotIn(console.LOADER_BLOB_PATH, fake.files)
        with self.assertRaises(console.ConsoleError):               # an end step never carries a blob
            console.Client().upload_continue(self.blob_path, self.end, self.safe)

    @unittest.skip('process-baseline gate removed on the user\'s order: the only launch condition is a working FTP session')
    def test_continue_is_refused_without_exactly_one_resident_loader(self):
        for extra in ([], self.resident * 2):
            with self.subTest(extra=extra):
                fake = self.console(extra=extra)
                self.own()
                with self.assertRaises(console.ConsoleError):
                    console.Client().upload_continue(self.blob_path, self.cfg, self.safe)
                self.assertEqual([c for c in fake.ftp_log if c.startswith('STOR')], [])

    def test_unbound_config_is_refused(self):
        fake = self.console(extra=self.resident)
        self.own()
        self.cfg.write_text(loader_session.spec_to_text('core:1', '1' * 64))
        with self.assertRaises(console.ConsoleError):
            console.Client().upload_continue(self.blob_path, self.cfg, self.safe)
        self.assertEqual([c for c in fake.ftp_log if c.startswith('STOR')], [])

    @unittest.skip('process-baseline gate removed on the user\'s order: the only launch condition is a working FTP session')
    def test_baseline_counts_a_session_loader_only_when_the_session_expects_it(self):
        baseline = ([80, 81], {})
        base = [{'pid': i, 'name': f'p{i}'} for i in range(80)]
        loader = base + [{'pid': 99, 'name': 'module_loader.elf'}]
        self.assertIsNone(console.loader_baseline_problem(base, baseline))
        self.assertIsNotNone(console.loader_baseline_problem(loader, baseline))
        self.assertIsNone(console.loader_baseline_problem(loader, baseline, None, 1))
        self.assertIsNotNone(console.loader_baseline_problem(base, baseline, None, 1))
        self.assertIsNotNone(console.loader_baseline_problem(loader + [{'pid': 100, 'name': 'module_loader.elf'}],
                                                             baseline, None, 1))


class SessionLoopRunPlan(ConsoleDeployBase):
    def argv(self, knobs, extra):
        receipt = {'elf': str(self.elf_path), 'elf_sha256': self.elf_sha, 'source_state': 'test-state', 'knobs': knobs,
                   'patches': [{'name': 'standalone-9b-fw-table.patch', 'sha256': '0'}], 'toolchain': {'kind': 'test'}}
        (self.tmp / 'receipt.json').write_text(json.dumps(receipt))
        return ['--receipt', str(self.tmp / 'receipt.json'), '--label', 'unit', '--question', 'q?', '--evidence', 'e',
                '--safe', str(self.safe), '--runs-tsv', str(self.tmp / 'RUNS.tsv'),
                '--evidence-root', str(self.tmp / 'evidence'), *extra]

    def test_loop_flags_need_a_loop_elf_and_end_needs_continue(self):
        self.write_safe({self.elf_sha: {'blobs': [self.blob_sha], 'source_state': 'test-state', 'session': True}})
        fake = self.console()
        plain = ['PHASE3_ACK_CHANNEL', 'PHASE3_CORE_MODE', 'PHASE3_REINIT', 'PHASE3_SESSION_MODE']
        loop = plain + ['PHASE3_SESSION_LOOP']
        blob = ['--blob', str(self.blob_path)]
        for knobs, extra in ((plain, blob + ['--collector', 'ack', '--session', 'core:0', '--more']),
                             (plain, ['--collector', 'ack', '--session', 'end', '--continue-session']),
                             (loop, ['--collector', 'ack', '--session', 'end']),
                             (loop, ['--collector', 'gateway', '--gateway-cmd', 'true', '--session', 'end',
                                     '--continue-session']),
                             (loop, ['--collector', 'ack', '--session', 'core:0'])):     # missing --blob
            with self.subTest(knobs=knobs, extra=extra):
                self.assertEqual(loader_run.main(self.argv(knobs, extra)), loader_run.EXIT_GATE)
        import contextlib
        import io
        out = io.StringIO()
        with contextlib.redirect_stdout(out):
            self.assertEqual(loader_run.main(self.argv(loop, ['--collector', 'ack', '--session', 'end',
                                                              '--continue-session'])), 0)
        self.assertIn('mode=end', out.getvalue())
        self.assertNotIn('POST /loadpayload', out.getvalue())
        self.assertEqual(fake.ftp_log + fake.http_log, [])


class LoaderRunHost(ConsoleDeployBase):
    @classmethod
    def setUpClass(cls):
        WORK.mkdir(parents=True, exist_ok=True)
        cls.src = stage('runack', ['00-build-knobs', '10-ack-channel'])

    def build_loader(self, port):
        binary = self.tmp / 'loader_host'
        run('cc', '-std=c11', '-D_GNU_SOURCE', '-I' + str(self.src), '-I' + str(self.src / 'include'),
            f'-DLOADER_ACK_PORT={port}', '-DLOADER_ACK_ACCEPT_MS=15000', '-o', str(binary),
            str(ROOT / 'tests/ps5_loader_ack_host.c'))
        return binary

    def prepare(self, mode, **console_kwargs):
        port = free_port()
        fake = self.console(loader_binary=self.build_loader(port), loader_mode=mode, **console_kwargs)
        receipt = {'elf': str(self.elf_path), 'elf_sha256': self.elf_sha, 'source_state': 'test-state',
                   'knobs': ['PHASE3_ACK_CHANNEL'], 'patches': [{'name': 'standalone-9b-fw-table.patch', 'sha256': '0'}],
                   'toolchain': {'kind': 'test'}}
        (self.tmp / 'receipt.json').write_text(json.dumps(receipt))
        runs = self.tmp / 'RUNS.tsv'
        runs.write_text('ts\telf_sha256\tparent_sha256\tchange\tverdict\tfirst_fatal_line\nold\told\told\told\told\told\n')
        kill = self.tmp / 'ps5ctl'
        kill.write_text('#!/bin/sh\necho "$@" >> "%s/kill.log"\nkill -9 "$2"\n' % self.tmp)
        kill.chmod(0o755)
        argv = ['--receipt', str(self.tmp / 'receipt.json'), '--blob', str(self.blob_path), '--label', 'unit',
                '--question', 'does the standalone bootstrap reach hello?', '--evidence', 'ack-markers.log',
                '--collector', 'ack', '--safe', str(self.safe), '--runs-tsv', str(runs),
                '--evidence-root', str(self.tmp / 'evidence'), '--ps5ctl', str(kill), '--ack-port', str(port),
                '--poll-seconds', '0.1', '--settle-wait', '0.2', '--settle-seconds', '3', '--silence-seconds', '1.5',
                '--connect-window', '10', '--max-seconds', '25', '--kill-wait', '0.2']
        return fake, runs, argv

    def test_dry_run_prints_the_plan_and_never_contacts_the_console(self):
        fake, runs, argv = self.prepare('ok')
        before = runs.read_text()
        self.assertEqual(loader_run.main(argv), 0)
        self.assertEqual(fake.ftp_log + fake.http_log, [])
        self.assertEqual(runs.read_text(), before)

    def test_real_run_requires_the_confirmation_token_and_the_question(self):
        fake, runs, argv = self.prepare('ok')
        self.assertEqual(loader_run.main(argv + ['--launch']), loader_run.EXIT_GATE)
        self.assertEqual(loader_run.main(argv + ['--launch', '--confirm-launch', 'f' * 16]), loader_run.EXIT_GATE)
        stripped = [a for a in argv if a not in ('--question', 'does the standalone bootstrap reach hello?')]
        self.assertEqual(loader_run.main(stripped + ['--launch', '--confirm-launch', self.elf_sha[:16]]),
                         loader_run.EXIT_GATE)
        self.assertEqual(fake.ftp_log + fake.http_log, [])

    def test_successful_run_records_everything(self):
        fake, runs, argv = self.prepare('ok')
        code = loader_run.main(argv + ['--launch', '--confirm-launch', self.elf_sha[:16]])
        self.assertEqual(code, 0)
        evidence = next((self.tmp / 'evidence').iterdir())
        result = json.loads((evidence / 'run-result.json').read_text())
        self.assertEqual((result['loader_status'], result['clean'], result['launched'], result['killed']),
                         (0, True, True, False))
        self.assertIn('PHASE3_RESULT status=0', (evidence / 'ack-markers.log').read_text())
        rows = runs.read_text().splitlines()
        self.assertEqual(len(rows), 3)
        columns = rows[2].split('\t')
        self.assertEqual(len(columns), 6)
        self.assertEqual(columns[1], self.elf_sha)
        self.assertTrue(columns[4].startswith('PASS'), columns[4])
        self.assertIn('does the standalone bootstrap reach hello?', columns[3])

    def test_upload_failure_is_never_recorded_as_a_pass(self):
        fake, runs, argv = self.prepare('ok')
        fake.ftp.truncate_stores = True          # the blob upload verification fails: nothing is launched
        code = loader_run.main(argv + ['--launch', '--confirm-launch', self.elf_sha[:16]])
        self.assertEqual(code, loader_run.EXIT_UPLOAD)
        row = runs.read_text().splitlines()[-1].split('\t')
        self.assertTrue(row[4].startswith(f'FAIL exit={loader_run.EXIT_UPLOAD}'), row[4])
        result = json.loads((next((self.tmp / 'evidence').iterdir()) / 'run-result.json').read_text())
        self.assertEqual((result['exit'], result['launched']), (loader_run.EXIT_UPLOAD, False))
        self.assertEqual([c for c in fake.http_log if c.startswith('POST')], [])

    def test_loader_failure_status_is_the_exit_status_and_the_row_says_fail(self):
        fake, runs, argv = self.prepare('fail')
        code = loader_run.main(argv + ['--launch', '--confirm-launch', self.elf_sha[:16]])
        self.assertEqual(code, loader_run.EXIT_LOADER)
        result = json.loads((next((self.tmp / 'evidence').iterdir()) / 'run-result.json').read_text())
        self.assertEqual(result['loader_status'], 17)
        self.assertTrue(runs.read_text().splitlines()[2].split('\t')[4].startswith('FAIL exit=5'))

    def test_silent_loader_gets_one_exact_pid_kill_and_the_console_is_confirmed_clean(self):
        fake, runs, argv = self.prepare('sleep')
        code = loader_run.main(argv + ['--launch', '--confirm-launch', self.elf_sha[:16]])
        self.assertEqual(code, loader_run.EXIT_KILLED)
        result = json.loads((next((self.tmp / 'evidence').iterdir()) / 'run-result.json').read_text())
        self.assertTrue(result['killed'])
        self.assertTrue(result['clean'])
        kills = (self.tmp / 'kill.log').read_text().splitlines()
        self.assertEqual(kills, [f'kill {fake.loader.pid} --force'])
        self.assertEqual(result['collector']['outcome'], 'silence')

    @unittest.skip('process-baseline gate removed on the user\'s order: the only launch condition is a working FTP session')
    def test_run_refuses_at_the_first_gate_without_a_runs_row(self):
        fake, runs, argv = self.prepare('ok')
        fake.extra.append({'pid': 4242, 'name': 'SceOrphanA'})  # 81 is still idle
        fake.extra.append({'pid': 4243, 'name': 'SceOrphanB'})  # 82: refused before anything is written
        code = loader_run.main(argv + ['--launch', '--confirm-launch', self.elf_sha[:16]])
        self.assertEqual(code, loader_run.EXIT_GATE)
        self.assertEqual([c for c in fake.http_log if c.startswith('POST')], [])
        self.assertEqual(fake.ftp_log, [])
        self.assertEqual(runs.read_text().count('\n'), 2)  # no RUNS row for a refused run

    @unittest.skip('process-baseline gate removed on the user\'s order: the only launch condition is a working FTP session')
    def test_console_left_dirty_after_the_run_is_reported_as_restart_required(self):
        fake, runs, argv = self.prepare('ok', after_launch=[{'pid': 5000 + i, 'name': f'SceLeft{i}'} for i in range(3)])
        code = loader_run.main(argv + ['--launch', '--confirm-launch', self.elf_sha[:16]])
        self.assertEqual(code, loader_run.EXIT_DIRTY)
        result = json.loads((next((self.tmp / 'evidence').iterdir()) / 'run-result.json').read_text())
        self.assertTrue(result['restart_required'])
        self.assertFalse(result['clean'])
        self.assertTrue(runs.read_text().splitlines()[2].split('\t')[4].startswith('PS5 NEEDS RESTART'))

    def test_runs_row_update_touches_only_its_own_row(self):
        runs = self.tmp / 'RUNS.tsv'
        runs.write_text('a\tb\tc\td\te\tf\n')
        loader_run.append_runs_row(runs, 'T1', 'E1', 'P', 'change', 'PENDING', 'none')
        loader_run.append_runs_row(runs, 'T2', 'E2', 'P', 'other', 'PENDING', 'none')
        loader_run.update_runs_row(runs, 'T1', 'E1', 'PASS', 'x')
        rows = [line.split('\t') for line in runs.read_text().splitlines()]
        self.assertEqual(rows[1][4:], ['PASS', 'x'])
        self.assertEqual(rows[2][4:], ['PENDING', 'none'])
        self.assertEqual(rows[0], 'a b c d e f'.split())


if __name__ == '__main__':
    unittest.main()
