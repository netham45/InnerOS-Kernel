#!/usr/bin/env python3
"""Host-only discovery/cache gate; never touches a PS5 console."""
import ctypes
import hashlib
import json
import os
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path
import re
import shutil
import signal
import subprocess
import sys
import tempfile
import unittest
from ps5_fw_corpus import require_image

ROOT = Path(__file__).resolve().parents[1]
CORPUS = json.loads((ROOT / 'ps5/fw/corpus.json').read_text())['images'][0]
CORPUS_1360 = json.loads((ROOT / 'ps5/fw/corpus.json').read_text())['images'][1]
ORDER = json.dumps([
    {'phase': 'read_only', 'name': 'image entry bytes', 'ids': ['kimports.copyin'],
     'recipes': {'kimports.copyin': 'trunk'}},
    {'phase': 'loader_install', 'name': 'preflight', 'ids': ['loader.profile.sysent'],
     'recipes': {'loader.profile.sysent': 'trunk'}},
    {'phase': 'iface_safe', 'name': 'case 1', 'ids': ['kimports.copyout'],
     'recipes': {'kimports.copyout': 'trunk'}}], separators=(',', ':'))


def call(*argv, timeout=240):
    return subprocess.run([str(x) for x in argv], cwd=ROOT, capture_output=True, text=True, timeout=timeout)
_snapshot = None


def snapshot_sources():
    global _snapshot
    if _snapshot is not None:
        return Path(_snapshot.name)
    _snapshot = tempfile.TemporaryDirectory(prefix='fw-discover-snapshot-')
    root = Path(_snapshot.name)
    (root / 'ps5/fw').mkdir(parents=True)
    shutil.copytree(ROOT / 'ps5/fw/recipes', root / 'ps5/fw/recipes')
    shutil.copy2(ROOT / 'ps5/fw/registry.json', root / 'ps5/fw/registry.json')
    reference = root / 'ps5/fw/reference/10.60.json'
    reference.parent.mkdir(parents=True)
    try:
        require_image('10.60')
    except unittest.SkipTest:
        shutil.copy2(ROOT / 'ps5/fw/reference/10.60.json', reference)
    else:
        generated_ref = call('python3', ROOT / 'ps5/fw/discover/generate_reference.py',
                             '--registry', root / 'ps5/fw/registry.json', '--output', reference)
        if generated_ref.returncode:
            raise AssertionError(f'reference generation exit {generated_ref.returncode}: {generated_ref.stderr}')
    header = root / 'core/target/ps5/ps5_fw_ids.h'
    generated = call('python3', ROOT / 'tools/ps5-fw-table-gen.py',
                     '--registry', root / 'ps5/fw/registry.json', '--header', header)
    if generated.returncode:
        raise AssertionError(f'snapshot header generation exit {generated.returncode}: {generated.stderr}')
    (root / 'core/include').symlink_to(ROOT / 'core/include', target_is_directory=True)
    table = root / 'ps5/fw/table'
    table.mkdir()
    for source in ('ps5_fw_table_build.c', 'ps5_fw_table.h'):
        shutil.copy2(ROOT / 'ps5/fw/table' / source, table / source)
    return root



def load_table_builder(source, library):
    wrapper = '#include "ps5/fw/table/ps5_fw_table.h"\nint validate_wire(const void *p,size_t n){return ps5_fw_table_validate(p,n);}\n'
    result = subprocess.run(['cc', '-shared', '-fPIC', '-std=c11', '-O2', '-I', str(source),
                             '-x', 'c', '-', str(source / 'ps5/fw/table/ps5_fw_table_build.c'),
                             '-o', str(library)], input=wrapper, capture_output=True, text=True)
    if result.returncode:
        raise AssertionError(f'table builder compile exited {result.returncode}: {result.stderr}')
    table = ctypes.CDLL(str(library))
    table.ps5_fw_table_build.argtypes = [ctypes.c_char_p, ctypes.c_size_t,
                                         ctypes.POINTER(ctypes.c_void_p), ctypes.POINTER(ctypes.c_size_t)]
    table.validate_wire.argtypes = [ctypes.c_void_p, ctypes.c_size_t]
    table.validate_wire.restype = ctypes.c_int
    return table


def build_wire(table, entry):
    output, length = ctypes.c_void_p(), ctypes.c_size_t()
    result = table.ps5_fw_table_build(entry, len(entry), ctypes.byref(output), ctypes.byref(length))
    valid = table.validate_wire(output, length.value) if result == 0 else -1
    if output:
        libc = ctypes.CDLL(None)
        libc.free.argtypes = [ctypes.c_void_p]
        libc.free(output)
    return result, valid


# A handler in kernel-allocated module memory: canonical kernel half, outside every corpus image.
MODULE_CODE = 0xffffff8012340000


def route_stub(handler):
    """movabs rax, handler; jmp rax; int3: the loader's CFI pairs, every core/interface route but the gate."""
    return b'\x48\xb8' + handler.to_bytes(8, 'little') + b'\xff\xe0' + b'\xcc' * 20


def gate_stub(landing, handler, first, second):
    """The two-return-PC sendsig-class gate (ps5/fw/table/cfi_gated_landing.h); raw image offsets."""
    def rel(target, end):
        return (target - end).to_bytes(4, 'little', signed=True)
    return (b'\x48\x8b\x04\x24\x48\x8d\x0d' + rel(first, landing + 11) + b'\x48\x39\xc8\x74\x0c\x48\x8d\x0d' +
            rel(second, landing + 23) + b'\x48\x39\xc8\x75\x0c\x48\xb8' + handler.to_bytes(8, 'little') +
            b'\xff\xe0' + b'\xcc' * 24)


