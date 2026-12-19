#!/usr/bin/env python3
"""innerhostfs (the host's file tree) and binfmt_host (the host's programs) on a native FreeBSD tier with the REAL guest kernel (docs/HOST_FS.md).

The guest (Ubuntu, fixture PID 1) mounts a FreeBSD directory of the VM and uses it with its own tools; a FreeBSD program runs from it.  Needs a blob built from this tree
(any; `core/build/private.py --name N --core-test 1` works) whose guest kernel has CONFIG_INNERHOSTFS_FS / CONFIG_BINFMT_HOST (config/lkl-systemd.config).

  hf-prep        the share (/root/hostfs-share: a.txt, sub/b.txt, a symlink), a FreeBSD test program (stdout, stderr, exit status 7), the spawn helper tools/lklctl/hostexecd
  hf-info        lklctl host-fs / host-exec report the FreeBSD backend (present, writable, SPAWN family)
  hf-mount-ro    `mount -t innerhostfs none /mnt/host -o root=...` is read-only: ls, cat, find, cp OUT of it work; creating, writing, mkdir, rm, rename are refused (EROFS)
  hf-mount-rw    `-o write`: the same tools write: create, append, cp INTO it, mkdir, rename, rm, symlink, truncate; the FreeBSD side sees every change (and the reverse)
  hf-exec        a FreeBSD program run from the mounted tree: its output reaches the guest's stdout / stderr, its exit status is the guest process's; /bin/echo; a Linux ELF on
                 the same mount still runs as a Linux program; killing the stand-in kills the host program
  hf-loader      one loader family per boot: the controller's declaration of another family makes the next execve fail EBUSY

  python3 scripts/core-hostfs.py --slot N --tier 14 --blob build/<private>/lkl-core.bin --ram-mib 1536 --output artifacts/hostfs-<tier>.jsonl
"""
import importlib.util
import re
import shlex
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
spec = importlib.util.spec_from_file_location('core_smoke_base', ROOT / 'scripts/core-smoke.py')
base = importlib.util.module_from_spec(spec)
sys.modules['core_smoke_base'] = base
spec.loader.exec_module(base)
common = base.common

SHARE = '/root/hostfs-share'
BAD_KERNEL = re.compile(r'(?i)(Oops|BUG:|WARNING: CPU|Kernel panic|general protection|innerhostfs.*(fail|error)|binfmt_host.*(fail|error))')

HX_C = r'''
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
int main(int argc, char **argv)
{
	int i;
	printf("hx-out");
	for (i = 1; i < argc; i++)
		printf(" %s", argv[i]);
	printf("\n");
	fprintf(stderr, "hx-err\n");
	fflush(stdout);
	if (argc > 1 && argv[1][0] == 's')
		sleep(300);
	return 7;
}
'''


class HostFs(base.Smoke):
    def __init__(self):
        common.Qualification.__init__(self, 'hostfs')
        self.profile = 'full'
        self.scratch = None
        self.root_copy = None

    def sh(self, step, script, expected_status=0, limit=120):
        """A script run by the guest's /bin/sh; returns the console text it printed."""
        mark = len(self.console_text)
        pid = self.spawn(step, '/bin/sh', '-c', script)
        self.wait(step + '-wait', pid, expected_status=expected_status)
        return self.console_text[mark:]

    def vm(self, step, text, limit=120, required=True):
        return self.run(step, 'sh -c ' + shlex.quote(text), limit, required=required)


