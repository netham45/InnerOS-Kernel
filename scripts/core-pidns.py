#!/usr/bin/env python3
"""CLONE_CHILD_SETTID inside a pid namespace, on a native FreeBSD tier with the REAL guest kernel.

A process in a pid namespace (flatpak, bwrap, Steam's runtime) that forks with clone(CLONE_CHILD_SETTID) must find ITS OWN-namespace tid in the child tid word, the number its gettid() returns.  The core
used to write the init-namespace pid (kernel/arch/lkl/kernel/external_process.inc, lkl_external_task_commit_cpu_held), glibc cached it as the thread's tid, and Chromium's zygote / Firefox's sandbox
launcher (raw clone children) then passed a tid their SIGSYS handlers refuse: sched_getparam(cached tid) -> "seccomp-bpf failure in syscall nr=0x8f" -> every browser child on Bazzite crashed.

  pn-prep     a 16 KiB test program (below, built here) is put on the guest
  pn-plain    outside any namespace: *child_tidptr == child gettid() == clone() result
  pn-pidns    under `unshare -pf`: *child_tidptr == child gettid() (a small number, 2), the parent's *parent_tidptr == clone() result == the child's gettid()

  python3 scripts/core-pidns.py --slot N --tier 14 --blob build/<private>/lkl-core.bin --ram-mib 1536 --output artifacts/pidns-<tier>.jsonl
"""
import base64
import importlib.util
import re
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
spec = importlib.util.spec_from_file_location('core_smoke_base', ROOT / 'scripts/core-smoke.py')
base = importlib.util.module_from_spec(spec)
sys.modules['core_smoke_base'] = base
spec.loader.exec_module(base)
common = base.common

CT_C = r'''
#define _GNU_SOURCE
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <unistd.h>
#include <sys/syscall.h>
#include <sys/wait.h>
static volatile pid_t ctid = -7, ptid = -7;
int main(void)
{
    long r = syscall(SYS_clone, SIGCHLD | CLONE_CHILD_SETTID | CLONE_PARENT_SETTID, 0, &ptid, &ctid, 0);
    if (r == 0) {
        printf("child: gettid=%ld getpid=%ld child_tidptr=%d\n", syscall(SYS_gettid), (long)getpid(), (int)ctid);
        fflush(stdout);
        _exit(0);
    }
    printf("parent: getpid=%ld clone=%ld parent_tidptr=%d\n", (long)getpid(), r, (int)ptid);
    fflush(stdout);
    waitpid(r, 0, 0);
    return 0;
}
'''
CHILD = re.compile(r'child: gettid=(\d+) getpid=(\d+) child_tidptr=(-?\d+)')
PARENT = re.compile(r'parent: getpid=(\d+) clone=(-?\d+) parent_tidptr=(-?\d+)')


def build_test():
    with tempfile.TemporaryDirectory() as tmp:
        src, out = Path(tmp) / 'ct.c', Path(tmp) / 'ct'
        src.write_text(CT_C)
        subprocess.run(['gcc', '-O1', '-s', '-o', str(out), str(src)], check=True)
        return out.read_bytes()


class PidNs(base.Smoke):
    def __init__(self):
        common.Qualification.__init__(self, 'pidns')
        self.profile = 'full'
        self.scratch = None
        self.root_copy = None

    def sh(self, step, script, expected_status=0, limit=120):
        """A script run by the guest's /bin/sh; returns the console text it printed."""
        mark = len(self.console_text)
        pid = self.spawn(step, '/bin/sh', '-c', script)
        self.wait(step + '-wait', pid, expected_status=expected_status)
        return self.console_text[mark:]


def pidns(q):
    def prep():
        text = base64.b64encode(build_test()).decode()
        q.sh('pn-clear', 'rm -f /tmp/pn-ct.b64 /tmp/pn-ct')
        for i in range(0, len(text), 800):
            q.sh('pn-put-%d' % (i // 800), "printf %%s '%s' >> /tmp/pn-ct.b64" % text[i:i + 800])
        out = q.sh('pn-decode', 'base64 -d /tmp/pn-ct.b64 > /tmp/pn-ct && chmod +x /tmp/pn-ct && echo pn-ready; command -v unshare')
        q.check('pn-ready', 'pn-ready' in out and 'unshare' in out, out)
    q.gate('pn-prep', prep)

    def plain():
        out = q.sh('pn-plain-run', '/tmp/pn-ct')
        child, parent = CHILD.search(out), PARENT.search(out)
        q.check('pn-plain-output', bool(child and parent), out)
        if child and parent:
            tid, ctid = int(child[1]), int(child[3])
            q.check('pn-plain-child-tidptr', ctid == tid, dict(gettid=tid, child_tidptr=ctid))
            q.check('pn-plain-parent-tidptr', int(parent[3]) == int(parent[2]) == tid, dict(clone=parent[2], parent_tidptr=parent[3], gettid=tid))
    q.gate('pn-plain', plain)

    def namespaced():
        out = q.sh('pn-pidns-run', 'unshare -pf --mount-proc /tmp/pn-ct')
        child, parent = CHILD.search(out), PARENT.search(out)
        q.check('pn-pidns-output', bool(child and parent), out)
        if child and parent:
            tid, ctid = int(child[1]), int(child[3])
            q.check('pn-pidns-child-is-namespaced', tid < 100, dict(gettid=tid))
            q.check('pn-pidns-child-tidptr', ctid == tid, dict(gettid=tid, child_tidptr=ctid))
            q.check('pn-pidns-parent-tidptr', int(parent[3]) == int(parent[2]) == tid, dict(clone=parent[2], parent_tidptr=parent[3], gettid=tid))
    q.gate('pn-pidns', namespaced)


def main():
    q = PidNs()
    q.args_extra = dict(pagecache_cycles=0, k0_cycles=1)
    q.planned = ['k0-loader', 'pn-prep', 'pn-plain', 'pn-pidns']
    return base.run_guarded(q, pidns)


if __name__ == '__main__':
    sys.exit(main())
