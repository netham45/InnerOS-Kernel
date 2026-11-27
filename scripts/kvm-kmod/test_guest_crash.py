#!/usr/bin/env python3
"""Host-only Ubuntu crash capture regression; simulated SSH, no guest or VM."""
import hashlib
import os
from pathlib import Path
import sys
import tempfile
import unittest
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parent))
import guest_crash

SSH = '''#!/usr/bin/env python3
import os, sys
remote = sys.argv[-1]
if 'core_pattern' in remote:
    print('/var/crash/core.%e.%p.%t')
elif remote == 'sudo -n dmesg':
    print('[22.0] apt: segfault at 0 ip 1234 sp 5678 error 4')
elif remote.startswith('sudo -n find /var/crash'):
    if os.environ.get('BAD_CORE_PATH'):
        print('/var/crash/../other')
    else:
        print('/var/crash/core.http.123.456')
elif remote == 'sudo -n cat -- /var/crash/core.http.123.456':
    sys.stdout.buffer.write(b'CORE-ORIGINAL-BYTES\\x00\\xff')
else:
    sys.exit(9)
'''


class CaptureTests(unittest.TestCase):
    def setUp(self):
        self.work = tempfile.TemporaryDirectory()
        self.addCleanup(self.work.cleanup)
        self.root = Path(self.work.name)
        binary = self.root / 'ssh'
        binary.write_text(SSH)
        binary.chmod(0o700)
        env = patch.dict(os.environ, PATH=str(self.root) + os.pathsep + os.environ['PATH'])
        env.start()
        self.addCleanup(env.stop)
        self.ssh = guest_crash.ssh_args('kvmhost', 2332, self.root / 'key')

    def test_core_pattern_and_binary_crash_capture(self):
        self.assertTrue(guest_crash.configure(self.ssh)['passed'])
        result = guest_crash.capture(self.ssh, self.root / 'capture')
        self.assertTrue(result['passed'])
        self.assertEqual(len(result['core_files']), 1)
        data = b'CORE-ORIGINAL-BYTES\x00\xff'
        self.assertEqual((self.root / 'capture/core.http.123.456').read_bytes(), data)
        self.assertEqual(result['core_files'][0]['sha256'], hashlib.sha256(data).hexdigest())
        self.assertIn('segfault at 0 ip 1234 sp 5678 error 4',
                      (self.root / 'capture/dmesg-segfault.log').read_text())

    def test_invalid_guest_filename_fails_without_copy(self):
        with patch.dict(os.environ, BAD_CORE_PATH='1'):
            result = guest_crash.capture(self.ssh, self.root / 'invalid')
        self.assertFalse(result['passed'])
        self.assertEqual(result['core_files'][0]['exit_status'], None)
        self.assertEqual(list((self.root / 'invalid').glob('core.*')), [])


if __name__ == '__main__':
    unittest.main()
