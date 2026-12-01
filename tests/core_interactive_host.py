#!/usr/bin/env python3
"""Host test of scripts/core-interactive.py: the guest boot script is valid sh, boots like K6 (same boot line) and never halts/probes/tears down; port default."""
import argparse, importlib.util, subprocess, sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
spec = importlib.util.spec_from_file_location('ci', ROOT / 'scripts/core-interactive.py')
ci = importlib.util.module_from_spec(spec)
spec.loader.exec_module(ci)
fails = 0


def check(c, what):
    global fails
    if not c:
        fails += 1
        print('FAIL', what)


opts = argparse.Namespace(slot=3, tier='14', host='kvmhost', blob=Path('build/core-x/lkl-core.bin'), seed_local=Path('build/k6-seed/cidata.img'),
                                                 memory_mib=1024, ssh_port=2332)
args = ci.make_args(opts)
check(args.exploratory_test_blob is False, 'TEST blobs are rejected by default')
test_args = ci.make_args(argparse.Namespace(**{**vars(opts), 'exploratory_test_blob': True}))
check(test_args.exploratory_test_blob is True, 'explicit TEST opt-in reaches the K6 bank argument')
_, test_steps = ci.k6.plan(type('B', (), dict(**vars(test_args), blob_sha256='ab' * 32))())
test_build = dict(test_steps)['build-native'][-1]
check('make LKL_CORE_TEST=1 ' in test_build, 'explicit TEST opt-in selects the native TEST loader')
names, _steps = ci.k6.plan(type('B', (), dict(**vars(args), blob_sha256='ab' * 32))())
prep = ci.prepare_script(args, names, 'ab' * 32)
script = ci.boot_script(args, names)
fol = ci.follower_command(args, names)
for name, text in (('prepare', prep), ('boot', script)):
    check(subprocess.run(['sh', '-n'], input=text, text=True, capture_output=True).returncode == 0, '%s script is valid sh' % name)
boot_line = ci.k6.boot_command(f'{ci.k6.native_root(args)}/tools/lklctl/lklctl', names['work'], names['seed_private'], 1024, 2223, None, '0.0.0.0')
check(boot_line in script, 'the boot line is exactly K6\'s boot_command')
for part in ('CANONICAL_MISMATCH', 'kldload', ' init || exit 2', 'sha256 -q /boot/modules/lkl-core.bin'):
    check(part in prep, 'prepare script has %s' % part)
check('BOOT_STATUS=$boot_status' in script and ' state' in script, 'boot script reports BOOT_STATUS and state')
for forbidden in (' halt', ' reset', 'kldunload', 'systemctl', 'trap '):
    check(forbidden not in prep + script, 'scripts must not contain %r (guest stays up)' % forbidden)
# `run` wraps the script in FreeBSD timeout(1), a reaper that waits for EVERY descendant: no background process may start inside a `run` script.
for name, text in (('prepare', prep), ('boot', script)):
    check('&' not in text.replace('&&', '').replace('>&1', '').replace('2>&1', ''), 'no background process in the %s run script' % name)
check(fol.startswith('nohup ') and fol.endswith('</dev/null >/dev/null 2>&1 &') and 'logs --follow' in fol, 'the log follower is a detached management command: %s' % fol[-60:])
check('--netdev' in script and 'tcp:2223:22' in script, 'network + sshd forward in the boot line')
check(ci.mgmt_port(3) == 2330 and ci.mgmt_port(3) + 2 == 2332, 'ports: management 2330, default guest ssh 2332 for slot 3')
# every `up` has its own run id (banked blob dir / work image / log): a second `up` in the same checkout never collides with, or deletes, the first
import tempfile, time
a1 = ci.make_args(opts); time.sleep(1.1); a2 = ci.make_args(opts)
check(a1.run_id != a2.run_id and a1.run_id.startswith('interactive-ubuntu-'), 'unique run id per up: %s %s' % (a1.run_id, a2.run_id))
check(ci.k6.banked_paths(a1.run_id) != ci.k6.banked_paths(a2.run_id), 'distinct bank directories')
check('rmtree' not in (ROOT / 'scripts/core-interactive.py').read_text(), 'the launcher never deletes an old bank directory')
opts.run_id = 'interactive-ubuntu-fixed'
check(ci.make_args(opts).run_id == 'interactive-ubuntu-fixed', 'an explicit run id is honoured')

