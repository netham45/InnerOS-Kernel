#!/usr/bin/env python3
"""The accessed bit (memory-design 3.6.1): does the guest keep a hot mapped set resident while a reader streams through more data than fits?

`fixtures/hotset_probe.c` maps a data disk: a thread touches the first HOT MiB at random with plain loads (only the native accessed bit sees those), the main thread maps, reads once
and unmaps the next COLD MiB, PASSES times.  An mlocked ballast brings MemAvailable to AVAIL MiB first, so both systems run the same squeeze.  The hot set fits, hot + cold does not.

Two runs, the same probe and shape:

  stock   python3 scripts/core-hotset.py stock --output artifacts/hotset-stock.json
          a stock x86_64 Linux 6.12 (the kernel.org release the guest kernel is based on; x86_64_defconfig + kvm_guest.config, built once on kvmhost: /root/accbit/stock-kernel) in a plain qemu VM on kvmhost, the probe as PID 1 from an
          initramfs, the data disk virtio.  Kernel, initramfs and disk live in /root/accbit/stock* on kvmhost.
  port    python3 scripts/core-hotset.py --slot N --tier 14 --blob build/<core-test>/lkl-core.bin --ram-mib 1024 --output artifacts/hotset-port.jsonl [--stock artifacts/hotset-stock.json]
          the core on a native FreeBSD tier with the guest kernel, the probe spawned under the fixture PID 1, the data disk a sparse image in the FreeBSD VM.

Verdict of a port run (`hs-*` assertions): the probe completed, the hot set stayed resident (lowest residency after a pass >= HOTSET_MIN_RESIDENT, default 95 %), the hot thread
took few major faults while the stream ran (<= HOTSET_MAX_MAJFLT_PCT of the hot pages, default 2 %), and, with --stock, it is no worse than stock Linux by more than the margins.

Mutants (HOTSET_MUTANT, the loader's accessed-bit thunk kmod/lkl_loader/lkl_tables.c native_pmap_young is edited in the VM before it is built; these runs must FAIL):
  never-cleared  the native bit is read but never cleared
  always-set     every page always reports used
  ignored        the native bit is never reported (the old behaviour: only the software bit counts)
Fixtures are compiled on kvmhost (gcc -static), never on the workstation.
"""
import importlib.util
import json
import os
from pathlib import Path
import re
import shlex
import subprocess
import sys
import time

ROOT = Path(__file__).resolve().parents[1]
HOST = 'kvmhost'

# (hot MiB, cold MiB, MemAvailable target MiB, passes) and the data disk; the guest/VM RAM is 1024 MiB on both sides.  Stock 6.12 keeps all of a 128 or 224 MiB hot set
# beside this stream and loses half of a 256 MiB one (the active list's share of the file LRU): 128 leaves margin, so a failure means aging, not the edge.
SHAPE = tuple(int(x) for x in os.environ.get('HOTSET_SHAPE', '128,768,384,3').split(','))
DATA_MIB = 1024
VM_MIB = 1024
MIN_RESIDENT = float(os.environ.get('HOTSET_MIN_RESIDENT', '95'))
MAX_MAJFLT_PCT = float(os.environ.get('HOTSET_MAX_MAJFLT_PCT', '2'))
STOCK_RESIDENT_MARGIN = 5.0                     # percentage points below stock
STOCK_MAJFLT_FACTOR, STOCK_MAJFLT_SLACK = 2.0, 256
MUTANTS = {
    # (sed programs on kmod/lkl_loader/lkl_tables.c (FreeBSD sed: -i ''), a fixed string that must be gone afterwards)
    'never-cleared': ([r's/__atomic_fetch_and(p, ~(uint64_t)X86_PG_A, __ATOMIC_RELAXED)/__atomic_load_n(p, __ATOMIC_RELAXED)/',
                       r's/__atomic_fetch_and(&t\[NATIVE_PT_INDEX(va, shift)\], ~(uint64_t)X86_PG_A, __ATOMIC_RELAXED)/__atomic_load_n(\&t[NATIVE_PT_INDEX(va, shift)], __ATOMIC_RELAXED)/'],
                      '__atomic_fetch_and('),
    'always-set': ([r's/int young = 0, top_shift = PML4SHIFT;/int young = 1, top_shift = PML4SHIFT;/'], 'int young = 0, top_shift'),
    'ignored': ([r's/return (young);/return (young \& 0);/'], 'return (young);'),
}
BAD_KERNEL = re.compile(r'(?i)(Out of memory|oom-kill|Oops|BUG:|WARNING: CPU|Kernel panic|general protection|Killed process)')


