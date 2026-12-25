#!/usr/bin/env python3
"""Host gate for the resident loader's read-only core booted probe and action routing."""
import json
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'ps5'))
sys.path.insert(0, str(ROOT / 'tests'))
import build_module_loader as bml  # noqa: E402
from ps5_loader_hold_pp import preprocess, function_body  # noqa: E402

RELEASE = json.loads((ROOT / 'ps5/release/loader.json').read_text())
# The release does not HOLD (a held core can be unbooted yet unprepared): every same-blob
# relaunch takes SOFT. The AUTO decision itself is still checked with HOLD on.
BASE = (set(RELEASE['knobs']) | {'PHASE3_REINIT_HOLD'}) - {'PHASE3_REINIT_AUTO'}


class Auto(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.temp = tempfile.TemporaryDirectory(dir=ROOT / 'build')
        cls.work = Path(cls.temp.name)
        bml.stage_source(bml.DEFAULT_SOURCE, cls.work)
        bml.apply_patches(cls.work / 'src', sorted(['00-build-knobs', *RELEASE['patches']]))
        cls.source = (cls.work / 'src/loader_reinit1060.inc').read_text()
        cls.runtime = (cls.work / 'src/phase3_runtime1060.c').read_text()

    @classmethod
    def tearDownClass(cls):
        cls.temp.cleanup()

    def test_status_probe_and_decisions(self):
        source = preprocess(self.source, BASE | {'PHASE3_REINIT_AUTO'})
        probe = function_body(source, 'reinit_core_booted')
        route = function_body(source, 'p3_reinit')
        self.assertIn('kernel_copyout(image + 240, &offset', probe)
        self.assertIn('kernel_copyout(image + offset, &value', probe)
        self.assertIn('value > 1', probe)
        self.assertLess(route.index('phase3_blob_validate'), route.index('reinit_core_booted('))
        self.assertLess(route.index('reinit_core_booted('), route.index('reinit-hold-same-blob'))
        self.assertLess(route.index('reinit-auto-soft'), route.index('reinit_run_soft('))
        self.assertLess(route.index('reinit_run_soft('), route.index('reinit_run('))
        self.assertIn('if (!booted)', route)
        self.assertIn('reinit-refused", 14', route)
        self.assertIn('if (!memcmp(m.digest, blob.header.digest', route)
        self.assertIn('if(!memcmp(&locator,&(phase2_locator_t){0},sizeof(locator)))', self.runtime)
        self.assertLess(self.runtime.index('status=p3_reinit('), self.runtime.index('p3_set_core_aside(client,&locator,status)'))
        self.assertLess(self.runtime.index('p3_set_core_aside(client,&locator,status)'), self.runtime.index('status=p3_install('))
        self.assertIn('reinit_run(', route)
        self.assertNotIn('reinit_core_booted(', preprocess(self.source, BASE))
        self.assertEqual(RELEASE['defines'], {
            'PHASE3_BLOB_PATH': '/data/inneros/core/lkl-core-ps5.blob',
            'PHASE3_SESSION_PATH': '/data/inneros/core/session.cfg',
        })
        self.assertFalse(any(k.endswith('_ONLY') for k in RELEASE['knobs']))
        self.assertTrue({'PHASE3_REINIT_SOFT'} <= set(RELEASE['knobs']))
        self.assertFalse({'PHASE3_REINIT_HOLD', 'PHASE3_REINIT_AUTO'} & set(RELEASE['knobs']))
        self.assertEqual(bml.KNOB_NEEDS['PHASE3_REINIT_AUTO'],
                         ['PHASE3_REINIT_HOLD', 'PHASE3_REINIT_SOFT', 'PHASE3_CORE_MODE'])

        # Compile the actual patched HOLD decision and status reader against a bounded fake kernel.
        begin = source.index('static int reinit_core_booted(')
        end = source.index('\n}', begin) + 2
        helper = source[begin:end]
        start = route.index('if (!memcmp(md, bd, sizeof(md))')
        brace = route.index('{', start)
        depth = 1
        end_block = brace + 1
        while depth:
            depth += (route[end_block] == '{') - (route[end_block] == '}')
            end_block += 1
        hold = route[start:end_block]
        harness = '''#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include <assert.h>
#define CORE_HDR_MAGIC 0x0045524f434c4b4cULL
static unsigned char image[8192];
static int kernel_copyout(uint64_t at, void *dst, size_t n) {
  if (at < (uint64_t)(uintptr_t)image || at - (uint64_t)(uintptr_t)image > sizeof(image) ||
      n > sizeof(image) - (at - (uint64_t)(uintptr_t)image)) return -1;
  memcpy(dst, (void *)(uintptr_t)at, n); return 0;
}
static int p3phase(int client, const char *tag, uint64_t a, uint64_t b) {
  (void)client; (void)tag; (void)a; (void)b; return 0;
}
''' + helper + '''
static void put64(unsigned n, uint64_t x) { memcpy(image + n, &x, 8); }
static void put32(unsigned n, uint32_t x) { memcpy(image + n, &x, 4); }
#define PHASE2_ROUTER_LIVE 1
#define PHASE3_MODULE_ACTIVE 7
#define PHASE2_ATTACHMENT_EMPTY 0
#define REINIT_OK 1
#define REINIT_REFUSED 4
static int choose(int locator, int same, uint32_t value) {
  int client = 0;
  uint64_t md[4] = {1}, bd[4] = {1};
  struct { uint32_t state, attachment_count, inflight, quarantined; uint64_t attached_proc; } g = {.state=PHASE2_ROUTER_LIVE};
  struct { uint32_t state, quarantined, inflight; uint64_t attached_proc, image_address, image_size, init_calls; } hm =
    {.state=PHASE3_MODULE_ACTIVE, .image_address=(uint64_t)(uintptr_t)image, .image_size=2048};
  struct { uint32_t state; } ha = {.state=PHASE2_ATTACHMENT_EMPTY};
  if (!locator) return 0; /* first install */
  if (!same) bd[0] = 2;
  put32(4096, value);
''' + hold + '''
  return same ? 2 : 3; /* SOFT / full re-arm */
}
int main(void) {
  uint32_t booted = 99; uint64_t base = (uint64_t)(uintptr_t)image;
  put64(0, CORE_HDR_MAGIC); put64(40, sizeof(image)); put64(240, 4096);
  assert(choose(0, 1, 0) == 0); /* no locator: first install */
  assert(choose(1, 1, 0) == 1); /* same digest, unbooted: HOLD */
  assert(choose(1, 1, 1) == 2); /* same digest, booted: SOFT */
  assert(choose(1, 0, 1) == 3); /* different digest: full re-arm */
  assert(choose(1, 1, 2) == REINIT_REFUSED); /* invalid state fails closed */
  put32(4096, 0);
  assert(!reinit_core_booted(0, base, 2048, &booted) && booted == 0); /* HOLD */
  put32(4096, 1);
  assert(!reinit_core_booted(0, base, 2048, &booted) && booted == 1); /* SOFT */
  put32(4096, 2);
  assert(reinit_core_booted(0, base, 2048, &booted)); /* fail closed */
  put64(240, 8192);
  assert(reinit_core_booted(0, base, 2048, &booted)); /* bounds */
  put64(240, 4096); put64(0, 0);
  assert(reinit_core_booted(0, base, 2048, &booted)); /* foreign blob */
  return 0;
}
'''
        with tempfile.TemporaryDirectory(dir=ROOT / 'build') as tmp:
            src = Path(tmp) / 'auto.c'
            exe = Path(tmp) / 'auto'
            src.write_text(harness)
            subprocess.run(['cc', '-std=c11', '-Wall', '-Wextra', '-Werror', str(src), '-o', str(exe)], check=True)
            subprocess.run([str(exe)], check=True)


if __name__ == '__main__':
    unittest.main()
