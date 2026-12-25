#!/usr/bin/env python3
"""What one call into Linux costs, and whether every thread still gets its turn and its wake-ups: testbed/run.py new --scenario calls

Two cores in one FreeBSD VM, one after the other, so that both numbers come from the same machine: `base` is the commit $TB_CALLS_BASE
(default HEAD; on GitHub, where the patch under test is a commit, the one before it), `head` the working tree. The guest is Ubuntu without a GPU.
  getppid   one thread, then one per CPU at once: median, 90th and 99th percentile of 200,000 calls each
  futex     a wake that finds nobody waiting, one thread per CPU at once
  starvation    fixtures/lease_fairness.c: 16 threads that never stop calling, no gap over 500 ms
  lost wake-ups fixtures/wake_race.c (19 ways to wait) and fixtures/wake_stress.c, both with deadlines
Passes when `head` takes under 2 us per call alone and with every CPU busy, and no test fails on it. Evidence: testbed/artifacts/new/calls-*/.
"""
import json
import os
import statistics
import subprocess
import time

import run as tb

LIMIT_NS = 2000
PROGRAMS = ('ps5-syscall-bench/getppid_pct', 'syscall_cost', 'lease_fairness', 'wake_race', 'wake_stress')
TESTS = {'starvation': './lease_fairness 16 10 500', 'wake_race': './wake_race -t 1', 'wake_stress': './wake_stress 15 2 0xff 3000'}


def sources(side):
    tree = f'{tb.KVM}/{side}/lkl-freebsd'
    tb.kvm(f'rm -rf {tb.KVM}/{side} && mkdir -p {tree}')
    if side == 'base':
        rev = os.environ.get('TB_CALLS_BASE') or ('HEAD~1' if os.environ.get('GITHUB_ACTIONS') else 'HEAD')
        data = subprocess.run(['git', '-C', str(tb.ROOT), 'archive', rev], check=True, capture_output=True).stdout
        tb.run(['ssh', '-o', 'BatchMode=yes', tb.HOST, f'tar -xf - -C {tree}'], input=data, timeout=600)
    else:
        listed = tb.run(['git', '-C', str(tb.ROOT), 'ls-files', '-co', '--exclude-standard', '-z']).stdout.split('\0')
        files = [f for f in listed if f and not f.startswith(('testbed/', '.omp/')) and (tb.ROOT / f).is_file()]
        tb.run(['rsync', '-a', '--from0', '--files-from=-', f'{tb.ROOT}/', f'{tb.HOST}:{tree}/'], input='\0'.join(files), timeout=1200)
    # the private core builder records provenance from git
    tb.kvm(f"cd {tree} && git init -q && git add -A && git -c user.name=testbed -c user.email=testbed@localhost commit -q -m {side}")


def native(side):
    """The loader and lklctl in the VM, against this side's blob."""
    tree, dest = f'{tb.KVM}/{side}/lkl-freebsd', f'{tb.VM_TB}/{side}/lkl-freebsd'
    tb.vm(f'mkdir -p {dest}')
    keep = (f"--exclude=/.git/ --include=/build/ --include=/build/tb-{side}/ --include=/build/tb-{side}/lkl-core.bin "
            f"--include='/build/tb-{side}/bundle/***' --exclude='/build/**'")
    tb.kvm(f"rsync -a --delete {keep} -e '{tb.HOST_TO_VM}' {tree}/ root@127.0.0.1:{dest}/", timeout=1200)
    tb.vm(f'cd {dest} && cp -R build/tb-{side}/bundle/. . && make -C kmod/lkl_loader LKL_CORE_TEST=1 && make -C tools/lklctl clean all', timeout=1200)