# Behaviour: with the stub lklctl, the boot script (which backgrounds nothing) leaves no process behind and keeps BOOT_STATUS; its boot output goes to its own log.
import tempfile, textwrap, time as _time
with tempfile.TemporaryDirectory() as tmp:
    stub = Path(tmp) / 'lklctl'
    stub.write_text(textwrap.dedent("""#!/bin/sh
        case "$1" in
          boot) echo booting; echo diag >&2; exit 0;;
          state) echo '{"state":2}';;
        esac
        """))
    stub.chmod(0o755)
    body = script.replace(f'{ci.k6.native_root(args)}/tools/lklctl/lklctl', str(stub)).replace(names['log'], str(Path(tmp) / 'log'))
    body = '\n'.join(l for l in body.splitlines() if not l.startswith('cd '))
    proc = subprocess.run(['sh', '-c', body], capture_output=True, text=True, timeout=15)
    check(proc.returncode == 0 and 'BOOT_STATUS=0' in proc.stdout and '"state":2' in proc.stdout, 'stub boot: BOOT_STATUS=0 and state printed (%r)' % proc.stdout[-80:])
    check('booting' not in proc.stdout and 'booting' in (Path(tmp) / 'log.boot').read_text(), 'boot output goes to its own log, not the run channel')
src = (ROOT / 'scripts/core-interactive.py').read_text()
check(src.index('pkill -f "lklctl logs --follow"') < src.index('kldunload lkl_loader; echo UNLOAD'), 'down stops the log follower (it holds the ctl device) before kldunload')
# --disk-size: the size parser, the sparse extension of the PRIVATE copy in the prepare script (only when asked), and the online grow after boot
for text, want in (('12G', 12 << 30), ('8192M', 8 << 30), ('5120', 5 << 30), ('16g', 16 << 30)):
    check(ci.parse_size(text) == want, 'parse_size(%s) = %d' % (text, want))
for bad in ('4G', '3G', '17G', '0', 'abc', '', '12T', '-5G'):
    try:
        ci.parse_size(bad); ok = False
    except ValueError:
        ok = True
    check(ok, 'parse_size(%r) rejected' % bad)
check(prep.count('truncate') == 1 and f'truncate -s {8 << 30} {ci.k6.swap_image(names["work"])}' in prep,
      'only the private swap disk is truncated without --disk-size')
args_d = ci.make_args(argparse.Namespace(**{**vars(opts), 'disk_bytes': 12 << 30}))
names_d, _ = ci.k6.plan(type('B', (), dict(**vars(args_d), blob_sha256='ab' * 32))())
prep_d = ci.prepare_script(args_d, names_d, 'ab' * 32)
cp_at = prep_d.index('cp ' + ci.k6.CANONICAL); tr_at = prep_d.index('truncate -s %d' % (12 << 30))
check(cp_at < tr_at < prep_d.index('install -m 600') and names_d['work'] in prep_d[tr_at:tr_at + 200], 'prepare: the private copy is extended right after the copy, before install/BOOT')
check(subprocess.run(['sh', '-n'], input=prep_d, text=True, capture_output=True).returncode == 0, 'prepare script with --disk-size is valid sh')
check('resize2fs' in ci.GROW_COMMAND and 'findmnt' in ci.GROW_COMMAND and 'sudo' in ci.GROW_COMMAND, 'online grow command')
check(ci.guest_ssh_argv(opts, Path('k'), 'x')[:4] == ['ssh', '-J', 'kvmhost', '-p'], 'guest ssh argv')
src2 = (ROOT / 'scripts/core-interactive.py').read_text()
check('opts.disk_bytes = parse_size(opts.disk_size)' in src2 and 'grow_filesystem(opts, key)' in src2, 'cmd_up parses --disk-size and grows the fs after BOOT')
print('core_interactive_host: %d failures' % fails)
sys.exit(1 if fails else 0)
