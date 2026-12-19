#!/usr/bin/env python3
"""The GPU's guest-RAM memory, end to end: the real core balloon device, the real guest driver (GTT mode) in the LKL VM, gpud's policy and RADV's placement over a mock direct pool.

Why: every console run showed the balloon at lent=0 / actual=0 while allocations failed.  The pieces had host tests, never the whole chain.  This drives it on a native FreeBSD VM tier (the
same harness as scripts/core-balloon.py, the test-only blob with the balloon test owner) with the guest under memory pressure:

  1. the guest's fixture hog holds anonymous memory so MemAvailable sits under the core's raise guard (the state BL4's asset streaming leaves the guest in);
  2. `lklctl balloon gpu-e2e` (tools/lklctl/balloon_gpu_e2e.c) plays the GPU: a mock pool of `pool_mib` MiB that runs dry, a game allocating `bos` buffers of `bo_mib` MiB, gpud's policy thread
     (the shipped ps5_balloon_policy.h / ps5_balloon_gpud.h, polling the real core) and RADV's placement order and bounded wait (the shipped radv_ps5_placement.h / ps5_balloon_heap.h) taking
     groups from the real core's GET and returning them with PUT;
  3. gates: control (STARVED off: gpud before the fix) is refused by the guest's guards; the real run serves every buffer past the pool from guest pages inside the bound, the core's loans equal
     the allocator's, everything goes back, the guest driver ran in GTT mode, the hog's data is intact, nothing was OOM-killed.

  python3 scripts/core-balloon-gpu.py --slot N --tier 14 --blob build/<private>/lkl-core.bin --ram-mib 1536 --output artifacts/balloon-gpu-<tier>.jsonl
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

HOG_SECONDS = 50

# The console's splits, from the collector log: guest RAM and the launcher's "RADV device-local target" (guest + target = 10560 MiB on every boot).  BL4 wants about DEMAND MiB of GPU memory in
# total; the compositor and the guest's other GPU clients keep POOL_LOSS MiB of the direct pool, so the game's own pool is target - POOL_LOSS and the rest comes through the balloon.  The model keeps the
# guest's RAM (the VM's), scales every size by VM_RAM / guest, and leaves the guest just what it needs besides the balloon, so "the same as 5/6" means: the same verdict at a different split.
SPLITS = [(4928, 5632, 'ref-5-6 (the one config that runs)'), (3904, 6656, '3.9/6.6'), (5952, 4608, '5.8/4.5'), (6976, 3584, '6.8/3.5'), (8000, 2560, '7.8/2.5'),
          (8512, 2048, '8.3/2.0 (the target: 2 GB VRAM, the rest ballooned)'), (10048, 512, '9.8/0.5')]
DEMAND, POOL_LOSS, BO_MIB, MARGIN_MIB = 5900, 1024, 16, 96       # the guest keeps its own floor (5 % of its RAM, core: BALLOON_STARVED_FLOOR_PCT) and MARGIN_MIB more beyond what the balloon takes


class GpuBalloon(bal.Balloon):
    def k0(self):
        """The K0 loader rejection cases are scripts/core-k0.py's business (and move with the loader); this test needs the loaded core, not a proof of the loader."""


def run_e2e(q, label, ctl, e2e_args, hog_seconds=HOG_SECONDS, leave_mib=None):
    """The hog starts first, the e2e runs under its pressure, the hog's verdict is collected last."""
    mark = len(q.console_text)
    text = (f'{ctl} spawn --console /mnt/fixtures/balloon_probe-linux hog {hog_seconds} {leave_mib if leave_mib is not None else q.leave_mib}; sleep 12; {ctl} balloon query; '
            f'{ctl} balloon gpu-e2e {e2e_args}; {ctl} balloon query')
    row = q.run(f'bl-gpu-{label}', text, 300, required=False)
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
    avail = [r.get('avail_mib', 0) for r in common.objects(out) if r.get('event') == 'hog']
    q.emit(dict(kind='balloon-gpu-hog', label=label, status=done.get('status'), done=finished, avail_min_mib=min(avail or [0]), avail_max_mib=max(avail or [0])))
    q.check(f'bl-gpu-{label}-hog-intact', done.get('status') == 0 and finished and finished[-1].get('ok') is True and finished[-1].get('corrupt_words') == 0,
            dict(status=done.get('status'), done=finished))
    return summary, rows, avail


