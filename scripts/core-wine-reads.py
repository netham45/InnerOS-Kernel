#!/usr/bin/env python3
"""A game's file reads under Proton's Wine on the stock Ubuntu guest: requests to wineserver, waits and time for each read of 256 KiB.

    core-wine-reads.py --slot N --tier 14 --smp 8 --ncpus 8 --blob BLOB [--output F]

Wine is Kron4ek/Wine-Builds' build of Valve's experimental_11.0 (sha256 pinned), started with WINEFSYNC=1 as Proton does.  fixtures/wineapps/wine_reads.c reads a file that is in memory, so what is
timed is a copy of 256 KiB and what Wine adds to it; its modes are the game's way (plain), a completion port with a second thread (port), with the same one (own), and with a second one that is told of the read and must find its completion there at once (told).  Each is run with nothing beside
it and beside one computing thread for each CPU, with the console's CPU sharing.  There a thread that waited for an answer goes ahead of the computing ones (rule 2, core/include/lkl_wake_first.h)
or waits its turn (rule 1, by turns, to compare with).  The waits are the reading thread's voluntary context switches; the requests are counted in a run of their own with WINEDEBUG=+server.
fixtures/pipe_ask.c does without Wine what matters of it: every answer goes to its question, a question asked after another was answered is served after it, and what a question costs.  Both are built with this machine's compilers.  Rows: kind 'wine-reads'.
"""
import base64
import importlib.util
import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile
import time

HERE = Path(__file__).resolve().parent
ROOT = HERE.parent
spec = importlib.util.spec_from_file_location('core_segemu_wine_for_reads', HERE / 'core-segemu-wine.py')
sw = importlib.util.module_from_spec(spec)
sys.modules[spec.name] = sw
spec.loader.exec_module(sw)
k5 = sw.k5

NAME = 'wine-proton-exp-11.0-amd64-wow64'
URL = f'https://github.com/Kron4ek/Wine-Builds/releases/download/proton-exp-11.0/{NAME}.tar.xz'
SHA = 'f72a4f83e7da043e79e56fc09fedd62b22cc41150e087fdb8814a7e272d26a4a'
BIN = f'/opt/{NAME}/bin'
ENV = 'WINEFSYNC=1 WINEPREFIX=$HOME/.wine-reads WINEDLLOVERRIDES=winex11.drv,winewayland.drv,mscoree,mshtml='
READS = int(os.environ.get('WINE_READS', '3000'))
MODES = ('plain', 'port', 'own', 'told')

RUN = r'''#!/bin/bash
# run.sh MODE READS BUSY: wine_reads.exe beside BUSY computing threads, with its threads' voluntary context switches between START and END
cd /tmp
for i in $(seq $3); do ( while :; do :; done ) & done
env WINEDEBUG=-all ''' + ENV + r''' ''' + BIN + r'''/wine wine_reads.exe 'Z:\tmp\reads.bin' $1 $2 > out.txt 2> err.txt & w=$!
count() { for t in /proc/$1/task/*; do echo "${t##*/} $(awk '/^voluntary/ { print $2 }' $t/status)"; done; }
wait_for() { for i in $(seq 6000); do grep -q $1 out.txt && return; kill -0 $w 2>/dev/null || return; sleep .02; done; }
wait_for START; sleep .5; p=$(pgrep -f '^[^ ]*wine_reads.exe' | head -1); count $p > before.txt
wait_for END; count $p > after.txt
wait $w; echo rc=$?
cat out.txt; tail -5 err.txt
awk 'NR == FNR { b[$1] = $2; next } { print "SLEPT", $1, $2 - b[$1] }' before.txt after.txt | sort -k3nr | head -3
echo MAIN $p
kill $(jobs -p) 2>/dev/null
exit 0
'''


class ReadsGate(sw.WineGate):
    def run(self, step, command, *args, **options):
        if step == 'load-module':          # the console's CPU sharing, as scripts/core-first-use.py: without it FreeBSD favours a thread that slept, and a wait costs next to nothing
            command = f'kenv kern.lkl_loader.console_sched=2 && sysctl kern.sched.preempt_thresh=223 kern.sched.slice=1 && ' + command
        return super().run(step, command, *args, **options)


def built():
    with tempfile.TemporaryDirectory() as tmp:
        exe, elf = Path(tmp) / 'wine_reads.exe', Path(tmp) / 'pipe_ask'
        subprocess.run(['x86_64-w64-mingw32-gcc', '-O2', '-Wall', '-o', exe, ROOT / 'fixtures/wineapps/wine_reads.c'], check=True)
        subprocess.run(['gcc', '-O2', '-Wall', '-static', '-pthread', '-o', elf, ROOT / 'fixtures/pipe_ask.c'], check=True)
        return {'wine_reads.exe': exe.read_bytes(), 'pipe_ask': elf.read_bytes(), 'run.sh': RUN.encode()}


def put(q, name, data):
    text = base64.b64encode(data).decode()
    for n, at in enumerate(range(0, len(text), 90000)):
        q.gssh(f'put-{name}-{n}', f"echo {text[at:at + 90000]} | base64 -d {'>' if n == 0 else '>>'} /tmp/{name}", 60)
    q.gssh(f'put-{name}-mode', f'chmod +x /tmp/{name}', 30)


