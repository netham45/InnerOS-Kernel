#!/usr/bin/env python3
"""Execute a REAL packed PS5 core container on the host under the page permissions the loader (option A) would publish.

The container is loaded exactly as `phase3_blob_load` + the journal's final leaves do: a zeroed 64 MiB anonymous mapping, every
segment copied to `base + image_offset`, then each 4 KiB page gets the loader's final class (the REAL loader_segment_final_leaf,
via tests/ps5_loader_perm_ref.c): RX = PROT_READ|PROT_EXEC, RW = PROT_READ|PROT_WRITE (NX), RO = PROT_READ.  The shim entries are
then called with the loader's argument shapes over a fake 10.60 kernel (td -> proc -> sysentvec -> table in ctypes memory).
A store into an RX/RO page, a jump into a non-executable page, or any fault is a SIGSEGV: the child process dies and the test
fails with the signal - the host analogue of the kernel page fault the console would take.

  M1 container (PS5_CORE_STAGES=0): init, hello, FINI, EINVAL ops; nothing but td_retval is written.
  M2a container built with PS5_EXTRA_CFLAGS=-DPS5_HOST_TEST=1 (user-space pointers accepted; otherwise identical sources):
      stages 0 -> 1 -> 2 then FINI in one image (real 70k-entry self-relocation, real tables, real INIT, real LIFECYCLE seal),
      stage 2 directly on a fresh image, FINI on a fresh image, bad-argument rejections, ring decoded with ps5/core_ring.py.

    python3 tests/ps5_blob_exec_host.py CONTAINER [--stages] [out.json]
"""
import argparse
import ctypes
import json
import os
from pathlib import Path
import subprocess
import struct
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'core/build'))
sys.path.insert(0, str(ROOT / 'ps5'))

HELLO, FINI = 0x0301060a11, 0x0301060a1f
MAGIC = 0x3145524f434c4b4c
TEXT, DATA = 0x10000000, 0x20000000
PROT = {'RX': 1 | 4, 'RW': 1 | 2, 'RO': 1}


def status(maxs, done, req, code):
    return (0x5035 << 48) | (maxs << 40) | (done << 32) | (req << 24) | code


class Kernel:
    """td -> proc -> sysentvec -> sysent table of the 10.60 layout (docs/PS5_RESEARCH_ANSWERS.md 3, 4)."""

    def __init__(self):
        self.td = (ctypes.c_ubyte * 0x800)()
        self.proc = (ctypes.c_ubyte * 0xc00)()
        self.vec = (ctypes.c_ubyte * 0x120)()
        self.table = (ctypes.c_ubyte * (734 * 48))()
        ctypes.memset(self.td, 0xA5, 0x800)
        struct.pack_into('<Q', self.td, 8, ctypes.addressof(self.proc))
        struct.pack_into('<Q', self.proc, 0xa00, ctypes.addressof(self.vec))
        struct.pack_into('<i', self.vec, 0, 734)
        struct.pack_into('<Q', self.vec, 8, ctypes.addressof(self.table))
        struct.pack_into('<Q', self.vec, 0xb0, TEXT + 0x42ce70)
        struct.pack_into('<Q', self.vec, 0x108, ctypes.addressof(self.vec))
        for i in range(734):
            struct.pack_into('<Q', self.table, i * 48 + 8, 0xdead0000 + i)
        self.uap = (ctypes.c_ulonglong * 8)()

    def retval(self, n):
        return struct.unpack_from('<Q', self.td, 0x408 + 8 * n)[0]


