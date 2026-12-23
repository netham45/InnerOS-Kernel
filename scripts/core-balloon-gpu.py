#!/usr/bin/env python3
"""The GPU's guest-RAM memory, end to end: the real core balloon device, the real guest driver (GTT mode) in the LKL VM, gpud's policy and RADV's placement over a mock direct pool.

Why: every console run showed the balloon at lent=0 / actual=0 while allocations failed.  The pieces had host tests, never the whole chain.  This drives it on a native FreeBSD VM tier (the
same harness as scripts/core-balloon.py, the test-only blob with the balloon test owner) with the guest under memory pressure:

  1. the guest gets a swap disk, and the guest's fixture hog fills anonymous memory until MemAvailable is just above the driver's floor, then leaves it alone (idle applications): what
     the GPU asks for has to be swapped out before the balloon can have it;
  2. `lklctl balloon gpu-e2e` (tools/lklctl/balloon_gpu_e2e.c) plays the GPU: a mock pool of `pool_mib` MiB that runs dry, game threads allocating `bos` buffers of `bo_mib` MiB, gpud's policy
     thread (the shipped ps5_balloon_policy.h / ps5_balloon_gpud.h, polling the real core) and RADV's placement order, wait and claim (the shipped radv_ps5_placement.h / ps5_balloon_heap.h)
     taking groups from the real core's GET and returning them with PUT: half of the balloon buffers first, then all;
  3. gates: a guest under pressure but not waiting on its disk gives the memory whether or not gpud flags the raise (STARVED off); every split serves every buffer past the pool from guest pages, no TARGET asks for more than is needed, the guest gets its
     pages back after each step, the driver ran in GTT mode, the hog's data is intact, nothing was OOM-killed; an ask beyond what exists is refused without an OOM kill.

  python3 scripts/core-balloon-gpu.py --slot N --tier 14 --blob build/<private>/lkl-core.bin --ram-mib 3072 --output artifacts/balloon-gpu-<tier>.jsonl
"""
import importlib.util
from pathlib import Path
import shlex
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[1]


def load(name, path):
    spec = importlib.util.spec_from_file_location(name, path)
    module = importlib.util.module_from_spec(spec)
    sys.modules[name] = module
    spec.loader.exec_module(module)
    return module


bal = load('core_balloon_base', ROOT / 'scripts/core-balloon.py')
base, common = bal.base, bal.common

HOG_SECONDS = 90
SWAP_GIB = 4
VM_MEM_MIB = 4608               # holds --ram-mib 3072, the smallest guest whose 60 % cap covers every split's scaled demand

# The console's splits, from the collector log: guest RAM and the launcher's "RADV device-local target" (guest + target = 10560 MiB on every boot).  BL4 wants about DEMAND MiB of GPU memory in
# total; the compositor and the guest's other GPU clients keep POOL_LOSS MiB of the direct pool, so the game's own pool is target - POOL_LOSS and the rest comes through the balloon.  The model keeps the
# guest's RAM (the VM's) and scales every size by VM_RAM / guest, so "the same as 5/6" means: the same verdict at a different split.
SPLITS = [(4928, 5632, 'ref-5-6 (the one config that runs)'), (3904, 6656, '3.9/6.6'), (5952, 4608, '5.8/4.5'), (6976, 3584, '6.8/3.5'), (8000, 2560, '7.8/2.5'),
          (8512, 2048, '8.3/2.0 (the target: 2 GB VRAM, the rest ballooned)'), (10048, 512, '9.8/0.5')]
DEMAND, POOL_LOSS, BO_MIB = 5900, 1024, 16
RESERVE_MIB = 68                # gpud's standing reserve (ps5_balloon_policy.h: 64 MiB and its sixteenth for dust)