def hostfs(q):
    def prep():
        # the sealed bundle carries the controller sources of the blob's build: the working tree's lklctl / helper are newer when only they changed
        q.invoke('hf-resync-controller', 'sync', 'tools/lklctl', limit=300)
        q.vm('hf-rebuild-controller', 'cd /home/builder/lkl-kernel/tools/lklctl && chown -R builder . && su -m builder -c "make clean all" 2>&1 | tail -5', 300)
        q.vm('hf-prep-share', f'rm -rf {SHARE} && mkdir -p {SHARE}/sub {SHARE}/bin && echo alpha > {SHARE}/a.txt && echo beta > {SHARE}/sub/b.txt && '
             f'ln -s a.txt {SHARE}/link && head -c 200000 /dev/urandom > {SHARE}/big.bin && sha256 -q {SHARE}/big.bin > /root/big.sha')
        q.vm('hf-prep-program', f"cat > /root/hx.c <<'EOF'\n{HX_C}\nEOF\ncc -O1 -o {SHARE}/bin/hx /root/hx.c && file {SHARE}/bin/hx | grep -q FreeBSD")
        # FreeBSD's timeout(1) (the harness wraps every command in it) is a process reaper: it waits for every descendant, daemonized or not.  The helper must be started by sshd.
        q.vm('hf-prep-helper', 'make -C /home/builder/lkl-kernel/tools/lklctl hostexecd 2>&1 | tail -3; pkill hostexecd; rm -f /var/run/lkl-hostexecd.sock; '
             'mkdir -p /root/.ssh && chmod 700 /root/.ssh && { test -f /root/.ssh/hx_key || { ssh-keygen -q -t ed25519 -N "" -f /root/.ssh/hx_key && cat /root/.ssh/hx_key.pub >> /root/.ssh/authorized_keys; }; } && '
             'ssh -n -p 2200 -i /root/.ssh/hx_key -o IdentitiesOnly=yes -o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null -o BatchMode=yes 127.0.0.1 '
             '"daemon -f /home/builder/lkl-kernel/tools/lklctl/hostexecd -f -s /var/run/lkl-hostexecd.sock" && sleep 1 && test -S /var/run/lkl-hostexecd.sock && pgrep -l hostexecd', 120)
    q.gate('hf-prep', prep)

    def info():
        rows = q.control('hf-fs-info', 'host-fs', 'info')
        row = next((r for r in rows if r.get('operation') == 'host-fs-info'), {})
        q.check('hf-info-fs-present', row.get('present') == 1 and row.get('caps', 0) & 1 and row.get('backend') == 'freebsd', rows)
        rows = q.control('hf-exec-info', 'host-exec', 'info')
        row = next((r for r in rows if r.get('operation') == 'host-exec-info'), {})
        q.check('hf-info-exec-present', row.get('present') == 1 and row.get('family') == 1 and row.get('caps') == 3, rows)
    q.gate('hf-info', info)

    def mount_ro():
        out = q.sh('hf-ro-mount', f'mkdir -p /mnt/host && mount -t innerhostfs none /mnt/host -o root={SHARE} && grep innerhostfs /proc/mounts')
        q.check('hf-ro-mounted-ro', re.search(r'innerhostfs.*\bro\b', out) is not None, out)
        out = q.sh('hf-ro-read', 'ls -la /mnt/host; echo ---; cat /mnt/host/a.txt /mnt/host/sub/b.txt; echo ---; find /mnt/host | sort; echo ---; readlink /mnt/host/link; '
                   'cp /mnt/host/big.bin /tmp/big.copy && sha256sum /tmp/big.copy | cut -d" " -f1; echo ---; stat -c "%u %g %a %s" /mnt/host/a.txt')
        q.check('hf-ro-ls', all(n in out for n in ('a.txt', 'sub', 'link', 'big.bin', 'bin')), out)
        q.check('hf-ro-cat', 'alpha' in out and 'beta' in out, out)
        q.check('hf-ro-find', '/mnt/host/sub/b.txt' in out and '/mnt/host/bin/hx' in out, out)
        q.check('hf-ro-readlink', re.search(r'^a\.txt$', out, re.M) is not None, out)
        sha = q.run('hf-ro-big-sha', 'cat /root/big.sha').get('stdout', '').strip()
        q.check('hf-ro-cp-intact', sha and sha in out, dict(sha=sha, out=out[-400:]))
        q.check('hf-ro-owner-and-size', '0 0 ' in out and ' 6' in out, out)
        out = q.sh('hf-ro-refused', 'for c in "touch /mnt/host/new" "echo x > /mnt/host/a.txt" "mkdir /mnt/host/d" "rm /mnt/host/a.txt" "mv /mnt/host/a.txt /mnt/host/z" "ln -s q /mnt/host/s" '
                   '"truncate -s 0 /mnt/host/a.txt" "cp /tmp/big.copy /mnt/host/c"; do sh -c "$c" 2>&1 && echo "UNEXPECTED_OK: $c"; done; echo done')
        q.check('hf-ro-writes-refused', 'UNEXPECTED_OK' not in out and out.count('Read-only file system') >= 7, out)
        q.vm('hf-ro-host-untouched', f'test "$(cat {SHARE}/a.txt)" = alpha && test ! -e {SHARE}/new && test ! -e {SHARE}/c')
        q.sh('hf-ro-umount', 'umount /mnt/host')
    q.gate('hf-mount-ro', mount_ro)

    def mount_rw():
        out = q.sh('hf-rw-mount', f'mount -t innerhostfs none /mnt/host -o rw,write,root={SHARE} && grep innerhostfs /proc/mounts')
        q.check('hf-rw-mounted-rw', re.search(r'innerhostfs.*\brw\b', out) is not None, out)
        out = q.sh('hf-rw-write', 'cd /mnt/host && echo gamma > new.txt && echo more >> new.txt && cat new.txt && mkdir d && cp /tmp/big.copy d/big2 && '
                   'sha256sum d/big2 | cut -d" " -f1 && mv new.txt d/moved.txt && ln -s moved.txt d/ln && ls d && truncate -s 3 d/moved.txt && cat d/moved.txt | wc -c && '
                   'stat -c "%s" d/big2')
        q.check('hf-rw-created', 'gamma' in out and 'more' in out, out)
        q.check('hf-rw-ls', 'moved.txt' in out and 'big2' in out and 'ln' in out, out)
        q.check('hf-rw-truncated', re.search(r'^3$', out, re.M) is not None and '200000' in out, out)
        sha = q.run('hf-rw-big-sha', 'cat /root/big.sha').get('stdout', '').strip()
        q.check('hf-rw-cp-intact', sha and sha in out, dict(sha=sha))
        q.vm('hf-rw-host-sees', f'test "$(sha256 -q {SHARE}/d/big2)" = "$(cat /root/big.sha)" && test "$(cat {SHARE}/d/moved.txt)" = gam && test -L {SHARE}/d/ln && test ! -e {SHARE}/new.txt')
        # the other way: the host changes, the guest sees it at once (no stale cache)
        q.vm('hf-rw-host-writes', f'echo fromhost > {SHARE}/h.txt && echo changed > {SHARE}/a.txt && rm {SHARE}/link')
        out = q.sh('hf-rw-guest-sees', 'cat /mnt/host/h.txt /mnt/host/a.txt; ls /mnt/host | grep -c link || true')
        q.check('hf-rw-sees-host-changes', 'fromhost' in out and 'changed' in out and 'alpha' not in out, out)
        out = q.sh('hf-rw-remove', 'cd /mnt/host && rm d/ln d/moved.txt d/big2 && rmdir d && rm h.txt && ls')
        q.vm('hf-rw-host-removed', f'test ! -e {SHARE}/d && test ! -e {SHARE}/h.txt')
        out = q.sh('hf-rw-errors', 'cd /mnt/host; mkdir sub 2>&1; rmdir nonexistent 2>&1; cat nope 2>&1; rmdir sub 2>&1; true')
        q.check('hf-rw-errno', 'File exists' in out and 'No such file' in out and 'not empty' in out, out)
        q.sh('hf-rw-umount', 'umount /mnt/host')
        out = q.sh('hf-remount', f'mount -t innerhostfs none /mnt/host -o root={SHARE} && mount -o remount,rw /mnt/host && touch /mnt/host/rem && rm /mnt/host/rem && echo remount-ok; umount /mnt/host')
        q.check('hf-remount-rw', 'remount-ok' in out, out)
        out = q.sh('hf-confine', f'mount -t innerhostfs none /mnt/host -o root={SHARE}/sub; echo L1; ls -la /mnt/host; echo L2; ls -a /mnt/host 2>&1; echo L3; cat /mnt/host/b.txt; '
                   f'echo L4; stat -c "%n %F %s" /mnt/host /mnt/host/b.txt; echo L5; ls /mnt/host/.. | tr "\\n" " "; umount /mnt/host')
        q.check('hf-root-option', re.search(r'^b\.txt$', out, re.M) is not None and 'beta' in out and 'a.txt' not in out, out)
    q.gate('hf-mount-rw', mount_rw)

    def exec_():
        q.sh('hf-exec-mount', f'mkdir -p /mnt/hroot && mount -t innerhostfs none /mnt/hroot -o root=/')
        mark = len(q.console_text)
        out = q.sh('hf-exec-prog', f'/mnt/hroot{SHARE}/bin/hx one two 2>/tmp/hx.err; echo "rc=$?"; echo "err=$(cat /tmp/hx.err)"', expected_status=0)
        q.check('hf-exec-stdout-relayed', 'hx-out one two' in out, out)
        q.check('hf-exec-stderr-relayed', 'err=hx-err' in out, out)
        q.check('hf-exec-status', 'rc=7' in out, out)
        out = q.sh('hf-exec-echo', '/mnt/hroot/bin/echo hello from the host; echo rc=$?')
        q.check('hf-exec-echo', 'hello from the host' in out and 'rc=0' in out, out)
        out = q.sh('hf-exec-env', f'FOO=bar /mnt/hroot{SHARE}/bin/hx a "b c"; echo rc=$?')
        q.check('hf-exec-args', 'hx-out a b c' in out and 'rc=7' in out, out)
        out = q.sh('hf-exec-pipe', f'/mnt/hroot{SHARE}/bin/hx p 2>/dev/null | tr a-z A-Z; echo "pipestatus=${{PIPESTATUS:-x}}"')
        q.check('hf-exec-pipe', 'HX-OUT P' in out, out)
        # a Linux ELF that happens to live on the mounted tree is still a Linux program (copy one in and run it from there)
        q.vm('hf-exec-linux-copy', f'mkdir -p {SHARE}/lx')
        q.sh('hf-exec-linux-mount', f'mkdir -p /mnt/host && mount -t innerhostfs none /mnt/host -o write,root={SHARE}')
        out = q.sh('hf-exec-linux', 'cp /bin/true /mnt/host/lx/true && /mnt/host/lx/true; echo rc=$?; cp /bin/false /mnt/host/lx/false; /mnt/host/lx/false; echo rc=$?; rm -r /mnt/host/lx; umount /mnt/host')
        q.check('hf-exec-linux-still-linux', 'rc=0' in out and 'rc=1' in out, out)
        # killing the stand-in kills the host program
        out = q.sh('hf-exec-kill', f'/mnt/hroot{SHARE}/bin/hx sleep & p=$!; sleep 2; kill -9 $p; wait $p; echo "killed=$?"')
        q.check('hf-exec-kill-standin', 'killed=137' in out, out)
        gone = q.vm('hf-exec-kill-host', 'sleep 2; ! pgrep -f "hostfs-share/bin/hx sleep"', required=False)
        q.check('hf-exec-kill-propagates', gone.get('exit_status') == 0, gone)
        info = q.control('hf-exec-counters', 'host-exec', 'info')
        row = next((r for r in info if r.get('operation') == 'host-exec-info'), {})
        q.check('hf-exec-counted', row.get('starts', 0) >= 5 and row.get('active_family') == 1, row)
        log = q.logs('hf-exec-log')
        bad = [l for l in log.splitlines() if BAD_KERNEL.search(l)]
        q.check('hf-kernel-log-clean', not bad, bad[:10])
    q.gate('hf-exec', exec_)

    def loader():
        rows = q.control('hf-loader-other', 'host-exec', 'loader', '3', required=False)
        row = next((r for r in rows if r.get('operation') == 'host-exec-loader'), {})
        q.check('hf-loader-refused', row.get('errno') == 16, rows)
        out = q.sh('hf-loader-exec-same-family-ok', f'/mnt/hroot{SHARE}/bin/hx; echo rc=$?')
        q.check('hf-loader-same-family-still-runs', 'rc=7' in out, out)
        q.sh('hf-loader-umount', 'umount /mnt/hroot')
    q.gate('hf-loader', loader)


def main():
    q = HostFs()
    q.args_extra = dict(pagecache_cycles=0, k0_cycles=1)
    q.planned = ['k0-loader', 'hf-prep', 'hf-info', 'hf-mount-ro', 'hf-mount-rw', 'hf-exec', 'hf-loader']
    return base.run_guarded(q, hostfs)


if __name__ == '__main__':
    sys.exit(main())
