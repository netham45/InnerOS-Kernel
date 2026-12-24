#!/usr/bin/env python3
"""Build/run the real PS5 adapter tables plus bridge and presenter over the Sony raw-entry mock."""
import json
import os
from pathlib import Path
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[1]
OUT = ROOT / 'build' / 'ps5-bridge-presenter-host'
HOST = ('host.c host_wait.c host_mw.c host_sem.c host_mutex.c host_dead.c host_thread.c '
        'host_tls.c host_timer.c host_mem.c host_log.c host_str.c host_ops.c '
        'host_stack.c host_obj.c host_ft.c host_jmp.S').split()
ADAPTER = ('ps5_fw.c mm_pte.c ps5_tables.c ps5_adapt.c ps5_ad_wait.c ps5_ad_fdnet.c '
           'ps5_ad_bridgenet.c ps5_ad_shmkq.c ps5_ad_shmmap.c ps5_ad_gdt.c ps5_ad_ldt.c '
           'ps5_ad_signal.c ps5_sig_scratch.c ps5_ad_fpu.c '
           'ps5_ad_thread1.c ps5_ad_thread2.c ps5_mm_adapt.c ps5_ram.c ps5_ownpt.c ps5_ptpool.c ps5_mem.c ps5_pri.c ps5_pasid.c').split()
DEV = ('dev_gpu.c dev_gpu_scanout.c dev_gpu_wl.c dev_gpu_vtest.c dev_env.c dev_errno.c '
       'dev_iomem.c dev_virtio.c dev_vpci.c dev_blk.c dev_blk_file.c dev_net.c dev_net_nic.c '
       'dev_input.c dev_rawhid.c dev_snd.c dev_snd_pa.c').split()
SRC = ([ROOT / 'tests/ps5_bridge_presenter_host.c'] +
       [ROOT / 'core/host' / f for f in HOST] +
       [ROOT / 'core/target/ps5' / f for f in ADAPTER] +
       [ROOT / 'core/dev' / f for f in DEV] +
       [ROOT / 'core/bridge' / f for f in ('bridge.c', 'window.c')] +
       [ROOT / 'core/net/net_xlate.c', ROOT / 'core/net/net_nat.c', ROOT / 'core/mm/pgown.c'])
FLAGS = ['-O1', '-g', '-no-pie', '-pthread', '-std=gnu11', '-fno-stack-protector',
         '-DLKL_TARGET_PS5=1', '-DPS5_HOST_TEST=1', '-DLKL_HOST_TEST=1',
         '-DLKL_DEV_TEST=1', '-DLKL_CORE_TEST=1', '-Wall', '-Wextra',
         *['-I' + str(ROOT / d) for d in (
             'tests', 'core/include', 'core/entry', 'core/bridge', 'core/host', 'core/dev',
             'core/net', 'core/mm', 'core/vec', 'core/proc', 'core/target/ps5', 'kernel/arch/lkl/include')]]


def main():
    OUT.mkdir(parents=True, exist_ok=True)
    golden = OUT / 'golden.bin'
    generated = subprocess.run([sys.executable, str(ROOT / 'tools/ps5-fw-table-gen.py'),
                                '--check', '--golden-table', str(golden)],
                               capture_output=True, text=True)
    if generated.returncode:
        print(generated.stdout, generated.stderr, file=sys.stderr)
        return generated.returncode
    exe = OUT / 'ps5_bridge_presenter_host'
    build = subprocess.run(['nice', '-n', '19', os.environ.get('CC', 'gcc'), *FLAGS,
                            *map(str, SRC), '-o', str(exe)], capture_output=True, text=True)
    if build.returncode:
        print(json.dumps({'build_exit': build.returncode, 'stderr': build.stderr[-14000:]}))
        return 1
    if '--build-only' in sys.argv:
        print(json.dumps({'build_exit': 0, 'exe': str(exe)}))
        return 0
    try:
        run = subprocess.run(['nice', '-n', '19', str(exe)], capture_output=True, text=True, timeout=60,
                             env={**os.environ, 'PS5_FW_GOLDEN_TABLE': str(golden)})
        result = {'build_exit': 0, 'exit': run.returncode, 'stdout': run.stdout,
                  'stderr': run.stderr, 'timed_out': False}
    except subprocess.TimeoutExpired as ex:
        result = {'build_exit': 0, 'exit': None, 'timed_out': True,
                  'stdout': (ex.stdout or b'').decode(errors='replace'),
                  'stderr': (ex.stderr or b'').decode(errors='replace')}
    print(json.dumps(result))
    return 0 if result['exit'] == 0 else 1


if __name__ == '__main__':
    sys.exit(main())
