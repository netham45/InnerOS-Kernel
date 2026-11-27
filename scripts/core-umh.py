#!/usr/bin/env python3
"""Usermode-helper zombie gate: a crashing client under the core runs core_pattern's pipe helper through call_usermodehelper (UMH_WAIT_EXEC / NO_WAIT): the helper is a child
of the core's umh launcher and, when it exits, must be reaped there.  Found by WaylandBridge's B10 hot-plug census: one `apport` zombie per crash, parent `lkl-umh`.

  core-umh.py --slot N --tier 14 --blob BLOB [--output F]       20 crashers; every helper ran (20 log lines); no zombie is left; the Linux user task count is back at baseline."""
import importlib.util
import sys
import time
from pathlib import Path

HERE = Path(__file__).resolve().parent


def load(name, filename):
    spec = importlib.util.spec_from_file_location(name, HERE / filename)
    module = importlib.util.module_from_spec(spec)
    sys.modules[name] = module
    spec.loader.exec_module(module)
    return module


wu = load('core_wayland_ubuntu_for_umh', 'core-wayland-ubuntu.py')
k5, cb = wu.k5, wu.cb
CYCLES = 20
HELPER = '#!/bin/sh\\ncat >/dev/null\\necho "$1" >> /tmp/umh-helper.log\\n'


def zombies(q, step):
    out = q.gssh(step, "ps -eo pid,ppid,stat,comm | awk '$3 ~ /^Z/ {print}'; echo n=$(ps -eo stat | grep -c '^Z')", 60)
    n = [line for line in out.splitlines() if line.startswith('n=')]
    return (int(n[-1][2:]) if n else -1), out


def umh_gate(q):
    q.wait_ssh()
    base, _ = zombies(q, 'zombies-baseline')
    q.gssh('helper-install', f"printf '{HELPER}' | sudo -n tee /usr/local/bin/umh-helper >/dev/null && sudo -n chmod 755 /usr/local/bin/umh-helper && rm -f /tmp/umh-helper.log; "
           "sudo -n sysctl -w kernel.core_pattern='|/usr/local/bin/umh-helper %p' && sudo -n sysctl -w fs.suid_dumpable=1", 60)
    out = q.gssh('crashers', f'ulimit -c unlimited; for i in $(seq 1 {CYCLES}); do sh -c "kill -SEGV \\$\\$"; sleep 0.3; done; sleep 3; wc -l < /tmp/umh-helper.log', 300, required=False)
    ran = int(out.split()[-1]) if out.split() and out.split()[-1].isdigit() else -1
    left, listing = zombies(q, 'zombies-after')
    q.check('umh-helpers-ran', ran == CYCLES, dict(ran=ran, expected=CYCLES, out=out[-300:]))
    q.check('umh-no-zombies', left == base, dict(before=base, after=left, listing=listing[-800:]))
    q.gssh('core-pattern-restore', "sudo -n sysctl -w kernel.core_pattern='core'", 60, required=False)


def main():
    gate_args = sys.argv[1:]
    slot = k5.slot_of(gate_args)

    def default(flag, value):
        if flag not in gate_args and not any(item.startswith(flag + '=') for item in gate_args):
            sys.argv.extend([flag, str(value)])
    default('--output', cb.ROOT / 'artifacts/core-umh.jsonl')
    default('--ram-mib', 1024)
    default('--cmdline', k5.KERNEL_CMDLINE)
    q = wu.UbuntuWayland('bridge')
    q.planned = ['umh-helpers-ran', 'umh-no-zombies']
    q.up_args = k5.up_args_for(slot)
    q.extra = dict(ssh_port=k5.ssh_port_for(slot), ready_timeout=int(wu.os.environ.get('K5_READY_TIMEOUT', 600)))
    return q.execute(umh_gate)


if __name__ == '__main__':
    sys.exit(main())
