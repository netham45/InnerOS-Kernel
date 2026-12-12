#!/usr/bin/env python3
"""Host contract for the virtio-gpu ctrlq dequeue work: it must never block on a lock that a flush's waiter holds.

The L4 flush fence is signalled by virtio_gpu_dequeue_ctrl_func, in response order.  drm_client_register() holds clientlist_mutex across the
fbdev's blocking initial commit, and that commit waits (up to 10 s: "flip_done timed out") for a flush fence.  A GET_DISPLAY_INFO response
queued before the flush response used to run drm_kms_helper_hotplug_event() -> drm_client_dev_hotplug() -> mutex_lock(clientlist_mutex) inside the
same dequeue work: the fence behind it could not be signalled until the commit gave up (observed: a 10 s flip_done timeout per commit, every
fence answered by the core at 0.2 s signalled only at 72 s).

Run: python3 -m unittest discover -s tests -p guest_virtgpu_dequeue_nonblocking_host.py
"""
from pathlib import Path
import re
import threading
import time
import unittest

DRIVER = Path(__file__).resolve().parents[1] / "kernel/drivers/gpu/drm/virtio"
VQ = (DRIVER / "virtgpu_vq.c").read_text()
DRV = (DRIVER / "virtgpu_drv.c").read_text()

# Calls that take (or wait behind) locks held across a blocking commit.
BLOCKING = ("drm_helper_hpd_irq_event", "drm_kms_helper_hotplug_event", "drm_client_dev_hotplug", "drm_kms_helper_connector_hotplug_event",
            "drm_modeset_lock", "drm_atomic_commit", "drm_fb_helper_", "mutex_lock", "wait_event", "wait_for_completion", "msleep")


def function(source, name):
    match = re.search(r"\b" + re.escape(name) + r"\s*\([^;{]*?\)\s*\{", source, re.S)
    if match is None:
        raise AssertionError(f"missing function {name}")
    depth, i = 1, match.end()
    while depth:
        depth += {"{": 1, "}": -1}.get(source[i], 0)
        i += 1
    return re.sub(r"/\*.*?\*/", "", source[match.end():i - 1], flags=re.S)


class SourceContract(unittest.TestCase):
    def callbacks(self):
        return sorted(set(re.findall(r"static void (virtio_gpu_cmd_\w+_cb)\(", VQ)))

    def test_every_response_callback_is_nonblocking(self):
        cbs = self.callbacks()
        self.assertIn("virtio_gpu_cmd_get_display_info_cb", cbs)
        for name in cbs:
            body = function(VQ, name)
            if name == "virtio_gpu_cmd_get_display_info_cb":
                # the only blocking-capable calls are the probe-time fallback, after the deferral returned
                guard = body.index("hotplug_work_ready")
                self.assertIn("schedule_work(&vgdev->hotplug_work)", body[guard:])
                body = body[:body.index("return;", guard)]
            for call in BLOCKING:
                self.assertNotIn(call, body, f"{name} runs inside the ctrlq dequeue work and must not call {call}")

    def test_hotplug_work_runs_the_helpers(self):
        body = function(VQ, "virtio_gpu_hotplug_work")
        self.assertIn("drm_helper_hpd_irq_event", body)
        self.assertIn("drm_kms_helper_hotplug_event", body)

    def test_work_is_live_before_fbdev_and_stopped_on_teardown(self):
        probe = function(DRV, "virtio_gpu_probe")
        self.assertLess(probe.index("INIT_WORK(&vgdev->hotplug_work"), probe.index("hotplug_work_ready, true"))
        self.assertLess(probe.index("hotplug_work_ready, true"), probe.index("drm_dev_register"))
        self.assertLess(probe.index("hotplug_work_ready, true"), probe.index("drm_fbdev_shmem_setup"))
        stop = function(DRV, "virtio_gpu_vblank_phase_stop")
        self.assertLess(stop.index("hotplug_work_stopped, true"), stop.index("cancel_work_sync(&vgdev->hotplug_work)"))
        self.assertNotIn("hotplug_work_ready, false", stop)
        self.assertLess(stop.index("spin_lock_irqsave(&vgdev->hotplug_work_lock"), stop.index("hotplug_work_stopped, true"))
        self.assertLess(probe.index("spin_lock_init(&vgdev->hotplug_work_lock"), probe.index("hotplug_work_ready, true"))
        cb = function(VQ, "virtio_gpu_cmd_get_display_info_cb")
        self.assertLess(cb.index("spin_lock_irqsave(&vgdev->hotplug_work_lock"), cb.index("schedule_work(&vgdev->hotplug_work)"))


class LockCycleModel(unittest.TestCase):
    """Threads for: the fbdev initial commit (holds clientlist_mutex, waits for the flush fence), the ctrlq dequeue work (signals fences in response
    order; a display-info response precedes the flush's)."""

    def run_model(self, defer_hotplug):
        clientlist = threading.Lock()
        fence = threading.Event()
        hotplug_work = threading.Event()
        commit_started = threading.Event()
        result = {}

        def commit():
            with clientlist:                       # drm_client_register()
                commit_started.set()
                result["fence"] = fence.wait(0.3)  # the blocking commit's flip_done wait (10 s in the kernel)

        def dequeue():
            commit_started.wait()
            # response 1: GET_DISPLAY_INFO
            if defer_hotplug:
                hotplug_work.set()
            else:
                t0 = time.monotonic()
                got = clientlist.acquire(timeout=1.0)   # drm_client_dev_hotplug() inside the dequeue work
                result["waited"] = time.monotonic() - t0
                if got:
                    clientlist.release()
            # response 2: the flush fence
            fence.set()

        def hotplug_worker():
            if hotplug_work.wait(2.0):
                with clientlist:
                    result["hotplug_ran"] = True

        threads = [threading.Thread(target=f) for f in (commit, dequeue, hotplug_worker)]
        for t in threads:
            t.start()
        for t in threads:
            t.join(5)
        return result

    def test_synchronous_hotplug_in_the_dequeue_work_stalls_the_fence(self):
        r = self.run_model(defer_hotplug=False)
        self.assertGreaterEqual(r["waited"], 0.25, "the dequeue work sat behind the commit's lock")
        self.assertFalse(r["fence"], "the commit gave up before its fence: the mutual wait")

    def test_deferred_hotplug_signals_the_fence_and_still_runs(self):
        r = self.run_model(defer_hotplug=True)
        self.assertTrue(r["fence"])
        self.assertTrue(r.get("hotplug_ran"))


if __name__ == "__main__":
    unittest.main()
