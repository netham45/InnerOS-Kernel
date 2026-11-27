#!/usr/bin/env python3
"""Host test of tools/ps5-table-check.py: the native 11.4 template passes; every class of defect is caught."""
import copy
import json
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
TOOL = ROOT / 'tools' / 'ps5-table-check.py'
TEMPLATE = json.loads((ROOT / 'tools' / 'ps5-table-check.template-11.4.json').read_text())
checks = failures = 0


def run(table, *extra):
    with tempfile.NamedTemporaryFile('w', suffix='.json', delete=False) as f:
        json.dump(table, f)
        name = f.name
    p = subprocess.run([sys.executable, str(TOOL), name, '--json', *extra], capture_output=True, text=True)
    Path(name).unlink()
    try:
        return p.returncode, json.loads(p.stdout) if p.stdout.strip() else None
    except ValueError:
        return p.returncode, None


def check(cond, what):
    global checks, failures
    checks += 1
    if not cond:
        failures += 1
        print('FAIL', what)


def expect(table, what, where=None, rc=1, **kw):
    code, rep = run(table, *kw.get('extra', ()))
    ok = code == rc and rep is not None
    if where is not None:
        key = 'errors' if rc == 1 else 'warnings'
        ok = ok and any(where in e['where'] for e in rep[key])
    check(ok, '%s (rc=%s, want %s, where=%s)' % (what, code, rc, where))


def mutate(fn):
    t = copy.deepcopy(TEMPLATE)
    fn(t)
    return t


code, rep = run(TEMPLATE, '--target', 'native')
check(code == 0 and rep and rep['ok'] and not rep['errors'] and not rep['warnings'], 'native 11.4 template is clean')
check(rep and rep['required_fields'] > 200, 'checker saw the whole contract (%s fields)' % (rep and rep['required_fields']))

expect(mutate(lambda t: t['kimports'].pop('copyin')), 'missing required import', 'kimports.copyin')
expect(mutate(lambda t: t['kimports'].__setitem__('kern_wait6', '0x0')), 'zero import', 'kimports.kern_wait6')
expect(mutate(lambda t: t['kimports'].__setitem__('exit1', '0x1000')), 'import below the kernel range', 'kimports.exit1')
expect(mutate(lambda t: t['kimports'].__setitem__('hz', 'banana')), 'unparseable import', 'kimports.hz')
expect(mutate(lambda t: t.__setitem__('kimports_version', 2)), 'kimports version mismatch', 'kimports_version')
expect(mutate(lambda t: t.__setitem__('kabi_version', 7)), 'kabi version mismatch', 'kabi_version')
expect(mutate(lambda t: t['kabi'].pop('capabilities')), 'missing KABI capability', 'kabi.capabilities')
expect(mutate(lambda t: t['kabi'].__setitem__('capabilities', 2)), 'unknown KABI capability', 'kabi.capabilities')
expect(mutate(lambda t: t['kabi']['offsets'].__setitem__('thread.td_sa', 0xffffffff)),
       'embedded args path rejects absent td_sa', 'kabi.offsets.thread.td_sa')
def stack_local_ok(t):
    t['kabi']['capabilities'] = 1
    t['kabi']['offsets']['thread.td_sa'] = 0xffffffff
    t['kabi']['offsets']['fork_req.fr_flags2'] = 0xffffffff
expect(mutate(stack_local_ok), 'stack-local args path accepts both absent offsets', None, rc=0)
expect(mutate(lambda t: t['kabi']['offsets'].__setitem__('fork_req.fr_flags2', 0xffffffff)),
       'unused fork second flags offset may be absent', None, rc=0)