class Image:
    def __init__(self, container, runs):
        from loader_blob import validate
        code, view = validate(container)
        assert code == 0, code
        self.view = view
        libc = ctypes.CDLL(None, use_errno=True)
        libc.mmap.restype = ctypes.c_void_p
        libc.mmap.argtypes = [ctypes.c_void_p, ctypes.c_size_t, ctypes.c_int, ctypes.c_int, ctypes.c_int, ctypes.c_long]
        size = view['image_size']
        self.size = size
        self.base = libc.mmap(None, size, 3, 0x22, -1, 0)            # RW, MAP_PRIVATE|MAP_ANONYMOUS: zeroed
        assert self.base not in (None, ctypes.c_void_p(-1).value) and self.base % 4096 == 0
        for s in view['segments']:
            ctypes.memmove(self.base + s['image_offset'], container[s['file_offset']:s['file_offset'] + s['file_size']], s['file_size'])
        libc.mprotect.argtypes = [ctypes.c_void_p, ctypes.c_size_t, ctypes.c_int]
        for first, count, cls in runs:
            if libc.mprotect(self.base + first * 4096, count * 4096, PROT[cls]):
                raise OSError(ctypes.get_errno(), 'mprotect')
        proto = ctypes.CFUNCTYPE(ctypes.c_int, ctypes.c_void_p, ctypes.c_uint, ctypes.c_void_p, ctypes.c_void_p)
        self.dispatch = proto(self.base + view['dispatch_offset'])
        self.init = ctypes.CFUNCTYPE(ctypes.c_int, ctypes.c_void_p, ctypes.c_ulong, ctypes.c_ulong)(self.base + view['init_offset'])
        self.ctx = (ctypes.c_ubyte * 40)()
        struct.pack_into('<IIQQQQ', self.ctx, 0, 1, 40, 0x0000000300000001, self.base, size, 1 << 2)

    def call(self, kernel, op, stage=0, magic=MAGIC, text=TEXT, data=DATA):
        for i, v in enumerate((op, text, stage, data, 4242, magic)):
            kernel.uap[i] = v
        ctypes.memset(kernel.td, 0xA5, 0x800)
        struct.pack_into('<Q', kernel.td, 8, ctypes.addressof(kernel.proc))
        return self.dispatch(ctypes.addressof(self.ctx), op, ctypes.addressof(kernel.td), ctypes.addressof(kernel.uap))

    def ring(self):
        header = ctypes.string_at(self.base, 0x200)
        import core_ring
        log_off, log_size = core_ring.header_ring(header)
        return core_ring.decode(ctypes.string_at(self.base + log_off, log_size))[0]


def child_m1(container, runs):
    k = Kernel()
    img = Image(container, runs)
    out = {}
    out['init'] = img.init(ctypes.addressof(img.ctx), 0, 0)
    out['hello'] = [img.call(k, 2, magic=0), k.retval(0)]
    out['hello_with_magic'] = [img.call(k, 2), k.retval(0)]
    out['fini'] = [img.call(k, 3), k.retval(0)]
    out['einval'] = [img.call(k, op) for op in (0, 1, 4, 5)]
    return out


