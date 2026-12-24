#!/usr/bin/env python3
"""Source-level host test of the guest virtio-gpu driver overlay (kernel/drivers/gpu/drm/virtio/virtgpu_vq.c): every SYNCHRONOUS controlq command goes through
virtio_gpu_cmd_sync, which waits LKL_VIRTGPU_SYNC_WAIT = 120 s, not the old 10 s, and nothing else in the file may wait with a bare 10 * HZ."""
from pathlib import Path
import re
import unittest

SRC = (Path(__file__).resolve().parents[1] / 'kernel/drivers/gpu/drm/virtio/virtgpu_vq.c').read_text()


def body(name):
    i = SRC.index('\n' + name + '(')
    j = SRC.index('\n}\n', i)
    return SRC[i:j]


class SyncWait(unittest.TestCase):
    def test_constant_is_120_seconds(self):
        self.assertRegex(SRC, r'#define LKL_VIRTGPU_SYNC_WAIT \(120 \* HZ\)')

    def test_the_sync_helper_waits_with_it(self):
        b = body('int virtio_gpu_cmd_sync')
        self.assertIn('wait_for_completion_killable_timeout(&w->done, LKL_VIRTGPU_SYNC_WAIT)', b)
        self.assertIn('-ETIMEDOUT', b)

    def test_sync_commands_use_the_helper(self):
        for fn in ('int virtio_gpu_cmd_context_create_wait', 'int virtio_gpu_cmd_resource_create_blob_sync', 'int virtio_gpu_object_attach_sync'):
            try:
                b = body(fn)
            except ValueError:
                self.fail('%s not found' % fn)
            self.assertIn('virtio_gpu_cmd_sync(', b, fn)

    def test_no_bare_10_second_wait_left(self):
        self.assertIsNone(re.search(r'wait_for_completion\w*_timeout\([^)]*10 \* HZ', SRC))


if __name__ == '__main__':
    unittest.main()