def gate(q):
    files = built()
    q.wait_ssh()
    q.gssh('grow-root', 'sudo -n resize2fs /dev/vda 2>&1 | tail -2; df -BG / | tail -1', 300, required=False)
    for name, data in files.items():
        put(q, name, data)

    def protocol():
        for what in ('pairs', 'order 20000', 'time 5000 0', 'time 5000 16'):
            out = q.gssh('pipe-ask-' + what.replace(' ', '-'), f'/tmp/pipe_ask {what} 2>&1; echo rc=$?', 300, required=False)
            q.emit(dict(kind='pipe-ask', what=what, result=(sw.common.objects(out) or [None])[-1]))
            q.check('wine-reads-answers-' + what.replace(' ', '-'), 'rc=0' in out and '"ok":true' in out, out[-2000:])
    q.gate('wine-reads-answers', protocol)
    q.gssh('wine-fetch', f'cd /tmp && curl -fsSL --retry 5 -o w.tar.xz {URL} && test "$(sha256sum w.tar.xz | cut -c1-64)" = {SHA} && sudo tar -xf w.tar.xz -C /opt && rm w.tar.xz && {BIN}/wine --version', 1800)
    out = q.gssh('wineboot', f'env WINEDEBUG=-all {ENV} timeout 1200 {BIN}/wine wineboot --init > /tmp/wineboot.log 2>&1; echo rc=$?; tail -5 /tmp/wineboot.log; (env {ENV} setsid {BIN}/wineserver -p > /dev/null 2>&1 &)', 1300)
    q.check('wine-reads-prefix', 'rc=0' in out, out)
    q.gssh('data', "python3 -c \"import array; open('/tmp/reads.bin', 'wb').write(array.array('Q', range(0, 128 << 20, 8)).tobytes())\"; cat /tmp/reads.bin > /dev/null", 120)

    def reads(mode, busy, label, rule=2):
        q.run(f'rule-{label}', f'sysctl kern.lkl_loader.console_sched={rule}')
        out = q.gssh(f'reads-{label}', f'/tmp/run.sh {mode} {READS} {busy}', 900, required=False)
        row = re.search(r'WINE_READS mode=\w+ reads=(\d+) wrong=(\d+) mean_us=([\d.]+) p50_us=([\d.]+) p90_us=([\d.]+) p99_us=([\d.]+) whole_ms=([\d.]+)', out)
        main = re.search(r'^MAIN (\d+)', out, re.M)
        slept = dict(re.findall(r'^SLEPT (\d+) (\d+)', out, re.M))
        q.check(f'wine-reads-{label}-correct', 'rc=0' in out and row and row[2] == '0', out[-1500:])
        got = dict(zip(('mean_us', 'p50_us', 'p90_us', 'p99_us', 'whole_ms'), map(float, row.groups()[2:])), waits_per_read=round(int(slept.get(main[1], -1)) / READS, 3))
        q.emit(dict(kind='wine-reads', mode=mode, computing=busy, rule=rule, reads=READS, result=got))
        return got

    def requests():
        few = 200

        def counted(mode, count):
            name = f'/tmp/server-{mode}-{count}.txt'
            q.gssh(f'requests-{mode}-{count}', f'env {ENV} {BIN}/wineserver -k; cd /tmp; env WINEDEBUG=+server {ENV} timeout 600 {BIN}/wine wine_reads.exe "Z:\\\\tmp\\\\reads.bin" {mode} {count} > /dev/null 2> {name}; true', 700)
            out = q.gssh(f'requests-{mode}-{count}-count', f"grep -avF '() = ' {name} | grep -aoE '^[0-9a-f]+: [a-z_]+\\(' | sed 's/^[^ ]* //; s/(//' | sort | uniq -c", 60)
            return {name: int(n) for n, name in re.findall(r'(\d+) (\w+)', out)}
        for mode in MODES:
            none, some = counted(mode, 0), counted(mode, few)
            each = {name: round((n - none.get(name, 0)) / few, 2) for name, n in some.items() if n - none.get(name, 0) >= few // 10}
            q.emit(dict(kind='wine-reads-requests', mode=mode, reads=few, requests=each))
            q.check(f'wine-reads-{mode}-reported', each.get('add_fd_completion') == 1, each)

    def timed():
        cpus = int(q.gssh('cpus', 'nproc', 30).split()[-1])
        for mode in MODES:
            reads(mode, 0, f'{mode}-0')
        reads('told', cpus, f'told-{cpus}')
        for mode in ('plain', 'port', 'own'):
            mean = {1: 0, 2: 0}
            for n, rule in enumerate((1, 2, 2, 1)):
                mean[rule] += reads(mode, cpus, f'{mode}-{cpus}-{n}', rule)['mean_us'] / 2
            q.check(f'wine-reads-{mode}-faster', mean[2] < mean[1], mean)
    q.gate('wine-reads-timed', timed)
    q.gate('wine-reads-requests', requests)


def main():
    args = sys.argv[1:]
    slot = k5.slot_of(args)

    def default(flag, value):
        if flag not in args and not any(item.startswith(flag + '=') for item in args):
            sys.argv.extend([flag, str(value)])
    default('--output', ROOT / 'artifacts/core-wine-reads.jsonl')
    default('--ram-mib', 2048)
    default('--cmdline', k5.KERNEL_CMDLINE)
    q = ReadsGate('wine-reads')
    q.planned = ['wine-reads-answers', 'wine-reads-timed', 'wine-reads-requests']
    q.up_args = k5.up_args_for(slot)
    q.extra = dict(ssh_port=k5.ssh_port_for(slot), ready_timeout=int(os.environ.get('K5_READY_TIMEOUT', 900)))
    return q.execute(gate)


if __name__ == '__main__':
    sys.exit(main())
