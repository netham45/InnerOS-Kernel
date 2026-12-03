#!/usr/bin/env python3
"""Exercise the staged loader's real role snapshot, journal retarget and generated
pmap_invalidate_4k handler across 13/16 MiB boundaries in both directions."""
from pathlib import Path
import json
import os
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

CHAIN = sorted(['00-build-knobs', *json.loads((ROOT / 'ps5/release/loader.json').read_text())['patches']])
KNOBS = {'PHASE3_REINIT', 'PHASE3_SEGMENT_PERMISSIONS', 'PHASE3_LOCAL_SYNC', 'PHASE3_LAYOUT_PAD', 'PHASE3_SYNC_PMAP'}


class LayoutReload(unittest.TestCase):
    def test_retarget_and_cross_cpu_invalidation(self):
        with tempfile.TemporaryDirectory(dir=ROOT / 'build') as temp:
            out = Path(temp)
            bml.stage_source(Path(os.environ.get('LKLFB_LOADER_SOURCE', bml.DEFAULT_SOURCE)), out, CHAIN)
            bml.apply_patches(out / 'src', CHAIN)
            src = out / 'src'
            reinit = preprocess((src / 'loader_reinit1060.inc').read_text(), KNOBS)
            header = preprocess((src / 'include/loader_reinit1060.h').read_text(), KNOBS)
            prod = re.search(r'typedef struct \{\s*int client;.*?\} reinit_prod_t;', reinit, re.S)
            self.assertIsNotNone(prod)
            (out / 'layout_prod.inc').write_text(prod.group())
            (out / 'layout_collect.inc').write_text(function_body(reinit, 'rp_collect_role_changes'))
            (out / 'layout_handler.inc').write_text(function_body(reinit, 'rp_role_flush_handler'))
            (out / 'layout_flush.inc').write_text(function_body(reinit, 'rp_flush_role_changes'))
            (out / 'loader_segment_perms1060.inc').write_text((src / 'loader_segment_perms1060.inc').read_text())
            (out / 'loader_reinit1060.h').write_text((src / 'include/loader_reinit1060.h').read_text())
            (out / 'runtime_exec1060.h').write_text((src / 'include/runtime_exec1060.h').read_text())
            exe = out / 'layout-host'
            compile_ = subprocess.run(['cc', '-std=gnu11', '-D_GNU_SOURCE', *['-D' + k for k in sorted(KNOBS)],
                                       '-O2', '-Wall', '-Wextra', '-Werror', '-Wno-unused-function',
                                       '-Wno-unused-parameter', '-Wno-unused-variable', '-ffunction-sections',
                                       '-fdata-sections', '-Wl,--gc-sections', '-I' + str(out),
                                       '-I' + str(src), '-I' + str(src / 'include'), '-o', str(exe),
                                       str(ROOT / 'tests/ps5_loader_layout_reload_host.c')], capture_output=True, text=True)
            self.assertEqual(compile_.returncode, 0, compile_.stdout + compile_.stderr)
            golden = out / 'golden.bin'
            subprocess.run([sys.executable, str(ROOT / 'tools/ps5-fw-table-gen.py'),
                            '--check', '--golden-table', str(golden)], check=True)
            run = subprocess.run([str(exe)], capture_output=True, text=True,
                                 env=os.environ | {'PS5_FW_GOLDEN_TABLE': str(golden)})
            self.assertEqual(run.returncode, 0, run.stdout + run.stderr)
            self.assertIn('layout-reload-host: PASS', run.stdout)
            self.assertIn('rodata, W-only', run.stdout)
            leaves = function_body(reinit, 'rp_leaves')
            self.assertLess(leaves.index('rp_retarget_journal'), leaves.index('rp_flush_role_changes'))
            self.assertLess(leaves.index('rp_sync(rp)'), leaves.index('rp_flush_role_changes'))
            run_body = function_body(header, 'reinit_run')
            self.assertLess(run_body.index('o->leaves(o->ctx, 1)'), run_body.index('o->landings(o->ctx, 1)'))
            self.assertIn('reinit_retarget_journal', header)


if __name__ == '__main__':
    unittest.main()
