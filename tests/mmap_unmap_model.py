#!/usr/bin/env python3
"""Model the extra LKL unmap_vmas lookahead used during fork/OOM rollback."""

from pathlib import Path
import re
import unittest


ZERO_ENTRY = object()


class VMA:
    def __init__(self, end, shared=False):
        self.end = end
        self.shared = shared


def relaxed_invalidation(vmas):
    """The scan is independent of the upstream unmap loop's maple state."""
    scan = vmas[0]
    index = scan.end
    cursor = 1
    while True:
        if scan.shared:
            return False
        scan = vmas[cursor] if cursor < len(vmas) else None
        cursor += 1
        if scan is not None and scan is not ZERO_ENTRY:
            index = scan.end
        if scan is None or scan is ZERO_ENTRY:
            return True
        assert index == scan.end


class ZeroEntryRollback(unittest.TestCase):
    def test_fork_failure_zero_marker_after_private_vma(self):
        self.assertTrue(relaxed_invalidation([VMA(4096), ZERO_ENTRY]))

    def test_shared_vma_still_requires_strict_invalidation(self):
        self.assertFalse(relaxed_invalidation([VMA(4096), VMA(8192, shared=True), ZERO_ENTRY]))

    def test_end_of_tree_and_first_shared_vma(self):
        self.assertTrue(relaxed_invalidation([VMA(4096)]))
        self.assertFalse(relaxed_invalidation([VMA(4096, shared=True), ZERO_ENTRY]))

    def test_real_lookahead_guards_before_dereference(self):
        source = (Path(__file__).resolve().parents[1] / "kernel/mm/memory.c").read_text()
        self.assertRegex(source, re.compile(
            r"scan = mas_find\(&scan_mas, tree_end - 1\);\s*"
            r"if \(scan && likely\(!xa_is_zero\(scan\)\)\)\s*"
            r"mas_set\(&scan_mas, scan->vm_end\);"
        ))


if __name__ == "__main__":
    unittest.main()