expect(mutate(lambda t: t['kabi']['offsets'].pop('proc.p_sysent')), 'missing required offset', 'proc.p_sysent')
expect(mutate(lambda t: t['kabi']['offsets'].__setitem__('proc.p_vmspace', 0xffffffff)), 'ABSENT required offset', 'proc.p_vmspace')
expect(mutate(lambda t: t['kabi']['offsets'].__setitem__('proc.p_vmspace', 0x203)), 'misaligned pointer offset', 'proc.p_vmspace')
expect(mutate(lambda t: t['kabi']['offsets'].__setitem__('sysentvec.sv_table', t['kabi']['sizes']['sysentvec'])), 'offset past sizeof', 'sysentvec.sv_table')
expect(mutate(lambda t: t['kabi']['offsets'].__setitem__('thread.td_state', 0x9000)), 'implausibly large offset', 'thread.td_state')
expect(mutate(lambda t: t['kabi']['sizes'].pop('trapframe')), 'missing size', 'trapframe')
expect(mutate(lambda t: t['kabi']['sizes'].__setitem__('mtx', 0)), 'zero size', 'sizes.mtx')
expect(mutate(lambda t: t['kabi']['consts'].pop('PCATCH')), 'missing const', 'PCATCH')
expect(mutate(lambda t: t['kabi']['consts'].__setitem__('PCB_FULL_IRET', 0)), 'zero const', 'PCB_FULL_IRET')
expect(mutate(lambda t: t['kabi']['consts'].__setitem__('LKL_KICK_SIG', 200)), 'bad kick signal', 'LKL_KICK_SIG')
# optional fields may be absent / ABSENT / 0 (UTICK_NS) / missing
def optional_ok(t):
    t['kabi']['offsets']['sysentvec.sv_onexit'] = 0xffffffff
    t['kabi']['offsets'].pop('sysentvec.sv_thread_detach')
    t['kabi']['offsets'].pop('thread.td_uticks')
    t['kabi']['consts']['UTICK_NS'] = 0
    t['kabi']['consts']['SRQ_HOLDTD'] = 0
    t['kimports'].pop('printf')
expect(mutate(optional_ok), 'optional fields may be absent', None, rc=0)
# warnings: stale entry, differing known constant, duplicate address, known PS5 values (only for target ps5)
expect(mutate(lambda t: t['kimports'].__setitem__('removed_function', '0xffffffff80001000')), 'stale import entry', 'removed_function', rc=0)
expect(mutate(lambda t: t['kabi']['consts'].__setitem__('T_PAGEFLT', 14)), 'differing known const', 'T_PAGEFLT', rc=0)
expect(mutate(lambda t: t['kimports'].__setitem__('wakeup_one', t['kimports']['wakeup'])), 'duplicate address', 'kimports', rc=0)
expect(mutate(lambda t: t['kabi']['offsets'].__setitem__('proc.p_vmspace', 0x208)), 'known PS5 value differs', 'proc.p_vmspace', rc=0, extra=('--target', 'ps5'))
expect(mutate(lambda t: t['kabi']['offsets'].__setitem__('proc.p_vmspace', 0x208)), 'known PS5 value check is PS5-only', None, rc=0, extra=('--target', 'native'))
# --strict turns warnings into failures
code, rep = run(mutate(lambda t: t['kabi']['consts'].__setitem__('T_PAGEFLT', 14)), '--strict')
check(code == 1 and rep and not rep['ok'], '--strict fails on warnings')
# loader-supplied objects may live outside the kernel range (warning only)
expect(mutate(lambda t: t['kimports'].__setitem__('page_block_alloc', '0x1000')), 'loader-supplied import outside kernel range', 'page_block_alloc', rc=0)
# a custom kernel range
t = mutate(lambda t: t.__setitem__('kernel_range', ['0xffffffff90000000', '0xffffffffa0000000']))
expect(t, 'custom kernel range rejects out-of-range imports', 'kimports.')
# unreadable input
with tempfile.NamedTemporaryFile('w', suffix='.json', delete=False) as f:
    f.write('not json')
check(subprocess.run([sys.executable, str(TOOL), f.name], capture_output=True).returncode == 2, 'garbage input is exit 2')
Path(f.name).unlink()
print('ps5_table_check_host: %d checks, %d failures' % (checks, failures))
sys.exit(1 if failures else 0)
