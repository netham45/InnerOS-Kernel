#!/usr/bin/env python3
"""Builds and runs tests/ps5_boot_recipe_host.c (the in-app BOOT recipe ps5/app/ps5wl_boot_core.c)."""
import pathlib
import subprocess
import sys

ROOT = pathlib.Path(__file__).resolve().parents[1]
BATTERY_APP = ROOT / 'ps5/app/ml_app_battery_probe.c'
RECIPE_APP = ROOT / 'ps5/app/ps5wl_boot_core.c'
WORK = ROOT / 'build/ps5core-work'


def main():
    WORK.mkdir(parents=True, exist_ok=True)
    battery_source = BATTERY_APP.read_text()
    for required in ('FLAG_ATTACH | FLAG_BIND',
                     '#define BAT_GUEST_MIB (BAT_DONATE_MIB ? BAT_DONATE_MIB : 64)',
                     'ps5wl_probe_boot_root(ROOT_IMG, BAT_GUEST_MIB, 3)',
                     'LKL_CTL_LOG_READ', 'out_lost_bytes', 'BAT: DONE', 'BAT: SUMMARY',
                     'ps5wl_probe_halt()', 'ps5wl_core_ctl(15, args)'):
        if required not in battery_source:
            print('battery app missing boot/log/cleanup contract: ' + required)
            return 1
    recipe_source = RECIPE_APP.read_text()
    for required in ('"ps5wl-gpu-0"', '"native"', '"wayland-0"',
                     'legacy_dir ? legacy_dir : "/system_tmp"',
                     'legacy_dir ? legacy_dir : "/system_tmp/pulse"'):
        if required not in recipe_source:
            print('PS5 boot recipe missing native socket path: ' + required)
            return 1
    rc = 0
    names = ('ps5_boot_recipe_host', 'ps5_boot_recipe_host_donate', 'ps5_boot_bare_host', 'ps5_boot_root_host', 'ps5_boot_spawn_host')
    for name in (sys.argv[1:] or names):
        source = 'ps5_boot_recipe_host' if name == 'ps5_boot_recipe_host_donate' else name
        defines = (['-DPS5WL_DONATE_MIB=4096', '-DPS5WL_BOOT_RESERVE_MIB=192']
                   if name == 'ps5_boot_recipe_host_donate' else [])
        exe = WORK / name
        build = subprocess.run(['nice', '-n', '19', 'gcc', '-std=gnu11', '-Wall', '-Wextra', '-Werror', '-D_GNU_SOURCE', *defines,
                                f'-I{ROOT}/core/include', str(ROOT / f'tests/{source}.c'), '-o', str(exe)],
                               capture_output=True, text=True)
        if build.returncode:
            print(build.stderr)
            return 1
        run = subprocess.run(['nice', '-n', '19', str(exe)], cwd=ROOT, capture_output=True, text=True)
        print(run.stdout + run.stderr, end='')
        rc |= run.returncode
    return rc


if __name__ == '__main__':
    sys.exit(main())