def objects(text):
    rows = []
    for line in text.splitlines():
        line = line.strip()
        start = line.find('{"fixture":"hotset_probe"')
        if start < 0:
            continue
        try:
            rows.append(json.loads(line[start:]))
        except ValueError:
            pass
    return rows


def ssh(command, timeout, input=None):
    return subprocess.run(['ssh', '-o', 'BatchMode=yes', HOST, command], input=input, capture_output=True, timeout=timeout)


def compile_remote(names, remote):
    """Compile fixtures/<name>.c statically on kvmhost into REMOTE/<name>-linux; returns the remote paths."""
    tar = subprocess.run(['tar', '-C', str(ROOT / 'fixtures'), '-cf', '-', *[name + '.c' for name in names]], capture_output=True, check=True).stdout
    build = ' && '.join(f'gcc -std=gnu11 -O2 -g -static -pthread -fno-pie -no-pie -Wall -Wextra {name}.c -o {name}-linux' for name in names)
    r = ssh(f'set -e; rm -rf {remote}; mkdir -p {remote}; cd {remote}; tar -xf -; {build}', 300, input=tar)
    if r.returncode:
        raise SystemExit('fixture build on kvmhost failed: ' + r.stderr.decode(errors='replace')[-2000:])
    return [f'{remote}/{name}-linux' for name in names]


# ---- stock Linux in a qemu VM on kvmhost ------------------------------------------------------------------------------------------------------------------------------------
def stock(argv):
    import argparse
    parser = argparse.ArgumentParser(prog='core-hotset.py stock')
    parser.add_argument('--kernel', default='/root/accbit/stock-kernel/bzImage-6.12-x86_64_defconfig-kvm_guest')
    parser.add_argument('--work', default='/root/accbit/stock-run')
    parser.add_argument('--output', type=Path, default=ROOT / 'artifacts/hotset-stock.json')
    args = parser.parse_args(argv)
    hot, cold, avail, passes = SHAPE
    probe, = compile_remote(['hotset_probe'], args.work + '/src')
    w = shlex.quote(args.work)
    script = (f'set -e; cd {w}; rm -rf initrd && mkdir -p initrd/proc initrd/sys initrd/dev && cp {probe} initrd/init && mknod initrd/dev/console c 5 1 && '
              f'(cd initrd && find . | cpio -o -H newc --quiet | gzip -1) > init.cpio.gz && rm -f data.img && truncate -s {DATA_MIB}m data.img && '
              f'uname -r > host.txt && sha256sum {shlex.quote(args.kernel)} init.cpio.gz | tee sums.txt && rm -f serial.log && '
              f'timeout 1800 qemu-system-x86_64 -name accbit-stock -machine pc -accel kvm -cpu host -m {VM_MIB} -smp 2 -kernel {shlex.quote(args.kernel)} -initrd init.cpio.gz '
              f'-append "console=ttyS0 panic=-1 rdinit=/init -- /dev/vda {hot} {cold} {avail} {passes}" '
              f'-drive file=data.img,format=raw,if=virtio -display none -monitor none -serial file:serial.log -no-reboot; echo qemu_exit=$?; '
              f'rm -f data.img; cat serial.log')
    started = time.time()
    r = ssh(script, 2000)
    text = r.stdout.decode(errors='replace')
    rows = objects(text)
    result = next((row for row in reversed(rows) if row.get('event') == 'result'), None)
    kernel_version = next((line for line in text.splitlines() if 'Linux version' in line), '')
    record = dict(kind='hotset-stock', shape=dict(hot_mib=hot, cold_mib=cold, avail_mib=avail, passes=passes, data_mib=DATA_MIB, vm_mib=VM_MIB),
                  kernel=kernel_version.strip(), ssh_exit=r.returncode, elapsed_s=round(time.time() - started, 1), rows=rows, result=result,
                  bad_kernel=[line for line in text.splitlines() if BAD_KERNEL.search(line)][:12], sums=[line for line in text.splitlines() if 'bzImage' in line or 'init.cpio' in line][:2])
    args.output.parent.mkdir(parents=True, exist_ok=True)
    args.output.write_text(json.dumps(record, indent=1) + '\n')
    print(json.dumps(dict(record, rows=len(rows)), indent=1))
    return 0 if result is not None and not record['bad_kernel'] else 1


