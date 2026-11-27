#!/usr/bin/env python3
"""Source-level host test of the guest virtio-gpu driver overlay (kernel/drivers/gpu/drm/virtio/virtgpu_vq.c): the two SYNCHRONOUS controlq waits (CTX_CREATE and CREATE_BLOB with
LKL_REPORT_ID) must wait LKL_VIRTGPU_SYNC_WAIT = 120 s, not the old 10 s, and nothing else in the file may wait with a bare 10 * HZ."""
from pathlib import Path
import re
import unittest

SRC = (Path(__file__).resolve().parents[1] / 'kernel/drivers/gpu/drm/virtio/virtgpu_vq.c').read_text()


def body(name):
    i = SRC.index(name + '(')
    j = SRC.index('\n}\n', i)
    return SRC[i:j]


class SyncWait(unittest.TestCase):
    def test_constant_is_120_seconds(self):
        self.assertRegex(SRC, r'#define LKL_VIRTGPU_SYNC_WAIT \(120 \* HZ\)')

    def test_both_sync_commands_use_it(self):
        for fn in ('virtio_gpu_cmd_context_create_wait', 'virtio_gpu_cmd_resource_create_blob_sync'):
            try:
                b = body(fn)
            except ValueError:
                self.fail('%s not found' % fn)
            self.assertIn('wait_for_completion_timeout(&w->done, LKL_VIRTGPU_SYNC_WAIT)', b, fn)
            self.assertIn('-ETIMEDOUT', b, fn)

    def test_no_bare_10_second_wait_left(self):
        self.assertIsNone(re.search(r'wait_for_completion_timeout\([^)]*10 \* HZ', SRC))


if __name__ == '__main__':
    unittest.main()