class GpuBalloon(bal.Balloon):
    def k0(self):
        """The K0 loader rejection cases are scripts/core-k0.py's business (and move with the loader); this test needs the loaded core, not a proof of the loader."""

    def invoke(self, step, action, *extra, limit=600, required=True):
        if step == 'vm-up':
            extra += ('--mem-mib', str(VM_MEM_MIB))         # the guest is --ram-mib of the VM's memory
        return super().invoke(step, action, *extra, limit=limit, required=required)

    def run(self, step, command, limit=120, required=True, *, setup_transport=False):
        # The swap disk: a sparse file next to the scratch image (in the VM's overlay, which the run resets when it ends), the guest's third disk.
        if step == 'prepare-private-scratch':
            command += f' && truncate -s {SWAP_GIB}g {self.work}/swap.img && chmod 600 {self.work}/swap.img'
        return super().run(step, command, limit, required, setup_transport=setup_transport)

    def control(self, step, *arguments, required=True):
        if step == 'boot':
            arguments += ('--disk-rw', self.work + '/swap.img')
        return super().control(step, *arguments, required=required)


def run_e2e(q, label, ctl, e2e_args, leave_mib, hog_seconds=HOG_SECONDS, mode='cold'):
    """The hog starts first, the e2e runs under its pressure, the hog's verdict is collected last."""
    mark = len(q.console_text)
    # the trailing sleep: the harness waits at most 120 s for the hog, which ends by reading all of its memory back from swap
    text = (f'{ctl} spawn --console /mnt/fixtures/balloon_probe-linux hog {hog_seconds} {leave_mib} 0 {mode}; sleep 20; {ctl} balloon query; '
            f'{ctl} balloon gpu-e2e {e2e_args}; {ctl} balloon query; sleep {hog_seconds // 2}')
    row = q.run(f'bl-gpu-{label}', text, 600, required=False)
    objs = common.objects(row.get('stdout', ''))
    spawned = next((o for o in objs if o.get('operation') == 'spawn'), {})
    rows = [o for o in objs if str(o.get('action', '')).startswith('gpu-e2e-')]
    summary = next((o for o in rows if o.get('action') == 'gpu-e2e-summary'), {})
    q.emit(dict(kind='balloon-gpu-e2e', label=label, summary=summary, rows=rows[:40], tail=(row.get('stdout', '') + row.get('stderr', ''))[-800:]))
    q.check(f'bl-gpu-{label}-ran', bool(summary), dict(stdout=row.get('stdout', '')[-1200:], stderr=row.get('stderr', '')[-600:]))
    done = {}
    if spawned.get('pid', 0) > 1:
        done = q.wait(f'bl-gpu-{label}-hog-wait', spawned['pid'], expected_status=None)
    out = q.console_text[mark:]
    finished = [r for r in common.objects(out) if r.get('event') == 'done']
    hog = [r for r in common.objects(out) if r.get('event') == 'hog']
    avail = [r.get('avail_mib', 0) for r in hog]
    q.emit(dict(kind='balloon-gpu-hog', label=label, status=done.get('status'), done=finished, hog_mib=max([r.get('hog_mib', 0) for r in hog] or [0]),
                avail_min_mib=min(avail or [0]), avail_max_mib=max(avail or [0])))
    q.check(f'bl-gpu-{label}-hog-intact', done.get('status') == 0 and finished and finished[-1].get('ok') is True and finished[-1].get('corrupt_words') == 0,
            dict(status=done.get('status'), done=finished))
    return summary, rows, avail


