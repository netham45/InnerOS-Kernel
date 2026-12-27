#!/usr/bin/env python3
"""Refuse a staged core whose blob is not of the named build profile (docs/BUILD_PROFILES.md).

usage: check-profile.py profiled|release STAGED_DIR
A profiled blob has every recorder below and a release blob none. Both have what a freeze or a panic leaves behind.
"""
import json
from pathlib import Path
import subprocess
import sys

RECORDERS = {
    'the per-frame recorder': 'lkl_pf_start', 'the host wait sampler': 'lkl_target_hostwait_start', 'the profile sampler': 'lkl_target_prof_start',
    'the stats lines': 'lkl_target_stats_line', 'the frame timeline': 'ps5_gtl_', 'the boot ledger': 'lkl_target_boot_ledger',
    'the display pipeline trace': 'lkl_dev_gpu_pipe_dump', 'the wait recorder': 'lkl_wrec_tick', "Linux's futex probe": 'futex_word_probe_on',
    "Linux's tracepoints": '__tracepoint_sys_enter', "Linux's projection counters": 'lkl_shmem_stats', "Linux's syscall stage times": 'lkl_sysprof_snapshot',
}
KEPT = {'the panic record': 'ps5_panicdump_arm', 'its counters': 'ps5_vitals_snapshot', 'the trail': 'lkl_trail_tick', 'the wake watchdog': 'lkl_core_wake_watch_start'}


def main():
    profile, staged = sys.argv[1], Path(sys.argv[2])
    names = subprocess.check_output(['nm', staged / 'lkl-core.elf'], text=True).split()
    has = lambda symbol: any(name.startswith(symbol) for name in names)
    wrong = [what for what, symbol in RECORDERS.items() if has(symbol) != (profile == 'profiled')]
    wrong += [f'{what} (missing)' for what, symbol in KEPT.items() if not has(symbol)]
    said = json.loads((staged / 'core.manifest.json').read_text())['profile']
    if wrong or said != profile:
        sys.exit(f'not a {profile} core (its manifest says {said}): ' + ', '.join(wrong))
    print(f'{profile} core: {len(RECORDERS)} recorders {"present" if profile == "profiled" else "absent"}, {len(KEPT)} crash recorders present')


if __name__ == '__main__':
    main()