def child_stages(container, runs, scenario):
    k = Kernel()
    img = Image(container, runs)
    out = {'scenario': scenario, 'steps': []}

    def step(name, op, **kw):
        errno = img.call(k, op, **kw)
        out['steps'].append(dict(name=name, errno=errno, r0=k.retval(0), r1=k.retval(1)))

    out['init'] = img.init(ctypes.addressof(img.ctx), 0, 0)
    if scenario == 'ladder':
        step('plain hello (no magic)', 2, magic=0)
        step('stage0', 2, stage=0)
        step('stage1', 2, stage=1)
        step('stage2', 2, stage=2)
        step('fini', 3, magic=0)
        step('after fini hello', 2, stage=0)
        step('after fini fini', 3, magic=0)
    elif scenario == 'direct':
        step('stage2', 2, stage=2)
        step('fini', 3, magic=0)
    elif scenario == 'fini_only':
        step('fini', 3, magic=0)
        step('after', 2, stage=0)
    elif scenario == 'rejections':
        step('stage 9', 2, stage=9)
        step('bad text base', 2, stage=0, text=TEXT + 0x1000)
        step('unaligned data', 2, stage=0, data=DATA + 8)
        step('ok stage0', 2, stage=0)
    out['ring'] = img.ring() if scenario != 'fini_only' else ''
    return out


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument('container', type=Path)
    parser.add_argument('output', nargs='?', type=Path)
    parser.add_argument('--stages', action='store_true', help='the container is a PS5_CORE_STAGES=1 (or 2) build with PS5_HOST_TEST')
    parser.add_argument('--max-stage', type=int, default=2, choices=(2, 3, 4, 5, 6), help='highest stage the container contains: 2 (PS5_CORE_STAGES=1) or 6 (PS5_CORE_STAGES=2: stages 3 BOOT, 4 PROC, 5 CONTROL, 6 LADDER); stage 3 itself is never run here (it would call the host\'s non-kernel)')
    parser.add_argument('--child')
    args = parser.parse_args()
    container = args.container.read_bytes()
    sys.path.insert(0, str(ROOT / 'tests'))
    import ps5_blob_pack_host as pk
    with tempfile.TemporaryDirectory(prefix='ps5-exec-') as t:
        refs = pk.build_refs(Path(t))
        if not refs:
            print('skipped: the loader tree (~/ps5_module_loader) is not installed')
            return 2
        path = Path(t) / 'c.blob'
        path.write_bytes(container)
        runs = pk.c_runs(refs[1], path)
    if args.child:
        scenario = args.child
        result = child_m1(container, runs) if scenario == 'm1' else child_stages(container, runs, scenario)
        print(json.dumps(result))
        return 0
    failures = []

    def check(cond, message):
        if not cond:
            failures.append(message)
            print('FAIL', message)

    def run_child(scenario):
        proc = subprocess.run([sys.executable, __file__, str(args.container), *(['--stages'] if args.stages else []), '--child', scenario],
                              capture_output=True, text=True, timeout=300)
        if proc.returncode != 0:
            check(False, f'{scenario}: child died with {"signal %d" % -proc.returncode if proc.returncode < 0 else proc.returncode}: {proc.stderr[-400:]}')
            return None
        return json.loads(proc.stdout.strip().splitlines()[-1])

    record = {'test': 'ps5_blob_exec_host', 'container': str(args.container), 'results': {}}
    if not args.stages:
        r = run_child('m1')
        record['results']['m1'] = r
        if r:
            check(r['init'] == 0, 'init')
            check(r['hello'] == [0, HELLO] and r['hello_with_magic'] == [0, HELLO], f"hello {r['hello']}")
            check(r['fini'] == [0, FINI], f"fini {r['fini']}")
            check(r['einval'] == [22] * 4, 'EINVAL ops')
    else:
        maxs = args.max_stage
        r = run_child('ladder')
        record['results']['ladder'] = r
        if r:
            s = {x['name']: x for x in r['steps']}
            check(s['plain hello (no magic)']['r0'] == HELLO and s['plain hello (no magic)']['errno'] == 0, 'plain hello')
            check(s['stage0']['r1'] == status(maxs, 0, 0, 0), f"stage0 {s['stage0']['r1']:#x}")
            check(s['stage1']['r1'] == status(maxs, 1, 1, 0), f"stage1 {s['stage1']['r1']:#x}")
            check(s['stage2']['r1'] == status(maxs, 2, 2, 0), f"stage2 {s['stage2']['r1']:#x}")
            check(all(s[n]['r0'] == HELLO and s[n]['errno'] == 0 for n in ('stage0', 'stage1', 'stage2')), 'stage hello values')
            check(s['fini']['errno'] == 0 and s['fini']['r0'] == FINI and s['fini']['r1'] == status(maxs, 0, 0, 0), f"fini {s['fini']}")
            check(s['after fini hello']['errno'] == 6 and s['after fini fini']['errno'] == 6, 'sealed image answers ENXIO')
            ring = r['ring']
            for needle in (f'ps5: stage 2/{maxs} text=10000000 data=20000000', 'ps5: tables raw=', 'ps5: INIT ok state=1',
                           'BOOT imports: all bound (0 unadapted)', 'FINI ok (sealed)'):
                check(needle in ring, f'ring lacks {needle!r}')
            check('UNADAPTED import' not in ring, 'an import was called')
            print(ring)
        r = run_child('direct')
        record['results']['direct'] = r
        if r:
            s = {x['name']: x for x in r['steps']}
            check(s['stage2']['r1'] == status(maxs, 2, 2, 0), 'direct stage 2 on a fresh image')
            check(s['fini']['r0'] == FINI, 'fini after direct stage 2')
        r = run_child('fini_only')
        record['results']['fini_only'] = r
        if r:
            s = {x['name']: x for x in r['steps']}
            check(s['fini']['r0'] == FINI and s['fini']['errno'] == 0, 'FINI of a never-entered image')
            check(s['after']['errno'] == 6, 'sealed without ever relocating')
        r = run_child('rejections')
        record['results']['rejections'] = r
        if r:
            s = {x['name']: x for x in r['steps']}
            check(s['stage 9']['r1'] == status(maxs, 0, 9, 2), 'stage above max -> STAGE')
            check(s['bad text base']['r1'] == status(maxs, 0, 0, 5), 'wrong text base -> FETCH')
            check(s['unaligned data']['r1'] == status(maxs, 0, 0, 3), 'unaligned data base -> BASES')
            check(s['ok stage0']['r1'] == status(maxs, 0, 0, 0), 'stage 0 after rejections')
    print(f'ps5_blob_exec_host: {len(failures)} failures')
    record['failures'] = failures
    if args.output:
        args.output.write_text(json.dumps(record, indent=2) + '\n')
    return 1 if failures else 0


if __name__ == '__main__':
    sys.exit(main())