def gpu(q):
    ram = q.args.ram_mib
    ctl = shlex.quote(q.ctl_path)
    floor = max(384, ram // 10)                         # the guest driver's floor (kernel/drivers/virtio/virtio_balloon.c LKL_GTT_FLOOR_*)
    leave = floor + 96                                  # MemAvailable the hog leaves: the balloon gets almost nothing without swapping the hog out
    cap = ram * 60 // 100                               # the core's cap

    def info():
        row, out = q.probe('info', 'info')
        rows = [r for r in common.objects(out) if r.get('fixture') == 'balloon_probe' and r.get('event') == 'info']
        q.check('bl-info-balloon-in-kernel', row.get('status') == 0 and rows and rows[-1].get('vmstat_balloon') == 1, dict(status=row.get('status'), rows=rows, out=out[-600:]))
        log = q.logs('bl-gpu-banner')
        q.check('bl-gpu-driver-in-gtt-mode', 'GTT mode' in log, [line for line in log.splitlines() if 'balloon' in line.lower()][:8])
        row, out = q.probe('swapon', 'swapon', 'vdc')
        q.check('bl-gpu-swap-on', row.get('status') == 0, dict(status=row.get('status'), out=out[-600:]))
    q.gate('bl-info', info)

    def release(label):
        q.balloon_rows(f'bl-gpu-{label}-release', 'target', '0')
        rows = q.balloon_rows(f'bl-gpu-{label}-released', 'wait-actual-le', '0', '90000', required=False)
        q.check(f'bl-gpu-{label}-balloon-empties', rows and rows[-1].get('action') == 'wait-ok', rows)

    def control():
        # The guest's idle memory is the GPU's when asked (distress is what refuses: the thrash gate).
        summary, rows, avail = run_e2e(q, 'control', ctl, 'pool_mib=64 bo_mib=32 bos=6 limit_ms=8000 hold_ms=500', leave, hog_seconds=45)
        q.check('bl-gpu-control-guest-under-pressure', avail and min(avail) < 768, dict(avail=avail[-12:]))
        q.check('bl-gpu-control-served', summary.get('failed', 0) == 0 and summary.get('from_balloon', 0) > 0, summary)
        release('control')
    q.gate('bl-gpu-control', control)

    def check_returns(label, summary):
        q.check(f'bl-gpu-{label}-no-over-ask', summary.get('over_need', 1) == 0, summary)
        q.check(f'bl-gpu-{label}-no-ctl-errors', summary.get('ctl_errors', 1) == 0, summary)
        q.check(f'bl-gpu-{label}-everything-returned', summary.get('returned') == 1, summary)
        q.check(f'bl-gpu-{label}-pages-back-with-half-the-loans', summary.get('partial_return_ms', 0) > 0, summary)
        q.check(f'bl-gpu-{label}-pages-back-after-all', summary.get('return_ms', 0) > 0 and summary.get('held_after_mib', 10 ** 9) <= RESERVE_MIB + 2, summary)

    def case(guest, vram, name):
        f = ram / guest
        pool = max(BO_MIB, round(max(0, vram - POOL_LOSS) * f))
        bos = -(-round(DEMAND * f) // BO_MIB)
        need = max(0, bos * BO_MIB - pool)                     # what the balloon has to serve
        label = f'split-{guest}-{vram}'
        q.check(f'bl-gpu-{label}-fits-the-cap', need <= cap - BO_MIB, dict(need=need, cap=cap))      # a run with too little --ram-mib proves nothing
        summary, rows, avail = run_e2e(q, label, ctl, f'pool_mib={pool} bo_mib={BO_MIB} bos={bos} limit_ms=120000 hold_ms=1500', leave)
        q.emit(dict(kind='balloon-gpu-split', name=name, guest_mib=guest, vram_mib=vram, scale=f, pool_mib=pool, bos=bos, balloon_need_mib=need, leave_mib=leave, summary=summary))
        q.check(f'bl-gpu-{label}-every-buffer-placed', summary.get('placed') == bos and summary.get('failed') == 0, summary)
        q.check(f'bl-gpu-{label}-from-guest-pages', summary.get('from_balloon', 0) >= need // BO_MIB, summary)
        q.check(f'bl-gpu-{label}-served-in-bounded-time', summary.get('max_balloon_serve_ms', 10 ** 9) < 120000, summary)
        check_returns(label, summary)
        q.log_clean(label)
        release(label)
        return summary

    results = {}

    def gate_for(guest, vram, name):
        def run():
            results[(guest, vram)] = case(guest, vram, name)
        return run

    for guest, vram, name in SPLITS:           # one gate per split: a split that fails does not stop the ones after it
        q.gate(f'bl-gpu-split-{guest}-{vram}', gate_for(guest, vram, name))

    def overcommit():
        # More than the guest can ever lend: what fits is served, the rest is refused, nothing is OOM-killed and everything comes back.
        bo = 64
        bos = (cap + 768) // bo
        summary, rows, avail = run_e2e(q, 'overcommit', ctl, f'pool_mib=64 bo_mib={bo} bos={bos} limit_ms=120000 hold_ms=500', leave)
        q.check('bl-gpu-overcommit-serves-what-exists', (summary.get('from_balloon', 0) + 1) * bo + RESERVE_MIB >= cap - 2 * bo, dict(cap=cap, summary=summary))
        q.check('bl-gpu-overcommit-refuses-the-rest', summary.get('failed', 0) > 0, summary)
        check_returns('overcommit', summary)
        q.log_clean('overcommit')
        release('overcommit')
    q.gate('bl-gpu-overcommit', overcommit)

    def thrash():
        # The guest is already thrashing (a working set larger than its RAM, read over and over): the GPU gets next to nothing and the guest keeps what it has.
        bo = 32
        bos = ram * 30 // 100 // bo
        summary, rows, avail = run_e2e(q, 'thrash', ctl, f'pool_mib=64 bo_mib={bo} bos={bos} limit_ms=8000 hold_ms=500', ram * 110 // 100, mode='over')
        q.check('bl-gpu-thrash-guest-keeps-its-memory', summary.get('from_balloon', 10 ** 9) * bo <= bos * bo // 4, dict(asked_mib=bos * bo, summary=summary))
        check_returns('thrash', summary)
        q.log_clean('thrash')
        release('thrash')
    q.gate('bl-gpu-thrash', thrash)

    def trace():
        # A game's allocations (pf276 SotTR, scaled to this guest) while total demand fits: the hog leaves room for the GPU's peak, so nothing has to go to the swap disk.
        peak = ram * 40 // 100
        summary, rows, avail = run_e2e(q, 'trace', ctl, f'pool_mib=64 trace=1 peak_mib={peak}', floor + peak + 256, hog_seconds=90)
        q.check('bl-gpu-trace-nothing-refused', summary.get('failed', 1) == 0 and summary.get('from_balloon', 0) > 100, summary)
        q.check('bl-gpu-trace-allocations-fast', summary.get('p99_ms', 10 ** 9) < 1000 and summary.get('max_ms', 10 ** 9) < 8000, summary)
        q.check('bl-gpu-trace-no-disk-swapout', summary.get('swapped_out_mib', 10 ** 9) <= 32, summary)
        q.check('bl-gpu-trace-loans-return', summary.get('level_return_ms', 0) > 0 and summary.get('return_ms', 0) > 0 and summary.get('returned') == 1, summary)
        q.check('bl-gpu-trace-no-over-ask', summary.get('over_need', 1) == 0 and summary.get('ctl_errors', 1) == 0, summary)
        q.log_clean('trace')
        release('trace')
    q.gate('bl-gpu-trace', trace)


def main():
    subprocess.run([sys.executable, str(ROOT / 'scripts/balloon-gpu-e2e-headers.py'), *[a for a in sys.argv[1:] if a.startswith('--wayland=')]], check=True)       # stages tools/lklctl/gpu_e2e before the native build syncs lklctl
    sys.argv[1:] = [a for a in sys.argv[1:] if not a.startswith('--wayland=')]
    q = GpuBalloon()
    q.args_extra = dict(pagecache_cycles=0, k0_cycles=1)
    q.planned = ['bl-info', 'bl-gpu-control'] + [f'bl-gpu-split-{g}-{v}' for g, v, _ in SPLITS] + ['bl-gpu-overcommit', 'bl-gpu-thrash', 'bl-gpu-trace']

    def workload(q):
        q.mode = '1'
        gpu(q)
    return base.run_guarded(q, workload)


if __name__ == '__main__':
    sys.exit(main())