def session_writes(values, gate=True, iface=False):
    """Landings a resident session leaves in kernel text: the loader's four CFI pairs and the core's seven routes
    (sendsig is the gate since v0.1.72, a plain stub in v0.1.69), optionally the interface module's five."""
    writes = {int(values[f'loader.profile.cfi_pair_{i}_landing'], 16): route_stub(MODULE_CODE + 0x40 * i)
              for i in range(4)}
    for i, name in enumerate(('syscall', 'fetch', 'trap', 'retval', 'dispatch', 'upcall')):
        writes[int(values[f'ps5.cfi.route.core.{name}']['landing'], 16)] = route_stub(MODULE_CODE + 0x1000 + 0x40 * i)
    landing = int(values['ps5.cfi.route.core.sendsig']['landing'], 16)
    writes[landing] = (gate_stub(landing, MODULE_CODE + 0x2000, int(values['ps5.cfi.return.core.sendsig_0'], 16),
                                 int(values['ps5.cfi.return.core.sendsig_1'], 16))
                       if gate else route_stub(MODULE_CODE + 0x2000))
    if iface:
        for i, name in enumerate(('sysent', 'sv_retval', 'sv_trap', 'soupcall')):
            writes[int(values[f'ps5.cfi.route.iface.{name}']['landing'], 16)] = route_stub(MODULE_CODE + 0x3000 + 0x40 * i)
        landing = int(values['ps5.cfi.route.iface.ext_free']['landing'], 16)
        writes[landing] = gate_stub(landing, MODULE_CODE + 0x4000, int(values['ps5.cfi.return.iface.ext_free_0'], 16),
                                    int(values['ps5.cfi.return.iface.ext_free_1'], 16))
    return writes


def patched_image(source, target, writes):
    shutil.copyfile(source, target)
    with target.open('r+b') as fp:
        for offset, data in writes.items():
            fp.seek(offset)
            if fp.read(len(data)) != b'\xcc' * len(data):
                raise AssertionError(f'landing {offset:#x} is not int3 in the clean image')
            fp.seek(offset)
            fp.write(data)
    return target


def entries(cache_dir):
    return sorted(p for p in Path(cache_dir).glob('*.json') if re.fullmatch('[0-9a-f]{64}', p.stem))


def last_run(cache_dir):
    return json.loads((Path(cache_dir) / 'last-run.json').read_text())


