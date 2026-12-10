#!/usr/bin/env python3
"""Host source contract for virtio-gpu DPMS off/on scanout replay.

Run: python3 -m unittest discover -s tests -p guest_virtgpu_dpms_host.py
The CRTC and primary plane are compiled with the guest kernel; these checks
protect the ordering contract at their boundary without booting the guest.
"""
from pathlib import Path
import re
import unittest

DRIVER = Path(__file__).resolve().parents[1] / "kernel/drivers/gpu/drm/virtio"
DISPLAY = (DRIVER / "virtgpu_display.c").read_text()
PLANE = (DRIVER / "virtgpu_plane.c").read_text()


def function(source, name):
    match = re.search(r"\b" + re.escape(name) + r"\s*\([^;]*?\)\s*\{", source, re.S)
    if match is None:
        raise AssertionError(f"missing function {name}")
    start = match.end()
    depth = 1
    for i in range(start, len(source)):
        if source[i] == "{":
            depth += 1
        elif source[i] == "}":
            depth -= 1
            if depth == 0:
                return source[start:i]
    raise AssertionError(f"unterminated function {name}")


class DpmsResume(unittest.TestCase):
    def test_disable_unbinds_but_enable_does_not_unbind_after_planes(self):
        tail = function(DISPLAY, "virtio_gpu_commit_tail")
        self.assertLess(tail.index("drm_atomic_helper_commit_planes"),
                        tail.index("drm_atomic_helper_commit_modeset_enables"))
        disable = function(DISPLAY, "virtio_gpu_crtc_atomic_disable")
        self.assertIn("virtio_gpu_cmd_set_scanout", disable)
        self.assertRegex(disable, r"output->index\s*,\s*0\s*,\s*0")
        self.assertNotIn(".mode_set_nofb", DISPLAY,
                         "mode_set_nofb executes after plane updates and would unbind the newly resumed image")
        enable = function(DISPLAY, "virtio_gpu_crtc_atomic_enable")
        self.assertNotIn("virtio_gpu_cmd_set_scanout", enable)

    def test_reenable_replays_and_checks_unchanged_primary_before_plane_check(self):
        check = function(DISPLAY, "virtio_gpu_atomic_check")
        self.assertIn("for_each_oldnew_crtc_in_state", check)
        self.assertIn("new_state->active", check)
        self.assertIn("old_state->active", check)
        self.assertIn("drm_atomic_crtc_needs_modeset(new_state)", check)
        self.assertLess(check.index("drm_atomic_add_affected_planes"),
                        check.index("drm_atomic_helper_check"),
                        "include the primary before helper_check_planes computes visibility")
        self.assertRegex(DISPLAY, r"\.atomic_check\s*=\s*virtio_gpu_atomic_check")
        self.assertNotIn("virtio_gpu_crtc_atomic_check", DISPLAY)

    def test_reenable_rebinds_and_flushes_without_new_damage(self):
        update = function(PLANE, "virtio_gpu_primary_plane_update")
        self.assertIn("drm_atomic_helper_damage_merged", update)
        self.assertRegex(update, r"(?:needs_modeset|old_crtc_state|old_crtc|was_active)",
                         "re-enabling an unchanged framebuffer still needs a full refresh")
        self.assertRegex(update, r"(?:rect\.x1|drm_rect_init|DRM_RECT_INIT)",
                         "forced refresh must select the full source rectangle")
        self.assertIn("virtio_gpu_cmd_set_scanout", update)
        self.assertIn("virtio_gpu_resource_flush", update)


if __name__ == "__main__":
    unittest.main()
