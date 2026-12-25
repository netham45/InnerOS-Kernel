#!/usr/bin/env python3
"""PS5 kernel config parity with the FreeBSD profile: the PS5 fragment (config/lkl-ps5.config, appended after config/lkl-systemd.config) must not turn the VT / framebuffer options off (it adds the vmalloc window, counter and scanout options and the mm options of other owners); in particular it must not
turn the VT / framebuffer-console options off (B18 boot console on the scanout, text VTs with a getty: the first PS5 desktop run showed a hung blank VT1 because the PS5 fragment had
`# CONFIG_VT_CONSOLE is not set`)."""
from pathlib import Path
import os
import subprocess
import sys
import re
import unittest

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'core/build'))
from pack import check_mm_diag_flags


def parse(path):
    state = {}
    for line in path.read_text().splitlines():
        m = re.match(r'^(CONFIG_[A-Z0-9_]+)=(.*)$', line)
        if m:
            state[m.group(1)] = m.group(2)
            continue
        m = re.match(r'^# (CONFIG_[A-Z0-9_]+) is not set$', line)
        if m:
            state[m.group(1)] = 'n'
    return state


class KconfigParity(unittest.TestCase):
    def test_ps5_fragment_never_disables_the_vt_fb_or_drm_options(self):
        ps5 = parse(ROOT / 'config/lkl-ps5.config')
        self.assertEqual(ps5.get('CONFIG_LKL_VMALLOC_WINDOW_MB'), '576')
        self.assertEqual(ps5.get('CONFIG_LKL_PS5_SCANOUT_CONTIG'), 'y')
        self.assertNotIn('CONFIG_LKL_EXT_USER_QUARTET', ps5)
        for option, value in ps5.items():
            if option.startswith(('CONFIG_VT', 'CONFIG_FB', 'CONFIG_FRAMEBUFFER', 'CONFIG_DRM', 'CONFIG_FONT', 'CONFIG_INPUT')):
                self.assertNotEqual(value, 'n', f'the PS5 fragment must not turn {option} off (FreeBSD parity)')

    def test_vt_and_fbcon_stay_enabled_after_layering(self):
        merged = parse(ROOT / 'config/lkl-systemd.config')
        merged.update(parse(ROOT / 'config/lkl-ps5.config'))
        for option in ('CONFIG_VT', 'CONFIG_VT_CONSOLE', 'CONFIG_FB', 'CONFIG_DRM_FBDEV_EMULATION', 'CONFIG_FRAMEBUFFER_CONSOLE', 'CONFIG_DRM_VIRTIO_GPU'):
            self.assertEqual(merged.get(option), 'y', option)


    def test_mm_diag_release_flags_and_pack_mismatch(self):
        recipe = ROOT / 'ps5/release/core.env'
        for mode in ('0', '1'):
            result = subprocess.check_output(
                ['sh', '-c', f'. \"{recipe}\"; printf \"%s\\n%s\\n\" \"$KCFLAGS\" \"$PS5_EXTRA_CFLAGS\"'],
                env=dict(os.environ, LKL_MM_DIAG=mode), text=True).splitlines()
            kernel_on = '-DLKL_MM_DIAG=1' in result[0].split()
            core_on = '-DLKL_MM_DIAG=1' in result[1].split()
            self.assertEqual((kernel_on, core_on), (mode == '1', mode == '1'))
            check_mm_diag_flags(*result)
            with self.assertRaisesRegex(SystemExit, 'LKL_MM_DIAG'):
                check_mm_diag_flags(result[0], '-DLKL_MM_DIAG=1' if mode == '0' else '')

if __name__ == '__main__':
    unittest.main()