class DiscoveryHost(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.work = tempfile.TemporaryDirectory(prefix='fw-discover-host-')
        cls.root = Path(cls.work.name)
        cls.build = cls.root / 'build'
        cls.source = snapshot_sources()
        result = call('python3', 'ps5/build_discover.py', '--host', '--out-dir', cls.build,
                      '--recipes-dir', cls.source / 'ps5/fw/recipes',
                      '--registry', cls.source / 'ps5/fw/registry.json',
                      '--ids-header', cls.source / 'core/target/ps5/ps5_fw_ids.h',
                      '--references-dir', cls.source / 'ps5/fw/reference')
        if result.returncode:
            raise AssertionError(f'host build exit {result.returncode}: {result.stderr}')
        cls.exe = cls.build / 'discover-host'
        cls.table = load_table_builder(cls.source, cls.root / 'loader-table.so')
        cls.engine = ROOT / 'ps5/fwscan/build/ps5-fwscan'
        if not cls.engine.exists():
            result = call('make', '-C', 'ps5/fwscan')
            if result.returncode:
                raise AssertionError(f'engine build exit {result.returncode}: {result.stderr}')

    @classmethod
    def tearDownClass(cls):
        cls.work.cleanup()

    def test_golden_engine_cli_values(self):
        _, image = require_image('10.60')
        cache_dir = self.root / 'golden'
        host = call(self.exe, '--image', image, '--cache-dir', cache_dir,
                    '--base', CORPUS['base'], '--firmware', CORPUS['firmware'],
                    '--soc-id', CORPUS['soc_id'], '--text-end', CORPUS['text_end'], timeout=300)
        self.assertEqual(host.returncode, 0, host.stderr)
        self.assertNotIn('resident route', host.stderr)
        files = entries(cache_dir)
        self.assertEqual(len(files), 1, host.stderr)
        cache = json.loads(files[0].read_text())
        output = self.root / 'resolved.json'
        cli = call(self.engine, '--image', image, '--base', CORPUS['base'],
                   '--size-check', CORPUS['size'], '--text-end', CORPUS['text_end'],
                   '--data-start', CORPUS['data_start'], '--recipes', self.source / 'ps5/fw/recipes',
                   '--registry', self.source / 'ps5/fw/registry.json',
                   '--env', 'firmware=' + CORPUS['firmware'],
                   '--out', output, timeout=300)
        self.assertEqual(cli.returncode, 0, cli.stderr)
        expected = json.loads(output.read_text())
        self.assertEqual({k: (v['status'], v['value']) for k, v in cache['resolution']['ids'].items()},
                         {k: (v['status'], v['value']) for k, v in expected['ids'].items()})
        self.assertEqual(cache['values'],
                         {k: v['value'] for k, v in expected['ids'].items() if v['status'] == 'resolved'})
        self.assertTrue(cache['resolution']['go'])
        self.assertEqual(cache['state'], 'verified')
        self.assertEqual(cache['results'][0]['result'], 'success')
        self.assertIn(f'{len(cache["values"])}/{len(cache["values"])} equal', cache['results'][0]['detail'])
        self.assertEqual(len(cache['test_order'][0]['ids']), len(cache['values']))
        self.assertEqual(set(cache['test_order'][0]['recipes']), set(cache['values']))
        for row in json.loads((self.source / 'ps5/fw/registry.json').read_text())['records']:
            actual = cache['values'][row['id']]
            if row['kind'] == 'var':
                actual = int(actual, 16)
            self.assertEqual(actual, row['value'], row['id'])
        self.assertEqual(build_wire(self.table, files[0].read_bytes()), (0, 0))
        run = last_run(cache_dir)
        self.assertEqual((run['schema'], run['exit'], run['state'], run['key'], run['error']),
                         (1, 0, 'verified', files[0].stem, None))
        self.assertEqual(run['entry'], str(files[0]))
        # A rerun on a verified entry leaves the entry untouched but rewrites last-run.json.
        before = files[0].stat().st_mtime_ns, files[0].read_bytes()
        again = call(self.exe, '--image', image, '--cache-dir', cache_dir,
                     '--base', CORPUS['base'], '--firmware', CORPUS['firmware'],
                     '--soc-id', CORPUS['soc_id'], '--text-end', CORPUS['text_end'], timeout=300)
        self.assertEqual(again.returncode, 0, again.stderr)
        self.assertEqual((files[0].stat().st_mtime_ns, files[0].read_bytes()), before)
        rerun = last_run(cache_dir)
        self.assertNotEqual(rerun['pid'], run['pid'])
        self.assertEqual((rerun['exit'], rerun['state'], rerun['key']), (0, 'verified', files[0].stem))
        self.assertEqual(entries(cache_dir), files)
        self.assertEqual(list(cache_dir.glob('*.tmp.*')), [])

    def discover_1060(self, image, name):
        cache_dir = self.root / name
        host = call(self.exe, '--image', image, '--cache-dir', cache_dir,
                    '--base', CORPUS['base'], '--firmware', CORPUS['firmware'],
                    '--soc-id', CORPUS['soc_id'], '--text-end', CORPUS['text_end'], timeout=300)
        return host, json.loads(entries(cache_dir)[0].read_text())

    def assert_reads_as_clean(self, writes, name):
        _, source_image = require_image('10.60')
        reference = json.loads((self.source / 'ps5/fw/reference/10.60.json').read_text())
        image = patched_image(source_image, self.root / f'{name}.bin', writes)
        host, cache = self.discover_1060(image, name)
        self.assertEqual(host.returncode, 0, host.stderr)
        self.assertIn(f'{len(writes)} resident route landing(s) read as stock int3', host.stderr)
        self.assertEqual(cache['state'], 'verified', cache['report'])
        self.assertEqual({k: cache['values'][k] for k in reference['values']}, reference['values'])
        # Same identity (and so the same key) as a session-free boot of this firmware.
        self.assertEqual(cache['identity']['masked_text_sha256'], reference['identity']['masked_text_sha256'])

    def test_current_session_landings_read_as_clean(self):
        reference = json.loads((self.source / 'ps5/fw/reference/10.60.json').read_text())['values']
        self.assert_reads_as_clean(session_writes(reference), 'session-current')

    def test_older_session_landings_read_as_clean(self):
        # v0.1.69 routed sendsig through a plain stub; an interface session leaves its own routes and gate.
        reference = json.loads((self.source / 'ps5/fw/reference/10.60.json').read_text())['values']
        self.assert_reads_as_clean(session_writes(reference, gate=False, iface=True), 'session-older')

    def test_corrupt_landing_stub_fails_as_before(self):
        _, source_image = require_image('10.60')
        reference = json.loads((self.source / 'ps5/fw/reference/10.60.json').read_text())['values']
        landing = int(reference['loader.profile.cfi_pair_0_landing'], 16)
        stub = bytearray(route_stub(MODULE_CODE))
        stub[11] = 0xe1                               # jmp rcx: not a stub any InnerOS writer produces
        image = patched_image(source_image, self.root / 'corrupt-stub.bin', {landing: bytes(stub)})
        host, cache = self.discover_1060(image, 'corrupt-stub')
        self.assertEqual(host.returncode, 1, host.stderr)
        self.assertNotIn('resident route', host.stderr + cache['report'])
        self.assertEqual(cache['state'], 'failed:verify:reference')
        self.assertIn(f'loader.profile.cfi_pair_0_landing expected="{reference["loader.profile.cfi_pair_0_landing"]}"',
                      cache['report'])

    def test_restore_accepts_only_exact_stubs(self):
        library = self.root / 'fwscan.so'
        built = subprocess.run(['cc', '-shared', '-fPIC', '-std=c11', '-O2', str(ROOT / 'ps5/fwscan/fwscan.c'),
                                '-o', str(library)], capture_output=True, text=True)
        self.assertEqual(built.returncode, 0, built.stderr)
        restore = ctypes.CDLL(str(library)).fwscan_restore_landings
        restore.argtypes = [ctypes.c_char_p, ctypes.c_size_t, ctypes.c_size_t, ctypes.c_uint64,
                            ctypes.c_char_p, ctypes.c_size_t]
        restore.restype = ctypes.c_size_t
        base, size, text_end, route, gate, call0, call1 = 0xffffffff80000000, 0x4000, 0x3000, 0x1000, 0x1100, 0x2003, 0x2102

        def image(stubs, thunks=(route, gate)):
            img = bytearray(b'\x90' * size)
            img[route:route + 0x200] = b'\xcc' * 0x200
            img[call0 - 3:call0] = b'\x41\xff\xd4'    # call r12
            img[call1 - 2:call1] = b'\xff\xd1'        # call rcx
            for i, target in enumerate(thunks):
                img[0x100 + 8 * i:0x108 + 8 * i] = b'\xe9' + (target - (0x105 + 8 * i)).to_bytes(4, 'little', signed=True) + b'\xcc' * 3
            for at, data in stubs.items():
                img[at:at + len(data)] = data
            return img

        def run(img, pages=None):
            buffer = ctypes.create_string_buffer(bytes(img), size)
            count = restore(buffer, size, text_end, base, pages, 4096 if pages else 0)
            return count, bytearray(buffer.raw)

        clean = image({})
        good = {route: route_stub(MODULE_CODE), gate: gate_stub(gate, MODULE_CODE, call0, call1)}
        self.assertEqual(run(image(good)), (2, clean))

        def corrupt(stub, at, value):
            data = bytearray(stub)
            data[at] = value
            return bytes(data)
        bad_routes = {
            'handler in the image': route_stub(base + 0x10),
            'non-canonical handler': route_stub(0x00007fff12340000),
            'jmp rcx': corrupt(route_stub(MODULE_CODE), 11, 0xe1),
            'non-int3 tail': corrupt(route_stub(MODULE_CODE), 31, 0x90),
        }
        bad_gates = {
            'return not after a call': gate_stub(gate, MODULE_CODE, call0, 0x2050),
            'equal returns': gate_stub(gate, MODULE_CODE, call0, call0),
            'handler in the image': gate_stub(gate, base + 0x10, call0, call1),
            'je displacement': corrupt(gate_stub(gate, MODULE_CODE, call0, call1), 15, 0x0d),
            'non-int3 tail': corrupt(gate_stub(gate, MODULE_CODE, call0, call1), 63, 0x90),
        }
        cases = [(name, image({route: stub})) for name, stub in bad_routes.items()]
        cases += [('gate ' + name, image({gate: stub})) for name, stub in bad_gates.items()]
        cases.append(('no thunk targets it', image({route: route_stub(MODULE_CODE)}, thunks=(gate,))))
        thunk_tail = image({route: route_stub(MODULE_CODE)})
        thunk_tail[0x107] = 0x90
        cases.append(('thunk without int3 tail', thunk_tail))
        for name, img in cases:
            with self.subTest(name):
                self.assertEqual(run(img), (0, img))
        absent = image({route: route_stub(MODULE_CODE)})
        self.assertEqual(run(absent, bytes([1, 1, 1, 1]))[0], 1)
        self.assertEqual(run(absent, bytes([1, 0, 1, 1])), (0, absent))

    def test_bounded_address_space(self):
        # The console does not overcommit: a parser that allocated by remaining
        # input (~6.5 GiB for the registry) failed there as "invalid registry JSON".
        import resource
        cache_dir = self.root / 'bounded'
        limit = lambda: resource.setrlimit(resource.RLIMIT_AS, (1 << 30, 1 << 30))
        image = require_image('10.60')[1]
        host = subprocess.run([str(x) for x in (self.exe, '--image', image,
                               '--cache-dir', cache_dir, '--base', CORPUS['base'], '--firmware', CORPUS['firmware'],
                               '--soc-id', CORPUS['soc_id'], '--text-end', CORPUS['text_end'])],
                              cwd=ROOT, capture_output=True, text=True, timeout=300, preexec_fn=limit)
        self.assertEqual(host.returncode, 0, host.stderr)
        self.assertEqual(last_run(cache_dir)['state'], 'verified')

    def test_1360_discovers_runtime_pair(self):
        _, image = require_image('13.60')
        cache_dir = self.root / 'fw1360'
        host = call(self.exe, '--image', image, '--cache-dir', cache_dir,
                    '--base', CORPUS_1360['base'], '--firmware', CORPUS_1360['firmware'],
                    '--soc-id', '0', '--text-end', CORPUS_1360['text_end'], timeout=300)
        self.assertNotIn('resident route', host.stderr)
        cache = json.loads(entries(cache_dir)[0].read_text())
        pair = 'ps5.const.cpumode_pair_excluded'
        self.assertEqual(cache['resolution']['ids'][pair]['status'], 'resolved')
        self.assertEqual(cache['values'][pair], '0x821fb3cc013b9e10')
        self.assertNotIn(pair, cache['report'])
        run = last_run(cache_dir)
        expected = 'discovered' if cache['resolution']['go'] else 'failed:discovery'
        self.assertEqual(cache['state'], expected)
        self.assertEqual((run['exit'], run['state'], run['key']),
                         (0 if expected == 'discovered' else 1, expected, entries(cache_dir)[0].stem))
        self.assertEqual(host.returncode, run['exit'], host.stderr)
        # The same firmware with a resident session's landings at the routes this run discovered.
        image = patched_image(image, self.root / 'session-1360.bin', session_writes(cache['values']))
        session_dir = self.root / 'fw1360-session'
        session = call(self.exe, '--image', image, '--cache-dir', session_dir,
                       '--base', CORPUS_1360['base'], '--firmware', CORPUS_1360['firmware'],
                       '--soc-id', '0', '--text-end', CORPUS_1360['text_end'], timeout=300)
        self.assertEqual(session.returncode, host.returncode, session.stderr)
        self.assertIn('11 resident route landing(s) read as stock int3', session.stderr)
        restored = json.loads(entries(session_dir)[0].read_text())
        self.assertEqual(entries(session_dir)[0].name, entries(cache_dir)[0].name)
        self.assertEqual((restored['state'], restored['values'], restored['resolution']),
                         (cache['state'], cache['values'], cache['resolution']))

    def test_unfinished_previous_run_is_reported(self):
        # A wedged run leaves snapshot-progress but no matching last-run.json.
        cache_dir = self.root / 'wedged'
        cache_dir.mkdir()
        (cache_dir / 'snapshot-progress').write_text('pid 424242 reading raw 0x4100000 of 0x5fb0000\n')
        (cache_dir / 'last-run.json').write_text('{"schema":1,"pid":7,"exit":0}\n')
        image = self.root / 'wedge-tiny.bin'
        image.write_bytes(bytes(32768))
        host = call(self.exe, '--image', image, '--cache-dir', cache_dir, '--base', CORPUS['base'],
                    '--firmware', CORPUS['firmware'], '--soc-id', CORPUS['soc_id'], '--text-end', '0x2000', timeout=30)
        self.assertEqual(host.returncode, 1, host.stderr)
        run = last_run(cache_dir)
        self.assertIn('pid 424242 never finished', run['previous_unfinished'])
        self.assertIn('0x4100000', run['previous_unfinished'])
        # Once reported, the record of this run carries its own pid; a completed
        # progress line (at == end) is never reported.
        (cache_dir / 'snapshot-progress').write_text('pid 424243 reading raw 0x3c8c000 of 0x3c8c000\n')
        call(self.exe, '--image', image, '--cache-dir', cache_dir, '--base', CORPUS['base'],
             '--firmware', CORPUS['firmware'], '--soc-id', CORPUS['soc_id'], '--text-end', '0x2000', timeout=30)
        self.assertIsNone(last_run(cache_dir)['previous_unfinished'])

    def test_early_failure_writes_last_run_without_entry(self):
        image = self.root / 'no-build.bin'
        image.write_bytes(bytes(32768))
        cache_dir = self.root / 'early'
        host = call(self.exe, '--image', image, '--cache-dir', cache_dir,
                    '--base', CORPUS['base'], '--firmware', CORPUS['firmware'],
                    '--soc-id', CORPUS['soc_id'], '--text-end', '0x2000', timeout=30)
        self.assertEqual(host.returncode, 1, host.stderr)
        self.assertEqual(entries(cache_dir), [])
        run = last_run(cache_dir)
        self.assertEqual((run['exit'], run['key'], run['entry'], run['state']), (1, None, None, None))
        self.assertIn('no build string', run['error'])

    def test_unmatched_reference_stays_discovered_and_loader_refuses(self):
        image = require_image('10.60')[1]
        references = self.root / 'nonmatching-references'
        shutil.copytree(self.source / 'ps5/fw/reference', references)
        path = references / '10.60.json'
        reference = json.loads(path.read_text())
        reference['identity']['build'] += ' unmatched'
        path.write_text(json.dumps(reference, sort_keys=True) + '\n')
        build_dir = self.root / 'unmatched-build'
        built = call('python3', 'ps5/build_discover.py', '--host', '--out-dir', build_dir,
                     '--recipes-dir', self.source / 'ps5/fw/recipes',
                     '--registry', self.source / 'ps5/fw/registry.json',
                     '--ids-header', self.source / 'core/target/ps5/ps5_fw_ids.h',
                     '--references-dir', references)
        self.assertEqual(built.returncode, 0, built.stderr)
        cache_dir = self.root / 'unmatched'
        host = call(build_dir / 'discover-host', '--image', image,
                    '--cache-dir', cache_dir, '--base', CORPUS['base'], '--firmware', CORPUS['firmware'],
                    '--soc-id', CORPUS['soc_id'], '--text-end', CORPUS['text_end'], timeout=300)
        self.assertEqual(host.returncode, 0, host.stderr)
        entry = entries(cache_dir)[0].read_bytes()
        self.assertEqual(json.loads(entry)['state'], 'discovered')
        self.assertEqual(build_wire(self.table, entry)[0], -1)
        run = last_run(cache_dir)
        self.assertEqual((run['exit'], run['state']), (0, 'discovered'))
        self.assertIn('build', run['error'])
        self.assertIn('not applied', json.loads(entry)['report'])

    def test_reference_applies_despite_text_digest_difference(self):
        image = require_image('10.60')[1]
        # Live text can differ from the reference dump (runtime patches); the
        # value comparison, not the digest, decides verification.
        references = self.root / 'digest-references'
        shutil.copytree(self.source / 'ps5/fw/reference', references)
        path = references / '10.60.json'
        reference = json.loads(path.read_text())
        reference['identity']['masked_text_sha256'] = '0' * 64
        path.write_text(json.dumps(reference, sort_keys=True) + '\n')
        build_dir = self.root / 'digest-build'
        built = call('python3', 'ps5/build_discover.py', '--host', '--out-dir', build_dir,
                     '--recipes-dir', self.source / 'ps5/fw/recipes',
                     '--registry', self.source / 'ps5/fw/registry.json',
                     '--ids-header', self.source / 'core/target/ps5/ps5_fw_ids.h',
                     '--references-dir', references)
        self.assertEqual(built.returncode, 0, built.stderr)
        cache_dir = self.root / 'digest'
        host = call(build_dir / 'discover-host', '--image', image,
                    '--cache-dir', cache_dir, '--base', CORPUS['base'], '--firmware', CORPUS['firmware'],
                    '--soc-id', CORPUS['soc_id'], '--text-end', CORPUS['text_end'], timeout=300)
        self.assertEqual(host.returncode, 0, host.stderr)
        entry = json.loads(entries(cache_dir)[0].read_text())
        self.assertEqual(entry['state'], 'verified')
        self.assertIn('differs from the reference dump', entry['report'] + json.dumps(entry['results']))
        self.assertIsNone(last_run(cache_dir)['error'])

    def test_discovered_entry_upgrades_to_verified_on_rerun(self):
        image = require_image('10.60')[1]
        # The console already holds a `discovered` entry from fwdisc.3; the next
        # run with an applicable reference must verify that same entry.
        references = self.root / 'none-references'
        shutil.copytree(self.source / 'ps5/fw/reference', references)
        path = references / '10.60.json'
        reference = json.loads(path.read_text())
        reference['identity']['build'] += ' unmatched'
        path.write_text(json.dumps(reference, sort_keys=True) + '\n')
        first = self.root / 'upgrade-first'
        built = call('python3', 'ps5/build_discover.py', '--host', '--out-dir', first,
                     '--recipes-dir', self.source / 'ps5/fw/recipes',
                     '--registry', self.source / 'ps5/fw/registry.json',
                     '--ids-header', self.source / 'core/target/ps5/ps5_fw_ids.h',
                     '--references-dir', references)
        self.assertEqual(built.returncode, 0, built.stderr)
        cache_dir = self.root / 'upgrade'
        args = ('--image', image, '--cache-dir', cache_dir, '--base', CORPUS['base'],
                '--firmware', CORPUS['firmware'], '--soc-id', CORPUS['soc_id'], '--text-end', CORPUS['text_end'])
        self.assertEqual(call(first / 'discover-host', *args, timeout=300).returncode, 0)
        before = entries(cache_dir)
        self.assertEqual(json.loads(before[0].read_text())['state'], 'discovered')
        again = call(self.exe, *args, timeout=300)
        self.assertEqual(again.returncode, 0, again.stderr)
        self.assertEqual(entries(cache_dir), before)
        self.assertEqual(json.loads(before[0].read_text())['state'], 'verified')

    def test_missing_optional_recipes_keep_the_firmware_usable(self):
        _, image = require_image('10.60')
        gone = ('ps5.off.hid_pad_entry.class', 'ps5.off.td_blocked')
        recipes = self.root / 'recipes-without'
        shutil.copytree(self.source / 'ps5/fw/recipes', recipes)
        for path in recipes.glob('*.json'):
            fragment = json.loads(path.read_text())
            if any(r['id'] in gone for r in fragment.get('recipes', [])):
                fragment['recipes'] = [r for r in fragment['recipes'] if r['id'] not in gone]
                path.write_text(json.dumps(fragment))
        build = self.root / 'build-without'
        result = call('python3', 'ps5/build_discover.py', '--host', '--out-dir', build, '--recipes-dir', recipes,
                      '--registry', self.source / 'ps5/fw/registry.json',
                      '--ids-header', self.source / 'core/target/ps5/ps5_fw_ids.h',
                      '--references-dir', self.source / 'ps5/fw/reference')
        self.assertEqual(result.returncode, 0, result.stderr)
        cache_dir = self.root / 'without'
        host = call(build / 'discover-host', '--image', image, '--cache-dir', cache_dir,
                    '--base', CORPUS['base'], '--firmware', CORPUS['firmware'],
                    '--soc-id', CORPUS['soc_id'], '--text-end', CORPUS['text_end'], timeout=300)
        self.assertEqual(host.returncode, 0, host.stderr)
        entry = entries(cache_dir)[0].read_bytes()
        cache = json.loads(entry)
        self.assertEqual(cache['state'], 'verified')
        for rid in gone:
            self.assertNotIn(rid, cache['values'])

        output, length = ctypes.c_void_p(), ctypes.c_size_t()
        self.assertEqual(self.table.ps5_fw_table_build(entry, len(entry), ctypes.byref(output), ctypes.byref(length)), 0)
        wire = ctypes.string_at(output, length.value)
        names = [r['id'] for r in json.loads((self.source / 'ps5/fw/registry.json').read_text())['records']]
        for rid in gone:
            at = 96 + 8 * names.index(rid)
            self.assertEqual(wire[at:at + 8], b'\xff' * 8, rid)     # PS5_FW_ABSENT: the feature that needs it is off

    def test_data_mutation_fails_reference_with_id_report(self):
        source_image = require_image('10.60')[1]
        image = self.root / 'mutated-1060.bin'
        shutil.copyfile(source_image, image)
        records = {r['id']: r for r in json.loads((self.source / 'ps5/fw/registry.json').read_text())['records']}
        sysent = int(records['loader.profile.sysent_offset']['value'], 16)
        stride = int(records['kabi.size.sysent']['value'], 16)
        field = int(records['kabi.offset.sysent.sy_call']['value'], 16)
        original = sysent + 20 * stride + field
        replacement = sysent + 21 * stride + field
        with image.open('r+b') as fp:
            fp.seek(original)
            previous = int.from_bytes(fp.read(8), 'little')
            self.assertEqual(previous - int(CORPUS['base'], 16),
                             int(records['ps5.func.thunk_sys_getpid_offset']['value'], 16))
            fp.seek(replacement)
            alternate = fp.read(8)
            self.assertNotEqual(alternate, previous.to_bytes(8, 'little'))
            fp.seek(original)
            fp.write(alternate)
        cache_dir = self.root / 'mutated'
        host = call(self.exe, '--image', image, '--cache-dir', cache_dir,
                    '--base', CORPUS['base'], '--firmware', CORPUS['firmware'],
                    '--soc-id', CORPUS['soc_id'], '--text-end', CORPUS['text_end'], timeout=300)
        self.assertEqual(host.returncode, 1, host.stderr)
        cache = json.loads(entries(cache_dir)[0].read_text())
        self.assertTrue(cache['resolution']['go'])
        self.assertEqual(cache['state'], 'failed:verify:reference')
        self.assertEqual(cache['results'][0]['result'], 'fail')
        self.assertIn('ps5.func.thunk_sys_getpid_offset', cache['report'])
        self.assertEqual(cache['resolution']['ids']['ps5.func.thunk_sys_getpid_offset']['value'],
                         hex(int.from_bytes(alternate, 'little') - int(CORPUS['base'], 16)))
        run = last_run(cache_dir)
        self.assertEqual((run['exit'], run['state']), (1, 'failed:verify:reference'))

    def test_key_changes_with_image_and_recipe_digest(self):
        # Tiny image checks the executable's key path without repeating the
        # full-image gate. The second binary embeds a changed recipe digest.
        image = self.root / 'tiny.bin'
        data = bytearray(32768)
        data[12000:12000 + 46] = b'r222754/releases/10.60 Jan 16 2025 02:17:16\x00'
        image.write_bytes(data)
        paths = []
        for index in (0, 1):
            data[8] = index
            image.write_bytes(data)
            target = self.root / f'key-{index}'
            result = call(self.exe, '--image', image, '--cache-dir', target,
                          '--base', CORPUS['base'], '--firmware', CORPUS['firmware'],
                          '--soc-id', CORPUS['soc_id'], '--text-end', '0x2000', timeout=30)
            self.assertIn(result.returncode, (0, 1), result.stderr)
            paths.append(entries(target)[0])
        self.assertNotEqual(paths[0].stem, paths[1].stem)
        recipes = self.root / 'altered-recipes'
        shutil.copytree(self.source / 'ps5/fw/recipes', recipes)
        fragment = next(recipes.glob('*.json'))
        fragment.write_bytes(fragment.read_bytes() + b' ')
        alternate = self.root / 'other-build'
        built = call('python3', 'ps5/build_discover.py', '--host',
                     '--out-dir', alternate, '--recipes-dir', recipes,
                     '--registry', self.source / 'ps5/fw/registry.json',
                     '--ids-header', self.source / 'core/target/ps5/ps5_fw_ids.h',
                     '--references-dir', self.source / 'ps5/fw/reference')
        self.assertEqual(built.returncode, 0, built.stderr)
        changed = self.root / 'key-recipe'
        result = call(alternate / 'discover-host', '--image', image, '--cache-dir', changed,
                      '--base', CORPUS['base'], '--firmware', CORPUS['firmware'],
                      '--soc-id', CORPUS['soc_id'], '--text-end', '0x2000', timeout=30)
        self.assertIn(result.returncode, (0, 1), result.stderr)
        other = entries(changed)[0]
        self.assertNotEqual(paths[1].stem, other.stem)
        self.assertNotEqual(json.loads(paths[1].read_text())['identity']['recipes_sha256'],
                            json.loads(other.read_text())['identity']['recipes_sha256'])


class CacheState(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.work = tempfile.TemporaryDirectory(prefix='fwcache-')
        cls.source = snapshot_sources()
        cls.libpath = Path(cls.work.name) / 'fwcache.so'
        result = call('cc', '-shared', '-fPIC', '-std=c11', '-O2', '-I', cls.source / 'core/target/ps5',
                      ROOT / 'ps5/fw/discover/fwcache.c', '-o', cls.libpath)
        if result.returncode:
            raise AssertionError(f'fwcache build exit {result.returncode}: {result.stderr}')
        cls.lib = ctypes.CDLL(str(cls.libpath))
        lib = cls.lib
        lib.fwcache_open.argtypes = [ctypes.c_char_p] * 5
        lib.fwcache_open.restype = ctypes.c_void_p
        lib.fwcache_close.argtypes = [ctypes.c_void_p]
        lib.fwcache_resolution.argtypes = [ctypes.c_void_p, ctypes.c_char_p]
        lib.fwcache_order.argtypes = [ctypes.c_void_p, ctypes.c_char_p]
        lib.fwcache_discovered.argtypes = [ctypes.c_void_p, ctypes.c_int, ctypes.c_char_p]
        lib.fwcache_begin.argtypes = [ctypes.c_void_p, ctypes.c_size_t]
        lib.fwcache_complete.argtypes = [ctypes.c_void_p, ctypes.c_size_t, ctypes.c_int, ctypes.c_char_p]
        lib.fwcache_verified.argtypes = [ctypes.c_void_p]
        lib.fwcache_state.argtypes = [ctypes.c_void_p]
        lib.fwcache_state.restype = ctypes.c_char_p
        lib.fwcache_next_test.argtypes = [ctypes.c_void_p]
        lib.fwcache_next_test.restype = ctypes.c_size_t

    @classmethod
    def tearDownClass(cls):
        cls.work.cleanup()

    def opening(self, name):
        identity = b'{"firmware":"0x10600006"}'
        key = hashlib.sha256(identity).hexdigest().encode()
        ptr = self.lib.fwcache_open(str(Path(self.work.name) / name).encode(),
                                    key, identity, b'{}', ORDER.encode())
        self.assertTrue(ptr)
        return ptr

    def killed_child(self, name, action):
        pid = os.fork()
        if pid == 0:
            ptr = self.opening(name)
            action(ptr)
            os.kill(os.getpid(), signal.SIGKILL)
        waited, status = os.waitpid(pid, 0)
        self.assertEqual(waited, pid)
        self.assertEqual(os.WTERMSIG(status), signal.SIGKILL)

    def test_kill_at_each_transition_and_durable_results(self):
        lib = self.lib
        for killed in range(10):
            name = f'transition-{killed}.json'
            actions = [lambda c: None,
                       lambda c: lib.fwcache_resolution(c, b'{"go":true}'),
                       lambda c: lib.fwcache_discovered(c, 1, b'ok'),
                       lambda c: lib.fwcache_begin(c, 0),
                       lambda c: lib.fwcache_complete(c, 0, 1, b'first passed'),
                       lambda c: lib.fwcache_begin(c, 1),
                       lambda c: lib.fwcache_complete(c, 1, 1, b'second passed'),
                       lambda c: lib.fwcache_begin(c, 2),
                       lambda c: lib.fwcache_complete(c, 2, 1, b'third passed'),
                       lambda c: lib.fwcache_verified(c)]
            def child(c):
                for step in actions[:killed + 1]:
                    self.assertEqual(step(c), 0 if step is not actions[0] else None)
            self.killed_child(name, child)
            entry = json.loads((Path(self.work.name) / name).read_text())
            ptr = self.opening(name)
            resumed = json.loads((Path(self.work.name) / name).read_text())
            if killed in (3, 5, 7):
                culprit = {3: 0, 5: 1, 7: 2}[killed]
                self.assertEqual(lib.fwcache_state(ptr).decode(), f'failed:verify {culprit}')
                self.assertIn('unfinished test ' + str(culprit), resumed['report'])
                self.assertEqual(len(resumed['results']), culprit)
                self.assertEqual(resumed['test_order'], json.loads(ORDER))
            else:
                self.assertEqual(entry['state'], resumed['state'])
            lib.fwcache_close(ptr)
        for state in ('failed:discovery', 'failed:verify 0'):
            name = 'killed-' + state.replace(':', '-') + '.json'
            def failing(c):
                self.assertEqual(lib.fwcache_discovered(c, state != 'failed:discovery', b'failure'), 0)
                if state == 'failed:verify 0':
                    self.assertEqual(lib.fwcache_begin(c, 0), 0)
                    self.assertEqual(lib.fwcache_complete(c, 0, 0, b'bad result'), 0)
            self.killed_child(name, failing)
            ptr = self.opening(name)
            self.assertEqual(lib.fwcache_state(ptr).decode(), state)
            lib.fwcache_close(ptr)

    def test_full_success_and_failure(self):
        lib = self.lib
        ptr = self.opening('finished.json')
        self.assertEqual(lib.fwcache_discovered(ptr, 1, b'found'), 0)
        for i in range(3):
            self.assertEqual(lib.fwcache_begin(ptr, i), 0)
            self.assertEqual(lib.fwcache_complete(ptr, i, 1, ('case %d' % i).encode()), 0)
        self.assertEqual(lib.fwcache_verified(ptr), 0)
        lib.fwcache_close(ptr)
        ptr = self.opening('finished.json')
        self.assertEqual(lib.fwcache_state(ptr), b'verified')
        self.assertEqual(lib.fwcache_next_test(ptr), 3)
        lib.fwcache_close(ptr)
        ptr = self.opening('failed.json')
        self.assertEqual(lib.fwcache_discovered(ptr, 1, b'found'), 0)
        self.assertEqual(lib.fwcache_begin(ptr, 0), 0)
        self.assertEqual(lib.fwcache_complete(ptr, 0, 0, b'unexpected return'), 0)
        self.assertEqual(lib.fwcache_state(ptr), b'failed:verify 0')
        self.assertNotEqual(lib.fwcache_begin(ptr, 1), 0)
        lib.fwcache_close(ptr)
        self.assertEqual(json.loads((Path(self.work.name) / 'failed.json').read_text())['results'][0]['result'], 'fail')
        ptr = self.opening('discovery-failed.json')
        self.assertEqual(lib.fwcache_discovered(ptr, 0, b'copyout refused'), 0)
        lib.fwcache_close(ptr)
        ptr = self.opening('discovery-failed.json')
        self.assertEqual(lib.fwcache_state(ptr), b'failed:discovery')
        self.assertNotEqual(lib.fwcache_begin(ptr, 0), 0)
        lib.fwcache_close(ptr)
        self.assertEqual(json.loads((Path(self.work.name) / 'discovery-failed.json').read_text())['report'],
                         'copyout refused')


    def test_verified_cache_builds_wire_table(self):
        # This fixture uses the real complete 10.60 registry, not a mocked
        # subset. The C cache writer emits values, and the C loader builder
        # must consume that exact on-disk entry before its wire validator.
        records = json.loads((self.source / 'ps5/fw/registry.json').read_text())['records']
        ids = {r['id']: {'status': 'resolved', 'value': r['value']} for r in records}
        header = (self.source / 'core/target/ps5/ps5_fw_ids.h').read_text()
        id_hash = re.search(r'#define PS5_FW_ID_SET_SHA256 "([0-9a-f]{64})"', header).group(1)
        kimports = int(re.search(r'#define LKL_KIMPORTS_VERSION\s+(\d+)u', (ROOT / 'core/include/lkl_kimports.h').read_text()).group(1))
        kabi = int(re.search(r'#define LKL_KABI_VERSION\s+(\d+)u', (ROOT / 'core/include/lkl_kabi.h').read_text()).group(1))
        identity = {'firmware': CORPUS['firmware'], 'soc_id': CORPUS['soc_id'],
                    'build': 'r222754/releases/10.60', 'masked_text_sha256': '0' * 64,
                    'recipes_sha256': '1' * 64, 'id_set_sha256': id_hash,
                    'kimports_version': kimports, 'kabi_version': kabi, 'table_schema': 1}
        compact = lambda value: json.dumps(value, separators=(',', ':')).encode()
        encoded = compact(identity)
        key = hashlib.sha256(encoded).hexdigest()
        path = Path(self.work.name) / 'builder-cache.json'
        ptr = self.lib.fwcache_open(str(path).encode(), key.encode(), encoded,
                                    compact({'ids': ids}), ORDER.encode())
        self.assertTrue(ptr)
        self.assertEqual(self.lib.fwcache_discovered(ptr, 1, b'golden values'), 0)
        for i in range(3):
            self.assertEqual(self.lib.fwcache_begin(ptr, i), 0)
            self.assertEqual(self.lib.fwcache_complete(ptr, i, 1, b'host fixture'), 0)
        self.assertEqual(self.lib.fwcache_verified(ptr), 0)
        self.lib.fwcache_close(ptr)
        entry = path.read_bytes()
        self.assertEqual(json.loads(entry)['values'], {r['id']: r['value'] for r in records})
        wrapper = '#include "ps5/fw/table/ps5_fw_table.h"\nint validate_wire(const void *p,size_t n){return ps5_fw_table_validate(p,n);}\n'
        library = Path(self.work.name) / 'table.so'
        result = subprocess.run(['cc', '-shared', '-fPIC', '-std=c11', '-O2', '-I', str(self.source),
                                 '-x', 'c', '-', str(self.source / 'ps5/fw/table/ps5_fw_table_build.c'),
                                 '-o', str(library)], input=wrapper, capture_output=True, text=True)
        self.assertEqual(result.returncode, 0, result.stderr)
        table = ctypes.CDLL(str(library))
        table.ps5_fw_table_build.argtypes = [ctypes.c_char_p, ctypes.c_size_t,
                                             ctypes.POINTER(ctypes.c_void_p), ctypes.POINTER(ctypes.c_size_t)]
        table.validate_wire.argtypes = [ctypes.c_void_p, ctypes.c_size_t]
        table.validate_wire.restype = ctypes.c_int
        output, length = ctypes.c_void_p(), ctypes.c_size_t()
        self.assertEqual(table.ps5_fw_table_build(entry, len(entry), ctypes.byref(output),
                                                   ctypes.byref(length)), 0)
        try:
            self.assertGreater(length.value, 100)
            self.assertEqual(table.validate_wire(output, length.value), 0)
        finally:
            libc = ctypes.CDLL(None)
            libc.free.argtypes = [ctypes.c_void_p]
            libc.free(output)



def main():
    """Every case in a process of its own, four at a time: each scans a whole kernel image (10 to 45 s), four minutes one after the other."""
    if len(sys.argv) > 1:
        return unittest.main()
    if not (ROOT / 'ps5/fwscan/build/ps5-fwscan').exists():
        subprocess.run(['make', '-C', str(ROOT / 'ps5/fwscan')], check=True, stdout=subprocess.DEVNULL)
    names = [f'{case.__name__}.{name}' for case in (DiscoveryHost, CacheState) for name in unittest.defaultTestLoader.getTestCaseNames(case)]
    with ThreadPoolExecutor(4) as pool:
        results = list(pool.map(lambda name: subprocess.run([sys.executable, __file__, name], capture_output=True, text=True), names))
    for name, result in zip(names, results):
        print(f'{"ok  " if result.returncode == 0 else "FAIL"} {name}{" (skipped)" if "skipped=" in result.stderr else ""}')
        if result.returncode:
            print(result.stdout + result.stderr)
    return int(any(result.returncode for result in results))


if __name__ == '__main__':
    sys.exit(main())
