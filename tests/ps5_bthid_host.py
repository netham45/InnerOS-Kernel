#!/usr/bin/env python3
"""core/target/ps5/ps5_bthid.c (the controllers Sony's kernel drops, read for the guest) against a model of Sony's Bluetooth stack, with the rumble
send path of the guest's hid-nintendo (kernel/drivers/hid/hid-nintendo.c, compiled into the test) in front of it."""
from pathlib import Path
import re
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
CC = ['gcc', '-std=gnu11', '-O1', '-g', '-Wall', '-Wextra', '-Werror', '-Wno-unused-parameter', '-Icore/target/ps5', '-Icore/include', '-Icore/host',
      '-Ikernel/arch/lkl/include']

# hid-nintendo's own code, in this order; the test supplies the kernel underneath and a struct joycon_ctlr with the fields used.
NINTENDO = [r'^#define JC_OUTPUT_\w+\s+0x\w+$', r'^#define JC_RUMBLE_DATA_SIZE.*?$', r'^static const [\w ]+ JC_RUMBLE_\w+ = .*?;$',
            r'^struct joycon_rumble_freq_data \{.*?^\};', r'^struct joycon_rumble_amp_data \{.*?^\};', r'^#define joycon_max_rumble_amp.*?$',
            r'^static const struct joycon_rumble_freq_data joycon_rumble_frequencies\[\] = \{.*?^\};',
            r'^static const struct joycon_rumble_amp_data joycon_rumble_amplitudes\[\] = \{.*?^\};',
            r'^struct joycon_rumble_output \{.*?;$\n\} __packed;', r'^struct joycon_subcmd_request \{.*?^\} __packed;',
            r'^#define JC_INPUT_REPORT_MIN_DELTA.*?(?=^static void joycon_enforce)']
FUNCTIONS = ['joycon_wait_for_input_report', 'joycon_enforce_subcmd_rate', 'joycon_hid_send_sync', 'joycon_send_subcmd',
             'joycon_handle_rumble_report', 'joycon_track_report_delta',
             'joycon_send_rumble_data', 'joycon_rumble_worker', 'joycon_find_rumble_freq', 'joycon_find_rumble_amp', 'joycon_encode_rumble',
             'joycon_set_rumble']


def nintendo():
    source = (ROOT / 'kernel/drivers/hid/hid-nintendo.c').read_text()
    flags = re.M | re.S

    def function(name):
        return re.search(rf'^static [\w ]+?\b{name}\([^;{{]*\)\n\{{.*?^\}}', source, flags)[0]

    # wait_for_input_report precedes the constants block that the other functions need.
    parts = [function(FUNCTIONS[0])]
    for pattern in NINTENDO:
        found = re.findall(pattern, source, flags)
        assert found, pattern
        parts += found
    parts += [function(name) for name in FUNCTIONS[1:]]
    return '\n'.join(parts) + '\n'


class BtHid(unittest.TestCase):
    def build_run(self, extra):
        (ROOT / 'build').mkdir(exist_ok=True)
        with tempfile.TemporaryDirectory(dir=ROOT / 'build') as tmp:
            exe = Path(tmp) / 'bthid'
            (Path(tmp) / 'nintendo_rumble.inc').write_text(nintendo())
            r = subprocess.run(CC + extra + [f'-I{tmp}', 'tests/ps5_bthid_host.c', 'core/target/ps5/ps5_bthid.c', '-o', str(exe)], capture_output=True, text=True, cwd=ROOT)
            self.assertEqual(r.returncode, 0, r.stderr)
            r = subprocess.run([str(exe)], capture_output=True, text=True)
            self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
            self.assertIn('ps5_bthid_host: ok', r.stdout)

    def test_plain(self):
        self.build_run([])

    def test_asan(self):
        self.build_run(['-fsanitize=address,undefined'])


if __name__ == '__main__':
    unittest.main()