def boot(side, run):
    tree = f'{tb.VM_TB}/{side}/lkl-freebsd'
    inputs = '/home/builder/lkl-inputs'
    r = tb.vm(f'mkdir -p {run} && cp {inputs}/rootfs.base.ext4 {run}/root.ext4 && cp {inputs}/cidata.img {run}/ && '
              f'install -m 600 {tree}/build/tb-{side}/lkl-core.bin /boot/modules/lkl-core.bin && kldload {tree}/kmod/lkl_loader/lkl_loader.ko && '
              f'cd {tree}/tools/lklctl && ./lklctl init && {{ daemon -f -p {run}/follower.pid ./lklctl logs --follow --output {run}/core-ring.log; '
              f'./lklctl boot --ram-mib 2048 --cmdline "loglevel=7 ds=nocloud;s=file:///var/lib/cloud/seed/nocloud/" --disk-rw {run}/root.ext4 '
              f'--disk-ro {run}/cidata.img --mount-root --root-disk 0 --root-fstype ext4 '
              '--mount 1:vfat:/var/lib/cloud/seed/nocloud:ro,nosuid,nodev,noexec,mkdir --init /sbin/init --init-arg /sbin/init '
              '--init-env PATH=/usr/sbin:/usr/bin:/sbin:/bin --netdev --net-address 10.0.2.15 --lease-watchdog-ms 1500 --fastcall --fastfutex --no-oracle; }',
              timeout=900, check=False)
    if r.returncode:
        raise SystemExit(f'{side}: boot failed: {r.stdout[-3000:]}\n{r.stderr[-3000:]}\n{tb.vm(f"tail -60 {run}/core-ring.log", check=False).stdout}')
    tb.wait_guest()


def halt(side, run):
    ctl = f'{tb.VM_TB}/{side}/lkl-freebsd/tools/lklctl/lklctl'
    r = tb.vm(f'{ctl} snapshot core > {run}/core-snapshot.json; {ctl} spawn /usr/bin/systemctl poweroff; '
              f'for n in $(seq 1 60); do {ctl} snapshot core | grep -q \'"proc_pid1_exits":[1-9]\' && break; sleep 2; done; '
              f'{ctl} halt; echo HALT=$?; sleep 2; kill $(cat {run}/follower.pid); {ctl} reset; echo RESET=$?; kldunload lkl_loader; echo UNLOAD=$?; '
              f'rm -f {run}/root.ext4', timeout=600, check=False)
    return r.stdout


def measure(side, out):
    run = f'{tb.VM_TB}/runs/calls-{side}-{time.strftime("%Y%m%dT%H%M%S")}'
    boot(side, run)
    result = {}
    try:
        for program in PROGRAMS:
            name = program.rsplit('/', 1)[-1]
            tb.run(['gcc', '-O2', '-static', '-pthread', '-o', str(out / name), str(tb.ROOT / 'fixtures' / f'{program}.c')])
            tb.guest(f'cat > {name} && chmod +x {name}', input=(out / name).read_bytes())
            (out / name).unlink()
        cpus = int(tb.guest('nproc').stdout)
        time.sleep(20)                       # the first boot's services
        rows = {'one': tb.jsonl_text(tb.guest('./getppid_pct one').stdout)}
        rows['all'] = tb.jsonl_text(tb.guest(f'for n in $(seq {cpus}); do ./getppid_pct all & done; wait').stdout)
        result['getppid'] = {k: {f: round(statistics.mean(r[f] for r in v)) for f in ('p50_ns', 'p90_ns', 'p99_ns')} for k, v in rows.items()}
        futex = tb.jsonl_text(tb.guest(f'for n in $(seq {cpus}); do ./syscall_cost 20000 & done; wait').stdout)
        result['futex_wake_nobody_ns'] = round(statistics.mean(r['futex_wake_nowait']['p50'] for r in futex))
        result['cpus'] = cpus
        result['tests'] = {}
        for name, command in TESTS.items():
            r = tb.guest(command, timeout=300, check=False)
            (out / f'{side}-{name}.txt').write_text(r.stdout + r.stderr)
            result['tests'][name] = r.returncode
    finally:
        (out / f'{side}-core-ring.log').write_text(tb.vm(f'cat {run}/core-ring.log', check=False).stdout)
        (out / f'{side}-halt.txt').write_text(halt(side, run))
    return result


def main():
    out = tb.TESTBED / 'artifacts/new' / f'calls-{time.strftime("%Y%m%dT%H%M%S")}'
    out.mkdir(parents=True)
    sides = ('base', 'head')
    for side in sides:
        sources(side)
        tb.build_blob(side, out)
    tb.vm_up(packages=False)
    results = {}
    for side in sides:
        native(side)
        results[side] = measure(side, out)
        tb.log(side, json.dumps(results[side]))
        (out / 'result.json').write_text(json.dumps(results, indent=1))
    head = results['head']
    passed = all(head['getppid'][k]['p50_ns'] < LIMIT_NS for k in ('one', 'all')) and not any(head['tests'].values())
    print(f"calls: {'PASS' if passed else 'FAIL'}: {json.dumps(results)}")
    return int(not passed)
