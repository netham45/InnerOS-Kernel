#!/usr/bin/env python3
"""Host proof for PHASE3_LOCAL_SYNC (ps5/loader-patches/standalone-99zz-local-sync.patch): (1) the handler bytes the knob builds are compiled from the staged patched source, disassembled, and
checked instruction by instruction (cpu check, interrupts off around exactly two CR4 writes that flip and restore PGE, no call, no IPI routine, failure path = error return without any flush);
(2) the pin touches THIS thread only (no cpuset(2) = no process-wide change) and restores the saved mask; (3) p3_reinit checks the layout (no NX->X page) and pins BEFORE FINI and unpins
after reinit_run, the fresh path pins right after the exec page and unpins after the install; (4) knob off: none of it is present and the stock all-CPU builder is untouched."""
from pathlib import Path
import re
import subprocess
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'ps5'))
sys.path.insert(0, str(ROOT / 'tests'))
import build_module_loader as bml  # noqa: E402
from ps5_loader_hold_pp import preprocess, function_body  # noqa: E402

CHAIN = sorted(['00-build-knobs', '10-ack-channel', '30-segment-permissions', '40-core-mode', '60-reinit', '70-session-mode', '80-session-loop', '89-ml-lib', '90-cfi-diag', '92-sync-pmap-arg',
                '93-bootstrap-harden', '94-prev-ring', '95-unquarantine', '96-dead-attachment', '97-sync-before-marker', '98-core-stage3', '99-session-syscall', '99y-temp-route-trace',
                '99z-fresh-path-acks', '99h-reinit-hold', '99zz-local-sync'])
BASE = {'PHASE3_ACK_CHANNEL', 'PHASE3_REINIT', 'PHASE3_SYNC_PMAP', 'PHASE3_TEMP_TRACE', 'PHASE3_SESSION_MODE', 'PHASE3_SESSION_LOOP', 'PHASE3_CORE_MODE', 'PHASE3_SEGMENT_PERMISSIONS'}
RETVAL = 0x398