# ---- the port on a native FreeBSD tier ------------------------------------------------------------------------------------------------------------------------------------------
def port():
    spec = importlib.util.spec_from_file_location('core_smoke_base', ROOT / 'scripts/core-smoke.py')
    base = importlib.util.module_from_spec(spec)
    sys.modules['core_smoke_base'] = base
    spec.loader.exec_module(base)
    common = base.common
    mutant = os.environ.get('HOTSET_MUTANT', '')
    if mutant and mutant not in MUTANTS:
        sys.exit('HOTSET_MUTANT must be one of ' + ', '.join(MUTANTS))
    stock_path = None
    if '--stock' in sys.argv:
        index = sys.argv.index('--stock')
        stock_path = Path(sys.argv[index + 1])
        del sys.argv[index:index + 2]

    class Hotset(base.Smoke):
        def __init__(self):
            common.Qualification.__init__(self, 'hotset')
            self.profile = 'full'
            self.scratch = None
            self.root_copy = None

        def build_fixtures(self):
            """kmod_init (PID 1) and the probe, compiled on kvmhost; the fixtures ext4 image is made there too and brought back sparse."""
            directory = ROOT / 'build/core-qualification/fixture-runs' / f'hotset-slot{self.args.slot}-{os.getpid()}'
            directory.mkdir(parents=True, exist_ok=True)
            remote = f'/root/accbit/fixtures-{os.getpid()}'
            binaries = compile_remote(['kmod_init', 'hotset_probe'], remote)
            r = ssh(f'set -e; cd {remote}; mkdir -p root/fixtures; cp {" ".join(binaries)} root/fixtures/; rm -f fixtures.ext4; truncate -s 64m fixtures.ext4; '
                    f'mke2fs -q -t ext4 -F -d root fixtures.ext4; sha256sum root/fixtures/* fixtures.ext4 >&2; tar -cSf - fixtures.ext4; cd /; rm -rf {remote}', 300)
            if r.returncode:
                raise common.Failure('fixture image on kvmhost: ' + r.stderr.decode(errors='replace')[-2000:])
            subprocess.run(['tar', '-C', str(directory), '-xSf', '-'], input=r.stdout, check=True)
            self.fixture_run_dir = directory
            self.emit(dict(kind='fixture-provenance', step='fixtures-built', built_on=HOST, sums=r.stderr.decode(errors='replace').splitlines()[-3:], mutant=mutant or None))
            return (directory / 'fixtures.ext4').relative_to(ROOT)

        def run(self, step, command, limit=120, required=True, *, setup_transport=False):
            if mutant and step in ('build-k0-loader', 'build-native'):
                programs, original = MUTANTS[mutant]
                source = f'{common.GUEST}/kmod/lkl_loader/lkl_tables.c'
                edits = ' '.join('-e ' + shlex.quote(program) for program in programs)
                command = f'sed -i "" {edits} {source} && ! grep -qF {shlex.quote(original)} {source} && {command}'
            return super().run(step, command, limit, required, setup_transport=setup_transport)

        def boot_fixture_init(self):
            w = self.work
            self.run('hotset-data-image', f'rm -f {w}/data.img && truncate -s {DATA_MIB}m {w}/data.img', 120)
            boot = ['boot', '--ram-mib', str(self.args.ram_mib), '--cmdline', self.args.cmdline, '--mount-root', '--early-mounts', '--root-disk', '0', '--root-fstype', 'ext4',
                    '--mount', '1:ext4:/mnt', '--disk-ro', self.args.root_image, '--disk-rw', self.scratch, '--disk-rw', w + '/data.img',
                    '--init', self.args.init, '--init-arg', self.args.init]
            self.control('boot', *boot)
            self.booted = True
            rows = self.control('boot-state', 'state')
            self.check('core-running', any(row.get('operation') == 'state' and row.get('state') == 2 for row in rows), rows)
            deadline = time.monotonic() + 30
            while True:
                console = self.logs('pid1-ready-console')
                ready = [row for row in common.objects(console) if row.get('fixture') == 'kmod_init' and row.get('event') == 'ready']
                if ready:
                    self.check('linux-pid1-ready', ready[-1].get('ok') is True and ready[-1].get('linux_pid') == 1, ready[-1])
                    break
                if time.monotonic() >= deadline:
                    self.check('linux-pid1-ready', False, 'PID 1 readiness marker missing: ' + console[-4000:], blocked=True)
                time.sleep(0.2)

        def long_wait(self, step, pid, seconds):
            deadline = time.monotonic() + seconds
            while True:
                self.logs(step + '-console')
                rows = self.control(step, 'wait', '--nohang', str(pid))
                row = next((v for v in reversed(rows) if v.get('operation') == 'wait'), None)
                self.check(step + '-result', row is not None, rows, blocked=True)
                if row.get('pid') != 0:
                    self.logs(step + '-final-console')
                    return row
                if time.monotonic() >= deadline:
                    self.any_timeout = True
                    raise common.Failure(step + ': Linux WAIT deadline exceeded')
                time.sleep(2)

    def verdict(q):
        hot, cold, avail, passes = SHAPE
        state = {}

        def run_probe():
            mark = len(q.console_text)
            pid = q.spawn('hs-spawn', q.fixture_dir_linux + '/hotset_probe-linux', '/dev/vdc', str(hot), str(cold), str(avail), str(passes))
            row = q.long_wait('hs-wait', pid, 1800)
            rows = objects(q.console_text[mark:])
            result = next((r for r in reversed(rows) if r.get('event') == 'result'), None)
            state.update(row=row, rows=rows, result=result)
            q.emit(dict(kind='hotset-run', mutant=mutant or None, status=row.get('status'), rows=rows, result=result))
            q.check('hs-ran', row.get('status') == 0 and result is not None, dict(status=row.get('status'), rows=rows[-4:]))
            log = q.logs('hs-log')
            bad = [line for line in log.splitlines() if BAD_KERNEL.search(line)]
            q.check('hs-kernel-log-clean', not bad, bad[:12])
        q.gate('hs-run', run_probe)

        def judge():
            result = state.get('result')
            q.check('hs-have-result', result is not None, state.get('rows', [])[-4:])
            limit = result['hot_pages'] * MAX_MAJFLT_PCT / 100.0
            q.check('hs-hot-resident', result['hot_resident_min_pct'] >= MIN_RESIDENT,
                    dict(min_pct=result['hot_resident_min_pct'], need=MIN_RESIDENT, passes=[r.get('hot_resident_pct') for r in state['rows'] if r.get('event') == 'pass']))
            q.check('hs-hot-few-major-faults', result['hot_majflt'] <= limit, dict(hot_majflt=result['hot_majflt'], limit=limit))
            if stock_path is not None:
                ref = json.loads(stock_path.read_text())['result']
                q.emit(dict(kind='hotset-compare', port=result, stock=ref))
                q.check('hs-vs-stock-resident', result['hot_resident_min_pct'] >= ref['hot_resident_min_pct'] - STOCK_RESIDENT_MARGIN,
                        dict(port=result['hot_resident_min_pct'], stock=ref['hot_resident_min_pct']))
                q.check('hs-vs-stock-major-faults', result['hot_majflt'] <= STOCK_MAJFLT_FACTOR * ref['hot_majflt'] + STOCK_MAJFLT_SLACK,
                        dict(port=result['hot_majflt'], stock=ref['hot_majflt']))
        q.gate('hs-verdict', judge)

    q = Hotset()
    q.args_extra = dict(pagecache_cycles=0, k0_cycles=1)
    q.planned = ['k0-loader', 'hs-run', 'hs-verdict']
    return base.run_guarded(q, verdict)


if __name__ == '__main__':
    if sys.argv[1:2] == ['stock']:
        sys.exit(stock(sys.argv[2:]))
    sys.exit(port())