def gpu(q):
    ram = q.args.ram_mib
    ctl = shlex.quote(q.ctl_path)
    q.leave_mib = max(300, ram // 5)                    # MemAvailable the hog leaves: far under the core's raise guard (the larger of 768 MiB and 15 %)
    pool_mib, bo_mib, bos = 64, 32, 6                   # 192 MiB asked, 64 MiB in the mock pool: 4 buffers (128 MiB) must come from guest pages

    def info():
        row, out = q.probe('info', 'info')
        rows = [r for r in common.objects(out) if r.get('fixture') == 'balloon_probe' and r.get('event') == 'info']
        q.check('bl-info-balloon-in-kernel', row.get('status') == 0 and rows and rows[-1].get('vmstat_balloon') == 1, dict(status=row.get('status'), rows=rows, out=out[-600:]))
        log = q.logs('bl-gpu-banner')
        q.check('bl-gpu-driver-in-gtt-mode', 'GTT mode' in log, [line for line in log.splitlines() if 'balloon' in line.lower()][:8])
    q.gate('bl-info', info)

    def control():
        # gpud before the fix: no STARVED flag.  The guest is under pressure, the core's guards refuse the raise, the buffers past the pool do not get placed.
        summary, rows, avail = run_e2e(q, 'control', ctl, f'pool_mib={pool_mib} bo_mib={bo_mib} bos={bos} limit_ms=8000 hold_ms=500 starved=0', hog_seconds=45)
        q.check('bl-gpu-control-guest-under-pressure', avail and max(avail[len(avail) // 4:] or [0]) < 768, dict(avail=avail[-12:]))
        q.check('bl-gpu-control-refused', summary.get('failed', 0) > 0, summary)           # the test has teeth: without the fix the allocation fails
        q.balloon_rows('bl-gpu-control-release', 'target', '0')
        q.balloon_rows('bl-gpu-control-released', 'wait-actual-le', '0', '60000', required=False)
    q.gate('bl-gpu-control', control)

    def case(guest, vram, name):
        f = ram / guest
        pool = max(BO_MIB, round(max(0, vram - POOL_LOSS) * f))
        demand = round(DEMAND * f)
        bos = -(-demand // BO_MIB)
        need = max(0, bos * BO_MIB - pool)                     # what the balloon has to serve
        floor = max(64, ram * 5 // 100)
        leave = need + floor + MARGIN_MIB
        guard = max(768, ram * 15 // 100)                       # the core's plain raise guard: under it a plain TARGET is refused and only the STARVED path can raise
        label = f'split-{guest}-{vram}'
        summary, rows, avail = run_e2e(q, label, ctl, f'pool_mib={pool} bo_mib={BO_MIB} bos={bos} limit_ms=15000 hold_ms=1500 starved=1', hog_seconds=HOG_SECONDS, leave_mib=leave)
        q.emit(dict(kind='balloon-gpu-split', name=name, guest_mib=guest, vram_mib=vram, scale=f, pool_mib=pool, bos=bos, balloon_need_mib=need, leave_mib=leave, summary=summary))
        q.check(f'bl-gpu-{label}-every-buffer-placed', summary.get('placed') == bos and summary.get('failed') == 0, summary)
        q.check(f'bl-gpu-{label}-from-guest-pages', summary.get('from_balloon', 0) >= need // BO_MIB, summary)
        q.check(f'bl-gpu-{label}-served-in-bounded-time', summary.get('max_balloon_serve_ms', 10 ** 9) < 15000, summary)
        q.check(f'bl-gpu-{label}-policy-flagged-starved', need == 0 or leave >= guard or summary.get('policy_flagged', 0) >= 1, summary)
        q.check(f'bl-gpu-{label}-no-ctl-errors', summary.get('ctl_errors', 1) == 0, summary)
        q.check(f'bl-gpu-{label}-everything-returned', summary.get('returned') == 1, summary)
        q.log_clean(label)
        q.balloon_rows(f'bl-gpu-{label}-release', 'target', '0')
        rows = q.balloon_rows(f'bl-gpu-{label}-released', 'wait-actual-le', '0', '90000', required=False)
        q.check(f'bl-gpu-{label}-balloon-returns-to-the-guest', rows and rows[-1].get('action') == 'wait-ok', rows)
        return summary

    results = {}

    def gate_for(guest, vram, name):
        def run():
            results[(guest, vram)] = case(guest, vram, name)
        return run

    for guest, vram, name in SPLITS:           # one gate per split: a split that fails does not stop the ones after it
        q.gate(f'bl-gpu-split-{guest}-{vram}', gate_for(guest, vram, name))

    def equivalent():
        ref = results.get((4928, 5632), {})
        for (guest, vram), summary in results.items():
            q.check(f'bl-gpu-split-{guest}-{vram}-same-verdict-as-the-reference',
                    bool(summary) and (summary.get('failed'), summary.get('returned'), summary.get('ctl_errors')) == (ref.get('failed'), ref.get('returned'), ref.get('ctl_errors')), dict(split=summary, ref=ref))
    q.gate('bl-gpu-splits-equivalent', equivalent)


def main():
    subprocess.run([sys.executable, str(ROOT / 'scripts/balloon-gpu-e2e-headers.py')], check=True)       # stages tools/lklctl/gpu_e2e before the native build syncs lklctl
    q = GpuBalloon()
    q.args_extra = dict(pagecache_cycles=0, k0_cycles=1)
    q.planned = ['bl-info', 'bl-gpu-control'] + [f'bl-gpu-split-{g}-{v}' for g, v, _ in SPLITS] + ['bl-gpu-splits-equivalent']

    def workload(q):
        q.mode = '1'
        gpu(q)
    return base.run_guarded(q, workload)


if __name__ == '__main__':
    sys.exit(main())
