#!/usr/bin/env python3
"""Host test of the guest NIC's virtual router (core/dev/dev_net_nic.c) and the NAT virtio-net device (core/dev/dev_net.c): DHCP/ARP/ICMP replies and the RX queue protocol.
Built twice: plain, and with ASAN+UBSAN (the parsers read attacker-shaped frames from the guest)."""
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
SRC = ['tests/core_net_nic_host.c', 'core/dev/dev_net_nic.c', 'core/dev/dev_net.c', 'core/host/host_ft.c']
INC = ['core/include', 'core/host', 'core/dev', 'core/bridge', 'core/net', 'kernel/arch/lkl/include']


class NetNic(unittest.TestCase):
    def run_build(self, *extra):
        with tempfile.TemporaryDirectory(dir=ROOT / 'build') as tmp:
            exe = Path(tmp) / 't'
            cmd = ['gcc', '-std=gnu11', '-O1', '-g', '-Wall', '-Wextra', '-Werror', '-Wno-unused-parameter', *extra, *sum((['-I', str(ROOT / i)] for i in INC), []),
                   *[str(ROOT / s) for s in SRC], '-o', str(exe)]
            subprocess.run(cmd, check=True)
            done = subprocess.run([str(exe)], capture_output=True, text=True, env={'ASAN_OPTIONS': 'detect_leaks=0'})   # the harness leaks its mock requests on purpose
            self.assertEqual(done.returncode, 0, done.stdout + done.stderr)
            self.assertIn(' 0 failures', done.stdout)

    # LKL_TARGET_NET_ICMP is a default-off knob: the suite runs with it off (the device without the proxy) and on (the proxy hand-off and sink)
    def test_plain(self):
        self.run_build()

    def test_sanitized(self):
        self.run_build('-fsanitize=address,undefined', '-fno-sanitize-recover=all')

    def test_plain_icmp(self):
        self.run_build('-DLKL_TARGET_NET_ICMP=1')

    def test_sanitized_icmp(self):
        self.run_build('-DLKL_TARGET_NET_ICMP=1', '-fsanitize=address,undefined', '-fno-sanitize-recover=all')

    def test_freestanding_compile_of_the_blob_flags(self):
        for icmp in ('0', '1'):
            for name in ('dev_net_nic.c', 'dev_net.c'):
                subprocess.run(['gcc', '-std=gnu11', '-O2', '-Wall', '-Wextra', '-Werror', '-ffreestanding', '-fno-builtin', '-fno-stack-protector', '-fPIC', '-mno-red-zone',
                                '-mno-mmx', '-mno-sse', '-mno-sse2', '-mno-avx', '-msoft-float', '-DLKL_CORE_TEST=0', '-DLKL_TARGET_NET_ICMP=' + icmp, *sum((['-I', str(ROOT / i)] for i in INC), []),
                                '-c', str(ROOT / 'core/dev' / name), '-o', '/dev/null'], check=True, cwd=ROOT)


if __name__ == '__main__':
    unittest.main()
