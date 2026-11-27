#!/usr/bin/env python3
"""Native (real Linux) validation of fixtures/proc_pid_parity.c.

The fixture's expectations are the real-Linux reference for the LKL guest check. This test builds the
fixture and requires it to pass repeatedly, as an ordinary user, on the machine's own kernel, with the
check inventory intact (a silently dropped check must fail here, not pass unnoticed in the guest).
Run: python3 tests/proc_pid_parity_native.py [--runs N]
"""
import argparse
import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parent.parent
SOURCE = ROOT / "fixtures/proc_pid_parity.c"
# Checks that exist unconditionally (config/feature-dependent ones are not listed).
REQUIRED = """layout maps_read maps_format maps_sorted_nonoverlapping maps_page_aligned maps_name_column
maps_stack maps_heap maps_vdso maps_private_anon maps_shared_anon maps_file_private maps_file_shared
maps_guard_pages maps_text smaps_read smaps_nonempty smaps_block_count_matches_maps
smaps_headers_match_maps smaps_key_order smaps_required_keys smaps_size_matches_range smaps_relations
smaps_vmflags_match_perms smaps_private_anon_residency smaps_shared_anon_residency
smaps_private_file_residency smaps_shared_file_residency smaps_rollup_read smaps_rollup_header
smaps_rollup_required_keys smaps_rollup_equals_sum_of_smaps statm_format statm_size_equals_maps
statm_resident_equals_rollup status_vm_matches_statm status_vm_parts status_rss_equals_rollup
status_identity stat_format stat_vsize_rss_match_status stat_code_stack_addresses cmdline
environ_contains_initial_env auxv_matches_getauxval task_tid_maps_equal_process_maps
task_tid_smaps_nonempty task_tid_smaps_rollup task_listing pagemap_open pagemap_read_entries
pagemap_present_bits pagemap_untouched_absent pagemap_exclusive_bit pagemap_reserved_bits
pagemap_file_pages pagemap_unmapped_is_zero_entry pagemap_unaligned_count_einval
pagemap_unaligned_offset_einval clear_refs_open clear_refs_write_referenced
clear_refs_clears_referenced clear_refs_invalid_value clear_refs_garbage_value
clear_refs_hiwater_reset mem_open mem_read_private_anon mem_read_untouched_page_is_zero
mem_write_visible_to_process mem_force_write_cow_private_file mem_read_stops_at_hole
mem_read_unmapped_eio mem_write_shared_file_hits_file child_maps_equal_parent_after_fork
child_smaps_headers_match_child_maps child_smaps_rollup child_mem_read_sees_forked_page
child_mem_cow_isolated child_stat""".split()


def run_once(binary):
    env = dict(os.environ, PROC_PARITY_MARK="1")
    done = subprocess.run([str(binary)], env=env, capture_output=True, text=True, timeout=120)
    results = {}
    for line in done.stdout.splitlines():
        m = re.fullmatch(r"GUESTCHK (\S+) (PASS|FAIL)(?: (.*))?", line)
        if m:
            results[m.group(1)] = (m.group(2), m.group(3) or "")
    return done.returncode, results, done.stdout


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--runs", type=int, default=10)
    args = parser.parse_args()
    with tempfile.TemporaryDirectory() as tmp:
        binary = Path(tmp) / "proc_pid_parity"
        subprocess.run(["cc", "-O1", "-static", "-Wall", "-Wextra", "-Werror", "-pthread", str(SOURCE), "-o", str(binary)],
                       check=True)
        failures = []
        for run in range(args.runs):
            rc, results, out = run_once(binary)
            missing = [name for name in REQUIRED if name not in results]
            bad = {n: d for n, (s, d) in results.items() if s != "PASS"}
            done = re.search(r"GUESTCHK_DONE total=(\d+) fail=(\d+)", out)
            if rc or missing or bad or not done or int(done.group(2)) or int(done.group(1)) != len(results):
                failures.append((run, rc, missing, bad, done.group(0) if done else None))
        for run, rc, missing, bad, done in failures:
            print("run %d: rc=%d missing=%s failed=%s %s" % (run, rc, missing, bad, done), file=sys.stderr)
        print("proc_pid_parity_native: %d runs, %d failing" % (args.runs, len(failures)))
        return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