class LocalSync(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory(dir=ROOT / 'build')
        out = Path(cls.tmp.name)
        bml.stage_source(bml.DEFAULT_SOURCE, out)
        bml.apply_patches(out / 'src', CHAIN)
        cls.rt = (out / 'src' / 'phase3_runtime1060.c').read_text()
        cls.re = (out / 'src' / 'loader_reinit1060.inc').read_text()
        cls.bs = (out / 'src' / 'loader_bootstrap1060.inc').read_text()
        cls.out = out

    @classmethod
    def tearDownClass(cls):
        cls.tmp.cleanup()

    def handler_bytes(self, cpu, pinned=True):
        on = preprocess(self.rt, BASE | {'PHASE3_LOCAL_SYNC'})
        probe = function_body(on, 'build_local_cpu_probe')
        vis = function_body(on, 'build_visibility_handler')
        c = f'''#include <stdint.h>
#include <stdio.h>
#include <string.h>
#define TEMP_HANDLER_MAX 192U
static struct {{ uint32_t thread_retval0_offset; }} g_fw1060_profile = {{ {RETVAL} }};
static int g_local_cpu = {cpu};
static int g_pin_active = {1 if pinned else 0};
static size_t append(uint8_t *out, size_t at, const void *bytes, size_t count) {{ memcpy(out + at, bytes, count); return at + count; }}
{probe}
{vis}
int main(void) {{
  uint8_t a[TEMP_HANDLER_MAX] = {{0}}, b[TEMP_HANDLER_MAX] = {{0}};
  size_t pa = build_local_cpu_probe(a), pb = build_visibility_handler(b, 0x1234);
  printf("%zu\\n", pa); for (size_t i = 0; i < pa; ++i) printf("%02x", a[i]); printf("\\n");
  printf("%zu\\n", pb); for (size_t i = 0; i < pb; ++i) printf("%02x", b[i]); printf("\\n");
  return 0;
}}
'''
        src = self.out / f'h{cpu}{pinned}.c'
        src.write_text(c)
        exe = self.out / f'h{cpu}{pinned}'
        r = subprocess.run(['gcc', '-std=gnu11', '-Wall', '-Werror', '-Wno-unused-function', str(src), '-o', str(exe)], capture_output=True, text=True)
        self.assertEqual(r.returncode, 0, r.stderr)
        lines = subprocess.run([str(exe)], capture_output=True, text=True).stdout.split('\n')
        return int(lines[0]), bytes.fromhex(lines[1]), int(lines[2]), bytes.fromhex(lines[3])

    def disasm(self, data):
        f = self.out / 'd.bin'
        f.write_bytes(data)
        out = subprocess.run(['objdump', '-D', '-b', 'binary', '-m', 'i386:x86-64', '-M', 'intel', str(f)], capture_output=True, text=True).stdout
        ins = []
        for l in out.split('\n'):
            m = re.match(r'\s*([0-9a-f]+):\t([0-9a-f ]+)\t(.*)', l)
            if m:
                ins.append((int(m.group(1), 16), m.group(3).strip()))
        return ins

    def test_the_handler_is_exactly_a_pinned_local_flush(self):
        _, probe, size, h = self.handler_bytes(5)
        self.assertEqual(len(h), size)
        ins = self.disasm(h)
        text = [t for _, t in ins]
        want = ['push   rbx', 'mov    rbx,rdi', 'mov    eax,DWORD PTR gs:0x34', 'cmp    eax,0x5', 'jne', 'pushf', 'cli', 'mov    rax,cr4', 'mov    rcx,rax',
                'xor    rcx,0x80', 'mov    cr4,rcx', 'mov    cr4,rax', 'popf', f'mov    QWORD PTR [rbx+{RETVAL:#x}],0x0', 'xor    eax,eax', 'pop    rbx', 'ret', 'mov    eax,0x1', 'pop    rbx', 'ret']
        self.assertEqual(len(text), len(want), text)
        for got, w in zip(text, want):
            self.assertTrue(got.startswith(w), (got, w))
        # the CPU check jumps to the failure path (mov eax,1) and the failure path contains no flush
        jne_at = next(a for a, t in ins if t.startswith('jne'))
        target = int(next(t for a, t in ins if a == jne_at).split()[-1], 16)
        self.assertEqual(dict(ins)[target], 'mov    eax,0x1')
        self.assertEqual(sum(1 for t in text if 'cr4' in t), 3)                 # one read, two writes (flip, restore)
        for forbidden in ('call', 'wbinvd', 'invlpg', 'invpcid', 'cr3', 'mfence'):
            self.assertFalse(any(forbidden in t for t in text), forbidden)
        # the cpu number is a 32-bit immediate: another pinned CPU changes only that
        _, _, _, h9 = self.handler_bytes(9)
        self.assertEqual(h9[len(h) - len(h9):] if len(h9) == len(h) else b'', h9)
        self.assertEqual([i for i, (a, b) in enumerate(zip(h, h9)) if a != b], [h.index(b'\x3d\x05\x00\x00\x00') + 1])

    def test_probe_returns_the_cpu_id_and_flushes_nothing(self):
        _, probe, _, _ = self.handler_bytes(5)
        text = [t for _, t in self.disasm(probe)]
        self.assertEqual(text, ['push   rbx', 'mov    rbx,rdi', 'mov    eax,DWORD PTR gs:0x34', f'mov    QWORD PTR [rbx+{RETVAL:#x}],rax', 'xor    eax,eax', 'pop    rbx', 'ret'])

    def test_unpinned_builds_nothing(self):
        _, _, size, _ = self.handler_bytes(-1, pinned=False)
        self.assertEqual(size, 0)                    # every caller treats a zero-size handler as failure (never an unpinned flush)

    def test_pin_is_this_thread_only_and_restores(self):
        on = preprocess(self.rt, BASE | {'PHASE3_LOCAL_SYNC'})
        pin = function_body(on, 'local_sync_pin')
        unpin = function_body(on, 'local_sync_unpin')
        self.assertNotIn('cpuset(&', pin)                                          # no process-wide cpuset(2)
        self.assertIn('CPU_WHICH_TID,-1', pin)                                     # THIS thread
        self.assertNotIn('CPU_WHICH_PID', pin + unpin)
        self.assertNotIn('CPU_WHICH_CPUSET', pin + unpin)
        self.assertIn('&g_pin_saved', unpin)                                       # the saved mask comes back
        self.assertIn('g_local_cpu=-1', unpin)                                     # later handler builds fail after unpin

    def test_orchestration_order(self):
        on = preprocess(self.re, BASE | {'PHASE3_LOCAL_SYNC'})
        body = function_body(on, 'p3_reinit')
        self.assertLess(body.index('rp_nx_to_x_pages'), body.index('local_sync_pin'))
        self.assertLess(body.index('local_sync_pin'), body.index('reinit_run('))
        self.assertLess(body.index('reinit_run('), body.index('local_sync_unpin'))
        self.assertIn('"reinit-refused", 11', body)                                 # layout change: refused before anything is touched
        self.assertIn('"reinit-refused", 12', body)                                 # pin failed: refused before anything is touched
        fresh = preprocess(self.rt, BASE | {'PHASE3_LOCAL_SYNC'})
        a, b, c = fresh.index('local_sync_pin(client,cave,&page)'), fresh.index('p3_install(client,cave,&page,&pre,flat,flat_size)'), fresh.index('local_sync_unpin(client);\nfresh_unpinned_done')
        self.assertTrue(a < b < c)
        self.assertLess(fresh.index('fresh-exec-page-done'), a)

    def test_bootstrap_sync_runs_two_tiny_local_sequences_and_no_sony_routine(self):
        on = preprocess(self.bs, BASE | {'PHASE3_LOCAL_SYNC', 'PHASE3_BOOTSTRAP_HARDEN'})
        sync = function_body(on, 'loader_sync_before_first_exec')
        self.assertNotIn('sync_targets', sync)
        self.assertNotIn('all_core', sync)
        self.assertNotIn('movabs rdi', sync)
        self.assertIn('if (!g_pin_active)', sync)                                  # only valid for the pinned thread
        self.assertIn('probe_first == probe_last', sync)                           # the pin held between the two probes
        arrays = dict(re.findall(r'static const uint8_t (local_\w+)\[\] = \{([^}]*)\};', sync))
        self.assertEqual(sorted(arrays), ['local_flush', 'local_probe'])
        code = {k: bytes(int(x, 16) for x in re.findall(r'0x[0-9a-fA-F]{2}', v)) for k, v in arrays.items()}
        for k, v in code.items():
            self.assertLessEqual(len(v), 32, k)                                    # FW1060_LANDING_BYTES: the stock landing is 32 bytes of int3
        self.assertEqual([t for _, t in self.disasm(code['local_probe'])], ['mov    eax,DWORD PTR gs:0x34', 'ret'])
        want = ['mov    rax,cr4', 'mov    rcx,rax', 'xor    rcx,0x80', 'mov    cr4,rcx', 'mov    cr4,rax', 'ret']
        self.assertEqual([t for _, t in self.disasm(code['local_flush'])], want)
        self.assertIn('#define LOADER_SYNC_STEPS 3u', on)                          # probe, flush, probe
        prep = function_body(on, 'loader_prepare_exec_page')
        self.assertLess(prep.index('local_sync_pin_begin'), prep.index('pipe2'))   # pinned BEFORE the pipe page is first touched
        off = preprocess(self.bs, BASE | {'PHASE3_BOOTSTRAP_HARDEN'})
        self.assertIn('sync_targets', function_body(off, 'loader_sync_before_first_exec'))
        self.assertNotIn('local_sync', off)

    def test_knob_off_is_the_stock_builder(self):
        off = preprocess(self.rt, BASE)
        self.assertNotIn('local_sync_pin', off)
        self.assertNotIn('g_local_cpu', off)
        self.assertIn('all_core_guest_tlb_offset', function_body(off, 'build_visibility_handler'))
        self.assertNotIn('local_sync', preprocess(self.re, BASE))


if __name__ == '__main__':
    unittest.main()
