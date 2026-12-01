#!/usr/bin/env python3
"""Authenticated Ubuntu PID-1 acceptance on the native in-kernel core.

The generic core ring-event judge, disposable authenticated image and unchanged
SSH/network/package probes are all required. Execution needs --execute and
--allow-pid1 after K2-K4 pass; the default only prints an unqualified plan.
"""
import argparse
import fcntl
import hashlib
import json
import os
from pathlib import Path
import re
import shlex
import subprocess
import sys
import tempfile
import threading
import time

ROOT = Path(__file__).resolve().parents[1]
HARNESS = ROOT / 'scripts/kvm-kmod.py'
GUEST = '/home/builder/lkl-kernel'
GUEST_IPV4 = '10.0.2.15'      # the seed's static eth0 address (scripts/ubuntu-image-seed.py network-config): reported as the local address of datagrams on wildcard sockets
sys.path.insert(0, str(ROOT / 'scripts'))
from pid1_evidence import IMAGE_SHA256, parse_status, source_fingerprint, native_trace_coverage
sys.path.insert(0, str(ROOT / 'scripts/kvm-kmod'))
from k6_probes import build_benchmark, default_key, host_forward, run_probes   # noqa: E402  (VmTiers' helpers)
from recovery_budget import RUN_RECOVERY_BUDGET_SECONDS, TIMEOUTS
CANONICAL = '/home/builder/lkl-inputs/rootfs.base.ext4'
INIT_PATH = '/sbin/init'
INIT_ENV = ['PATH=/usr/sbin:/usr/bin:/sbin:/bin', 'SYSTEMD_LOG_LEVEL=info', 'SYSTEMD_LOG_TARGET=kmsg']
NOCLOUD_ARGS = 'ds=nocloud;s=file:///var/lib/cloud/seed/nocloud/'

DEFAULT_INIT_TIMEOUT = 300
DEFAULT_RUN_BUDGET = 900
DEFAULT_STALL_TIMEOUT = 120
DEFAULT_STALL_MIN_SYSCALLS = 1000
PROBE_DRAIN_SECONDS = 30
CLEANUP_RESERVE_SECONDS = 300
# The default leaves 2 GiB for FreeBSD, its buffer cache, and native endpoints.
DEFAULT_MEMORY_MIB = 6144
SLOT_VM_RAM_MIB = 8192
SWAP_BYTES = 8 << 30
HOST_HEADROOM_MIB = 512
MIN_MEMORY_MIB = 64
MAX_MEMORY_MIB = SLOT_VM_RAM_MIB - HOST_HEADROOM_MIB



def management_ssh(slot, host='kvmhost', key=None):
    """Use management SSH directly while the long harness run owns its lock."""
    return ['ssh', '-T', '-i', str(key if key is not None else default_key()),
            '-o', 'BatchMode=yes', '-o', 'IdentitiesOnly=yes',
            '-o', 'StrictHostKeyChecking=no', '-o', 'UserKnownHostsFile=/dev/null',
            '-o', f'ConnectTimeout={TIMEOUTS["host_connect"]}',
            '-o', f'ProxyCommand=ssh -o BatchMode=yes -o ConnectTimeout={TIMEOUTS["host_connect"]} {shlex.quote(host)} -W %h:%p',
            '-p', str(2300 + slot * 10), 'root@127.0.0.1']


def kernel_cmdline(extra=''):
    parts = ['loglevel=7', NOCLOUD_ARGS] + ([extra] if extra else [])
    text = ' '.join(parts)
    if any(t.startswith('console=') for t in text.split()):
        raise ValueError('console= disables the only kernel console (lkl_console -> ring); refusing')
    return text


def swap_image(work_image):
    return work_image + '.swap'


def create_swap_image(work_image):
    """Create a private sparse raw backing file on the FreeBSD slot overlay."""
    return f'(umask 077; truncate -s {SWAP_BYTES} {shlex.quote(swap_image(work_image))})'


def boot_command(ctl, work_image, seed_image, memory_mib, ssh_port, vnc_port=None, bind='0.0.0.0', *, trace=False, lease_watchdog_ms=0, ncpus=None):
    """Boot PID 1 with private root and swap disks and a read-only NoCloud seed."""
    if not MIN_MEMORY_MIB <= memory_mib <= MAX_MEMORY_MIB:
        raise ValueError(f'memory must be {MIN_MEMORY_MIB}..{MAX_MEMORY_MIB} MiB (the {SLOT_VM_RAM_MIB} MiB slot VM minus {HOST_HEADROOM_MIB} MiB for FreeBSD)')
    args = [ctl, 'boot', '--ram-mib', str(memory_mib), '--cmdline', kernel_cmdline(os.environ.get('K6_EXTRA_CMDLINE', '')),
            '--disk-rw', work_image, '--disk-ro', seed_image,
            '--disk-rw', swap_image(work_image), '--disk-swap',
            '--mount-root', '--root-disk', '0', '--root-fstype', 'ext4',
            '--mount', '1:vfat:/var/lib/cloud/seed/nocloud:ro,nosuid,nodev,noexec,mkdir',
            '--init', INIT_PATH, '--init-arg', INIT_PATH]
    for entry in INIT_ENV:
        args += ['--init-env', entry]
    bind_arg = [] if bind == '0.0.0.0' else [':' + bind]
    args += ['--netdev', '--net-address', GUEST_IPV4, '--forward', f'tcp:{ssh_port}:22' + (bind_arg[0] if bind_arg else '')]
    if vnc_port:
        args += ['--forward', f'tcp:{vnc_port}:5900' + (bind_arg[0] if bind_arg else '')]
    if trace:
        args.append('--trace')
    if lease_watchdog_ms:
        args += ['--lease-watchdog-ms', str(lease_watchdog_ms)]
    args += shlex.split(os.environ.get('K6_BOOT_EXTRA', ''))      # exploratory runs only, e.g. K6_BOOT_EXTRA=--fastcall (opt-in raw syscall fast path)
    if ncpus is not None:
        args += ['--ncpus', str(ncpus)]
    return shlex.join(args)


def tunnel_command(slot, host='kvmhost', ports=(2223, 5901), key='vm/id_ed25519'):
    """Workstation tunnel to the guest's runtime listeners over the slot's existing SSH port (no extra kvmhost port)."""
    cmd = ['ssh', '-N', '-i', key, '-o', f'ProxyCommand=ssh {host} -W %h:%p', '-p', str(2300 + slot * 10)]
    for port in ports:
        cmd += ['-L', f'127.0.0.1:{port}:127.0.0.1:{port}']
    return cmd + ['root@127.0.0.1']


def native_root(args):
    """Where lklctl is built from in the guest: the live tree, or (--source-tree) the exact source copy a private build or archive was
    made from (its own core/include headers), so the controller always matches the blob.  The loader module (kmod/lkl_loader) comes from
    the same tree when it has one (an archive checkout) and from the live tree otherwise (private source copies do not carry kmod/)."""
    tree = getattr(args, 'source_tree', None)
    return f'{GUEST}/{tree}' if tree else GUEST


def kmod_root(args):
    """The tree the loader module is built from (see native_root)."""
    tree = getattr(args, 'source_tree', None)
    return f'{GUEST}/{tree}' if tree and (ROOT / tree / 'kmod/lkl_loader').is_dir() else GUEST


def guest_script(args, names, seed_source):
    """One /bin/sh script run as guest root: prepare, boot, wait for PID 1 to leave, HALT, drain, tear down, status lines.
    Cleanup is one trap: every exit path resets once (status kept), unloads only a loaded module, and removes the
    private images ONLY when the module is gone (a loaded core may still reference them)."""
    ctl = f'{native_root(args)}/tools/lklctl/lklctl'
    stall_timeout = getattr(args, 'stall_timeout', DEFAULT_STALL_TIMEOUT)
    stall_min = getattr(args, 'stall_min_syscalls', DEFAULT_STALL_MIN_SYSCALLS)
    w = names
    boot = boot_command(ctl, w['work'], w['seed'], args.memory_mib, args.runtime_port, args.vnc_port, args.bind,
                        trace=getattr(args, 'trace', False), lease_watchdog_ms=1500 if getattr(args, 'blob_test', False) else 0,
                        ncpus=getattr(args, 'ncpus', None))
    q = shlex.quote
    disposable_images = shlex.join([w['work'], w['seed'], swap_image(w['work'])])
    trace_start = ''
    if getattr(args, 'trace', False):
        trace_start = f"""trace={q(w['log'] + '.trace.jsonl')}
: > "$trace"; rm -f "$trace.stop" "$trace.done" "$trace.failure"
trace_loop() {{
  trap 'rm -f "$trace.batch"; touch "$trace.done"' EXIT
  cursor=1; active=0
  while :; do
    ending=0; [ ! -e "$trace.stop" ] || ending=1
    {ctl} trace --from "$cursor" > "$trace.batch" 2>> "$trace.errors"; rc=$?
    if [ "$rc" -ne 0 ]; then echo "$rc" > "$trace.failure"; return "$rc"; fi
    if [ "$active" -eq 1 ] || grep -q '"enabled":true' "$trace.batch"; then
      active=1
      cat "$trace.batch" >> "$trace" || return 1
      cursor=$(grep -o '"next_seq":[0-9]*' "$trace.batch" | cut -d: -f2)
      case "$cursor" in ''|*[!0-9]*) echo malformed-cursor > "$trace.failure"; return 1;; esac
    fi
    [ "$ending" -eq 0 ] || break
    sleep 0.001
  done
}}
trace_loop &
trace_follower=$!
echo "$trace_follower" > "$owner/trace_follower"
"""
    return f"""set -u
cd {GUEST}
owner={q(w['owner'])}
kldstat -q -m lkl_loader && {{ echo PID1_UNOWNED_MODULE; exit 2; }}
mkdir "$owner" || {{ echo PID1_OWNER_BUSY; exit 2; }}
printf '%s\n' {q(w['owner_token'])} > "$owner/token" || exit 2
status={q(w['status'])}; log={q(w['log'])}
: > "$status"; : > "$log"; rm -f "$status.stop"
runtime_status=2; loaded=0; follower=; trace_follower=; images_removed=false; reset_status=not-run; unload_status=not-run; halt_status=not-run
finish() {{
  trap - EXIT
  if [ -n "$trace_follower" ]; then
    touch "$log.trace.jsonl.stop"
    wait "$trace_follower"; trace_status=$?
    echo "TRACE_STATUS=$trace_status" >> "$status"
    [ "$trace_status" -eq 0 ] || runtime_status=1
  fi
  [ -n "$follower" ] && {{ sleep 3; kill $follower 2>/dev/null; wait $follower 2>/dev/null; }}
  if [ $loaded -eq 1 ]; then
    {ctl} reset; reset_status=$?
    kldunload lkl_loader; unload_status=$?
    [ $reset_status -eq 0 ] && [ $unload_status -eq 0 ] || runtime_status=1
    [ $unload_status -eq 0 ] && loaded=0
    if vmstat -m | awk '$1 == "lkl" && $2 != 0 {{bad=1}} END {{exit bad}}'; then :; else runtime_status=1; fi
  fi
  after=$(sha256 -q {CANONICAL}); echo "SOURCE_SHA256_AFTER=$after" >> "$status"
  if [ "${{before:-}}" = "$after" ]; then echo SOURCE_IMAGE_UNCHANGED=true >> "$status"; else echo SOURCE_IMAGE_UNCHANGED=false >> "$status"; runtime_status=1; fi
  if [ $loaded -eq 0 ] && rm -f {disposable_images}; then images_removed=true; fi
  for image in {disposable_images}; do [ ! -e "$image" ] || images_removed=false; done
  [ "$images_removed" = true ] || runtime_status=1
  echo "RESET_STATUS=$reset_status UNLOAD_STATUS=$unload_status HALT_STATUS=$halt_status" >> "$status"
  echo "DISPOSABLE_IMAGES_REMOVED=$images_removed" >> "$status"
  echo "RUNTIME_STATUS=$runtime_status" >> "$status"
  cat "$status"; cat "$log" 2>/dev/null
  exit $runtime_status
}}
trap finish EXIT
before=$(sha256 -q {CANONICAL}); echo "SOURCE_SHA256_BEFORE=$before" >> "$status"
echo "BOOT_COMMAND="{q(boot)} >> "$status"      # the exact lklctl boot line (flags included) of this run
echo "SOURCE_SHA256_EXPECTED={IMAGE_SHA256}" >> "$status"
[ "$before" = {IMAGE_SHA256} ] || exit 2
cp {q(seed_source)} {q(w['seed'])} || exit 2
cp {CANONICAL} {q(w['work'])} || exit 2
{create_swap_image(w['work'])} || exit 2
install -m 600 {q(w['blob'])} /boot/modules/lkl-core.bin || exit 2
[ "$(sha256 -q /boot/modules/lkl-core.bin)" = {q(w['blob_sha256'])} ] || exit 2     # the banked, verified blob
kldload {kmod_root(args)}/kmod/lkl_loader/lkl_loader.ko || exit 2
loaded=1
{ctl} init || exit 2
{ctl} logs --follow --output "$log" >/dev/null 2>&1 &
follower=$!
echo "$follower" > "$owner/follower"
{trace_start}
{boot}; boot_status=$?
runtime_status=$boot_status
if [ $boot_status -eq 0 ]; then
  t_boot=$(date +%s)
  deadline=$(( t_boot + {args.init_timeout} ))
  runtime_status=124
  last_sc=0; flat=0; stalled=0
  : > "$status.samples"
  while [ $(date +%s) -lt $deadline ]; do
    snap=$({ctl} snapshot core 2>/dev/null)
    state=$({ctl} state 2>/dev/null)
    echo "PROGRESS t=$(( $(date +%s) - t_boot )) $(echo "$state" | cut -c1-70) $(echo "$snap" | grep -o '"vec_syscalls":[0-9]*\\|"proc_forks":[0-9]*\\|"proc_execs":[0-9]*\\|"proc_live":[0-9]*\\|"vec_page_faults":[0-9]*' | tr '\\n' ' ')" >> "$status"
    sc=$(echo "$snap" | grep -o '"vec_syscalls":[0-9]*' | cut -d: -f2); sc=${{sc:-0}}
    if [ $(( sc - last_sc )) -lt 300 ]; then flat=$(( flat + 1 )); else flat=0; fi; last_sc=$sc    # a stalled boot: <150 syscalls per second for 20 s
    # STALL (abort): the guest made fewer than {stall_min} syscalls in the last {stall_timeout} s (sliding window over the samples)
    now=$(date +%s); echo "$now $sc" >> "$status.samples"
    if awk -v now=$now -v w={stall_timeout} -v min={stall_min} -v sc=$sc '$1 <= now - w {{t=$1; c=$2}} END {{exit !(t != "" && sc - c < min)}}' "$status.samples"; then
      stalled=1; runtime_status=1; echo "STALL_ABORT window={stall_timeout}s min_syscalls={stall_min} t=$(( now - t_boot ))" >> "$status"; break
    fi
    case "$state" in *'"state":5'*) runtime_status=1; break;; esac        # DEAD: PID 1 crashed or the core died
    [ -e "$status.stop" ] && {{ runtime_status=0; break; }}                # the driver's probes are done (pass or fail): stop now
    case "$snap" in *'"proc_pid1_exits":0'*|*'"proc_pid1_exits":0,'*) ;; *'"proc_pid1_exits":'*) runtime_status=0; break;; esac
    sleep 2
  done
fi
# Orderly stop: shutting down is PID 1's job.  If PID 1 is still alive, ask it from inside the guest (systemctl poweroff, a
# normal client of systemd) and wait for the PID 1 exit callback; the core HALT then stops a drained, Linux-halted core
# (core_halt linux_halted=1).  Only when that does not happen is the HALT forced (sync, unmount, drain; linux_halted=0).
pid1_exited() {{ {ctl} snapshot core 2>/dev/null | grep -q '"proc_pid1_exits":[1-9]'; }}
state_now=$({ctl} state 2>/dev/null)
orderly=not-needed
# STALL evidence first: nothing below may run before this block.  census/tasks take the CPU lease, and ONE lease get/put cycle by a ctl thread runs the
# scheduler pass: it can wake an idle Linux CPU that was stranded with a runnable task or a pending softirq and so destroy the evidence (k6-11-r2: PID 1
# asleep on a page-in for 121 s, running again as soon as the abort capture took the lease).  Lock-free reads only here: the lease peek (owner, irqs_pending,
# softirq mask, current task), the core counters and the FreeBSD thread stacks of the lkl-irq / lkl-task threads.
if [ "${{stalled:-0}}" -eq 1 ] || [ "${{flat:-0}}" -ge 10 ]; then
  {ctl} snapshot lease 2>/dev/null | head -c 100000 | sed 's/^/PRE_LEASE /' >> "$status"
  {ctl} snapshot core 2>/dev/null | head -c 100000 | sed 's/^/PRE_CORE /' >> "$status"
  procstat -kka 2>/dev/null | cut -c1-200 | grep -a -i -E 'lkl|PID ' | head -c 200000 | sed 's/^/PRE_PROCSTAT /' >> "$status"
fi
# typed kernel snapshots of the running system (lease accounting, external-user profiles, task census), before poweroff changes it
for k in cpu ext-user census; do {ctl} snapshot $k 2>/dev/null | head -c 600000 | sed "s/^/SNAP_$k /" >> "$status"; done
{ctl} snapshot core 2>/dev/null | head -c 100000 | sed "s/^/SNAP_core /" >> "$status"    # vec_*, fast_* (raw syscall fast path counters), ram_alloc_*
{ctl} snapshot tasks 2>/dev/null | head -c 200000 | sed 's/^/SNAP_tasks /' >> "$status"
if ! pid1_exited && {{ [ "${{stalled:-0}}" -eq 1 ] || [ "${{flat:-0}}" -ge 10 ]; }}; then            # stalled: what is every process doing (before poweroff changes it)
  echo "DIAG_STALL flat=$flat stalled=${{stalled:-0}}" >> "$status"
  {ctl} snapshot tasks 2>/dev/null | head -c 200000 | sed 's/^/DIAG_TASKS /' >> "$status"
  {ctl} snapshot census 2>/dev/null | head -c 2000000 | sed 's/^/DIAG_CENSUS /' >> "$status"    # the FULL census (no character cut): per task syscall, state, blocked ms, 12 sleep PCs, projection_lock owner/waiters
  {ctl} snapshot lease 2>/dev/null | head -c 100000 | sed 's/^/DIAG_LEASE /' >> "$status"
  timeout 40 {ctl} spawn --console /usr/bin/sh -c 'for d in /proc/[0-9]*; do echo "DIAG_PROC ${{d#/proc/}} $(cat $d/comm 2>&1) | $(cat $d/syscall 2>&1) | $(cat $d/wchan 2>&1)"; done' >> "$status.diagspawn" 2>&1
  sleep 3; {ctl} console read-out 2>/dev/null | cut -c1-30000 | grep -a DIAG_PROC >> "$status"
  # FreeBSD side: where every kernel thread (LKL kthreads, endpoint threads) is blocked, and the lease/irq counters of the core
  procstat -kka 2>/dev/null | cut -c1-200 | head -c 400000 | sed 's/^/DIAG_PROCSTAT /' >> "$status"
  {ctl} snapshot core 2>/dev/null | head -c 100000 | sed 's/^/DIAG_CORE /' >> "$status"
  tail -c 30000 "$log" 2>/dev/null | sed 's/^/DIAG_RING /' >> "$status"                  # the end of the kernel ring (log follower)
fi
if ! pid1_exited; then
  case "$state_now" in *'"state":5'*) orderly=core-dead;; *)
    if [ "${{stalled:-0}}" -eq 1 ]; then orderly=stalled-no-poweroff; else
    {ctl} spawn /usr/bin/systemctl poweroff >> "$status.poweroff" 2>&1; orderly=requested
    t_po0=$(date +%s); t_po=$(( t_po0 + {args.poweroff_wait} )); n_po=0
    while [ $(date +%s) -lt $t_po ]; do
      pid1_exited && {{ orderly=pid1-exited; break; }}
      n_po=$(( n_po + 1 ))
      [ $(( n_po % 5 )) -eq 0 ] && echo "PO t=$(( $(date +%s) - t_po0 )) $({ctl} snapshot tasks 2>/dev/null | grep -o '"comm":"[^"]*"' | cut -d'"' -f4 | tr '\n' ' ')" >> "$status"
      sleep 2
    done; fi;;
  esac
fi
echo "ORDERLY_POWEROFF=$orderly" >> "$status"
{ctl} snapshot tasks 2>/dev/null | cut -c1-6000 > "$status.tasks"
{ctl} console read-out 2>/dev/null | cut -c1-200000 > "$status.console"; {ctl} console read-err 2>/dev/null | cut -c1-200000 >> "$status.console"
state_final=$({ctl} state 2>/dev/null)
echo "STATE_BEFORE_HALT $state_final" >> "$status"           # the core's state just before HALT: a late DEAD (after the probes, during poweroff) is visible
case "$state_final" in *'"state":5'*)
  runtime_status=1; echo "DEAD_BEFORE_HALT=1" >> "$status"
  sleep 2; tail -c 300000 "$log" 2>/dev/null | sed 's/^/DEAD_RING /' >> "$status"          # the ring as the follower captured it (the fatal/fault note), before teardown; never a second LOG_READ (it would steal the follower's bytes)
  for k in core tasks lease; do {ctl} snapshot $k 2>/dev/null | head -c 200000 | sed "s/^/DEAD_SNAP_$k /" >> "$status"; done
  procstat -kka 2>/dev/null | cut -c1-200 | head -c 400000 | sed 's/^/DEAD_PROCSTAT /' >> "$status";;
esac
{ctl} halt; halt_status=$?
[ $halt_status -eq 0 ] || runtime_status=1
exit $runtime_status
"""


def names_for(run_id, blob, seed):
    """Guest paths: synced inputs keep their repository-relative paths; private images live under build/."""
    base = f'{GUEST}/build/{run_id}'
    return dict(work=base + '.ext4', seed=f'{GUEST}/{seed}', status=base + '-status.txt', log=base + '-ring.log',
                blob=f'{GUEST}/{blob}', bundle=f'{GUEST}/{blob.rsplit("/", 1)[0]}/bundle')


def banked_paths(run_id):
    """Repo-relative private copy of the verified blob + bundle that is synced (the mutable build/ paths can change mid-run)."""
    base = f'build/core-k6-{run_id}'
    return f'{base}/lkl-core.bin', f'{base}/bundle'


def bank(args):
    """Copy blob + bundle to the private run directory, verify THE COPY; record its test flag and return sha."""
    import shutil
    src = args.blob if args.blob.is_absolute() else ROOT / args.blob
    blob_rel, bundle_rel = banked_paths(args.run_id)
    dst = ROOT / blob_rel
    dst.parent.mkdir(parents=True, exist_ok=False)
    shutil.copy2(src, dst)
    shutil.copytree(src.parent / 'bundle', ROOT / bundle_rel)
    digest = verify_bundle(dst, getattr(args, 'exploratory_test_blob', False))
    with dst.open('rb') as stream:
        stream.seek(16)
        args.blob_test = bool(int.from_bytes(stream.read(4), 'little') & 1)
    return digest


def cleanup_script(names, ctl_path=None):
    """Independent post-run cleanup (the harness may SIGKILL the run script, bypassing its EXIT trap): reset and unload the module
    FIRST, then delete the private images only if it is gone; report controller leaks."""
    ctl = ctl_path or f'{GUEST}/tools/lklctl/lklctl'
    q = shlex.quote
    return f"""set -u
owner={q(names['owner'])}
if [ -d "$owner" ]; then
  [ "$(cat "$owner/token" 2>/dev/null)" = {q(names['owner_token'])} ] || {{ echo CLEANUP_OWNER_MISMATCH; exit 2; }}
else
  # No run acquired ownership: never reset someone else's loaded instance.
  kldstat -q -m lkl_loader && {{ echo CLEANUP_UNOWNED_MODULE; exit 2; }}
  echo CLEANUP_NOT_STARTED
  exit 0
fi
if [ -s "$owner/follower" ]; then
  follower=$(cat "$owner/follower")
  case "$(ps -p "$follower" -o command= 2>/dev/null)" in
    "{ctl} logs --follow --output {names['log']}") kill "$follower" 2>/dev/null || true;;
  esac
fi
if [ -s "$owner/trace_follower" ]; then
  touch {q(names['log'] + '.trace.jsonl.stop')}
  timeout 90 sh -c 'while [ ! -e "$1" ]; do sleep 0.1; done' sh {q(names['log'] + '.trace.jsonl.done')} || exit 1
fi
loaded=0; kldstat -q -m lkl_loader && loaded=1
if [ $loaded -eq 1 ]; then {ctl} halt >/dev/null 2>&1; {ctl} reset >/dev/null 2>&1; kldunload lkl_loader; fi
kldstat -q -m lkl_loader && module=loaded || module=unloaded
if [ $module = unloaded ]; then rm -f {q(names['work'])} {q(names['seed_private'])} {q(swap_image(names['work']))}; fi
left=$(pgrep -x 'lkl.*' | wc -l | tr -d ' ')
images=0
for image in {q(names['work'])} {q(names['seed_private'])} {q(swap_image(names['work']))}; do [ ! -e "$image" ] || images=$((images + 1)); done
echo "CLEANUP module=$module runtime_processes=$left images_left=$images"
[ $module = unloaded ] && [ "$left" = 0 ] && [ "$images" = 0 ] || exit 1
rm -f "$owner/follower" "$owner/trace_follower" "$owner/token"
rmdir "$owner"
"""


def run_pid1_guest_timeout(args):
    """The run-pid1 guest command's own deadline: boot wait + orderly-poweroff wait + the script's HALT/teardown tail."""
    return args.init_timeout + args.poweroff_wait + 180


def outer_timeout(guest_timeout):
    """Leave the harness its full recovery budget and transport margin."""
    return int(guest_timeout) + RUN_RECOVERY_BUDGET_SECONDS + 60


def step_outer_timeout(argv_):
    """outer_timeout() of a plan step: its `--timeout N` (the guest/harness limit), or 600 for steps without one."""
    if '--timeout' in argv_:
        return outer_timeout(int(argv_[argv_.index('--timeout') + 1]))
    return outer_timeout(600)


def worst_case_run_seconds(args):
    """Upper bound of one complete K6 run, recovery included: the run budget is a HARD cap (execute() clamps every step to it and
    reserves CLEANUP_RESERVE_SECONDS for post-cleanup), so a controller reserves exactly --run-budget per run."""
    return getattr(args, 'run_budget', DEFAULT_RUN_BUDGET)


def plan(args):
    """The ordered, executable plan: (name, harness argv).  Pure: no side effects.  The banked blob and its bundle are synced
    (core/include is NOT: the bundle is the ABI the blob was built with); the native side is built from the bundle."""
    blob, bundle = banked_paths(args.run_id)
    names = names_for(args.run_id, blob, 'unused')
    seed_src = f'{GUEST}/{args.seed_local}' if args.seed_local else args.seed_guest
    names['seed_private'] = f'{GUEST}/build/{args.run_id}-cidata.img'
    names['seed'] = names['seed_private']
    names['stop'] = names['status'] + '.stop'
    names['blob_sha256'] = getattr(args, 'blob_sha256', '') or 'UNBANKED'
    names['owner'] = f'{GUEST}/build/core-k6-owner'
    names['owner_token'] = args.run_id
    nroot = native_root(args)
    install_abi = f'mkdir -p {shlex.quote(nroot)} && cp -R {shlex.quote(names["bundle"])}/. {shlex.quote(nroot)}/'
    if kmod_root(args) != nroot:
        install_abi += f' && cp -R {shlex.quote(names["bundle"])}/. {shlex.quote(kmod_root(args))}/'
    build = f'cd {kmod_root(args)}/kmod/lkl_loader && make clean && make {"LKL_CORE_TEST=1 " if getattr(args, "blob_test", getattr(args, "exploratory_test_blob", False)) else ""}&& make -C {nroot}/tools/lklctl clean all'
    run_script = guest_script(args, names, seed_src)
    tree = getattr(args, 'source_tree', None)
    kmod_src = f'{tree}/kmod/lkl_loader' if tree and (ROOT / tree / 'kmod/lkl_loader').is_dir() else 'kmod/lkl_loader'
    sync = ['sync', kmod_src, *([f'{tree}/tools/lklctl']
                                         if tree else ['tools/lklctl']), blob, bundle] + ([str(args.seed_local)] if args.seed_local else [])
    forward = ['--forward', host_forward(args.slot, args.runtime_port)] if getattr(args, 'probes', False) else []
    up = ['up', '--tier', args.tier, '--timeout', '300', '--mem-mib', str(SLOT_VM_RAM_MIB), *forward]
    if getattr(args, 'smp', None) is not None:
        up += ['--smp', str(args.smp)]
    steps = [('up', up),
             ('stage-inputs', ['stage-inputs', '--timeout', '600']),      # the authenticated image + seed (a reset slot has none)
             ('sync', sync),
             ('install-frozen-abi', ['run', '--setup-transport', '--timeout', '120', '--', install_abi]),
             ('build-native', ['run', '--setup-transport', '--timeout', '600', '--', build]),
             ('run-pid1', ['run', '--timeout', str(run_pid1_guest_timeout(args)), '--', run_script]),
             ('post-cleanup', ['run', '--timeout', '120', '--', cleanup_script(names, f'{nroot}/tools/lklctl/lklctl')])]
    return names, steps


def ok(value, allowed=(0,)):
    return type(value) is int and value in allowed


def judge(text_path):
    """Judge generic core events, not events invented by a userspace backend."""
    path = Path(text_path)
    fields = parse_status(path)
    ev = dict(mounts=[], sync=None, net_stats=None, halt=None, lease_trips=[])
    for raw in path.read_text(errors='replace').splitlines() if path.exists() else []:
        if not raw.startswith('{'):
            continue
        try:
            rec = json.loads(raw)
        except json.JSONDecodeError:
            continue
        kind = rec.get('event')
        if kind == 'core_lease_trip':
            ev['lease_trips'].append(rec)
        if kind == 'core_mount_cleanup':
            ev['mounts'].append(rec)
        elif kind in ('core_sync', 'core_net_stats', 'core_halt'):
            ev[kind[5:]] = rec
    net = ev['net_stats'] or {}
    fields_ok = ('created', 'accepted', 'closed', 'sent_bytes', 'received_bytes', 'readiness_wakeups')
    out = dict(
        source_integrity=fields.get('SOURCE_SHA256_BEFORE') == IMAGE_SHA256 and fields.get('SOURCE_SHA256_AFTER') == IMAGE_SHA256
        and fields.get('SOURCE_IMAGE_UNCHANGED') == 'true',
        runtime_status_zero=fields.get('RUNTIME_STATUS') == '0',
        control_cleanup=all(fields.get(name) == '0' for name in ('RESET_STATUS', 'UNLOAD_STATUS', 'HALT_STATUS')),
        disposable_images_removed=fields.get('DISPOSABLE_IMAGES_REMOVED') == 'true',
        mounts_released={'/', '/var/lib/cloud/seed/nocloud'} <= {m.get('target') for m in ev['mounts']}
        and all(ok(m.get('result'), (0, -2, -22)) for m in ev['mounts'])
        and ok((ev['sync'] or {}).get('result')),
        mounts_clean_first_try=all(ok(m.get('initial_result'), (0, -2, -22, -16)) for m in ev['mounts']),
        halted=ok((ev['halt'] or {}).get('result')) and ok((ev['halt'] or {}).get('teardown')),
        orderly_stop=fields.get('ORDERLY_POWEROFF') in ('pid1-exited', 'not-needed') and (ev['halt'] or {}).get('linux_halted') == 1,
        # net_saved is captured before fini; core_halt.teardown proves release.
        network_clean=all(type(net.get(f)) is int and net[f] >= 0 for f in fields_ok),
        evidence=ev, status_fields=fields)
    out['lease_watchdog_clean'] = not ev['lease_trips']
    out['passed'] = all(out[k] for k in ('source_integrity', 'runtime_status_zero', 'disposable_images_removed',
                                         'control_cleanup', 'mounts_released', 'halted', 'orderly_stop', 'network_clean',
                                         'lease_watchdog_clean'))
    return out


def text_of(value):
    if value is None:
        return ''
    return value.decode(errors='replace') if isinstance(value, bytes) else value


def verify_bundle(blob, allow_test=False):
    """The blob must be a production (LKL_CORE_TEST=0) blob with its matching frozen ABI bundle beside it."""
    import hashlib
    data = blob.read_bytes()
    if len(data) < 24 or int.from_bytes(data[:8], 'little') != 0x0045524F434C4B4C:
        raise ValueError('invalid blob magic')
    if int.from_bytes(data[16:20], 'little') & 1 and not allow_test:
        raise ValueError('K6 requires a production blob (LKL_CORE_TEST=0), this is a test blob (--exploratory-test-blob)')
    digest = hashlib.sha256(data).hexdigest()
    bundle = blob.parent / 'bundle'
    manifest = json.loads((bundle / 'manifest.json').read_text())
    if manifest['blob_sha256'] != digest:
        raise ValueError('bundle belongs to a different blob')
    for name, expected in manifest['files'].items():
        path = bundle / name
        if not path.resolve().is_relative_to(bundle.resolve()):
            raise ValueError('bundle contains an invalid path')
        if hashlib.sha256(path.read_bytes()).hexdigest() != expected:
            raise ValueError(f'bundle header hash mismatch: {name}')
    return digest


def external_probes(args, emit):
    """The acceptance probes of the legacy runtime, run from the workstation against the guest's forwarded sshd while PID 1 is
    alive: network/package, getppid benchmark, two-hop SSH, systemd, interactive TTY; the last one asks for the orderly poweroff."""
    directory = ROOT / 'artifacts' / args.run_id / 'external-probes'
    benchmark = build_benchmark(directory / 'benchmark')
    emit(dict(kind='benchmark-build', run_id=args.run_id, **benchmark))
    if not benchmark['passed']:
        return dict(passed=False, records=[], benchmark=benchmark)
    return run_probes(host=args.host, slot=args.slot, port=2300 + args.slot * 10 + 2,
                      key=default_key(), directory=directory, benchmark=benchmark,
                      ctl_path=f'{native_root(args)}/tools/lklctl/lklctl',
                      emit=lambda row: emit(dict(kind='probe', run_id=args.run_id, **row)))


def wait_ssh_banner(args, alive, timeout):
    """Poll the slot's forwarded port (through kvmhost) until sshd answers with its banner, the guest run ends, or the timeout."""
    port = 2300 + args.slot * 10 + 2
    probe = f"timeout 5 bash -c 'exec 3<>/dev/tcp/127.0.0.1/{port}; head -c 4 <&3' 2>/dev/null"
    deadline = time.time() + timeout
    while alive() and time.time() < deadline:
        r = subprocess.run(['ssh', '-o', 'BatchMode=yes', args.host, probe], capture_output=True, text=True)
        if r.stdout.startswith('SSH-'):
            return True
        time.sleep(5)
    return False


def request_stop(args, names):
    """Bounded, authenticated management SSH; never reacquire the run's flock."""
    stop_script = (f"test \"$(cat {shlex.quote(names['owner'])}/token)\" = {shlex.quote(names['owner_token'])}"
                   f" && touch {shlex.quote(names['stop'])}")
    # The guest root's login shell is csh on FreeBSD 11.x: pass POSIX syntax to sh,
    # just as the harness does in scripts/kvm-kmod/remote.py.
    command = [*management_ssh(args.slot, args.host), '/bin/sh -c ' + shlex.quote(stop_script)]
    timeout = TIMEOUTS['ssh_command_grace'] + 2 * TIMEOUTS['host_connect']
    record = dict(kind='stop-file', run_id=args.run_id, command=command,
                  path=names['stop'], timeout_seconds=timeout)
    started = time.time()
    try:
        result = subprocess.run(command, cwd=ROOT, capture_output=True, text=True, timeout=timeout)
        record.update(exit_status=result.returncode, timed_out=False, stdout=result.stdout, stderr=result.stderr)
    except subprocess.TimeoutExpired as error:
        record.update(exit_status=None, timed_out=True, stdout=text_of(error.stdout), stderr=text_of(error.stderr))
    except OSError as error:
        record.update(exit_status=None, timed_out=False, error=str(error))
    record['elapsed_seconds'] = time.time() - started
    return record


def run_with_probes(args, names, command, emit, outer):
    """Run the run-pid1 harness command in a thread; a second thread waits for sshd and runs the external probes.  When the probes
    are done, tell the guest's wait loop to proceed (stop file, direct ssh) whether they passed or not.  When the GUEST run ends
    first (a stall/DEAD abort, a budget kill, a crash) the probe driver is given PROBE_DRAIN_SECONDS to fail on its own, then it is
    abandoned (reported as aborted, its late ledger rows dropped).  Both joins are bounded: a run that never ends is reported as
    timed out and execute() goes on to the independent cleanup.  Returns (subprocess outcome, probe result)."""
    box = {}
    pbox = {}
    closed = threading.Event()

    def guarded_emit(row):
        if not closed.is_set():
            emit(row)

    def target():
        try:
            result = subprocess.run(command, cwd=ROOT, capture_output=True, text=True, timeout=outer)
            box['out'] = (result.returncode, result.stdout, result.stderr, False)
        except subprocess.TimeoutExpired as error:
            box['out'] = (None, text_of(error.stdout), text_of(error.stderr), True)
        except Exception as error:
            box['out'] = (None, '', repr(error), False)

    def probe_target():
        pbox['probes'] = dict(passed=False, records=[], skipped='sshd never answered before the guest run ended')
        try:
            if wait_ssh_banner(args, thread.is_alive, args.init_timeout):
                pbox['probes'] = args.probe_fn(args, guarded_emit)
        except Exception as error:
            pbox['probes'] = dict(passed=False, records=[], error=repr(error))

    thread = threading.Thread(target=target, daemon=True)
    thread.start()
    pthread = threading.Thread(target=probe_target, daemon=True)
    pthread.start()
    while thread.is_alive() and pthread.is_alive():
        pthread.join(timeout=1)
    if pthread.is_alive():                                              # the guest run ended under the probes
        pthread.join(timeout=PROBE_DRAIN_SECONDS)
        if pthread.is_alive():
            pbox['probes'] = dict(passed=False, records=[], aborted='the guest run ended while the probes were still running')
    else:
        stopped = request_stop(args, names)
        emit(stopped)
        if not ok(stopped['exit_status']) or stopped['timed_out']:
            pbox['probes']['passed'] = False
    closed.set()
    thread.join(timeout=outer + 30)
    if thread.is_alive():
        box.setdefault('out', (None, '', 'run-pid1 harness command did not finish within its outer deadline', True))
    return box.get('out', (None, '', 'run-pid1 produced no outcome', True)), pbox.get('probes', dict(passed=False, records=[], aborted='no probe result'))


def execute(args, names, steps):
    """Run the plan through the kvm-kmod harness, judge the ring log, append a ledger record.
    Every step needs a guest JSON record with exit 0, no timeout, no panic; post-cleanup always runs. DEAD evidence never qualifies.
    Exit: 0 only when commands, evidence AND the probes passed; 3 = boot/halt evidence passed but probes did not run."""
    args.output.parent.mkdir(parents=True, exist_ok=True)
    local_log = ROOT / 'artifacts' / f'{args.run_id}-ring.log'
    local_log.parent.mkdir(parents=True, exist_ok=True)
    guest_stdout = ''
    results = {}
    probe_result = None
    ncpus = getattr(args, 'ncpus', None)
    with args.output.open('a') as ledger:
        def emit(row):
            ledger.write(json.dumps({**row, 'ncpus': ncpus}, sort_keys=True, default=str) + '\n')
            ledger.flush()

        stopped = False
        budget = getattr(args, 'run_budget', DEFAULT_RUN_BUDGET)
        t_run = time.time()
        budget_exceeded = False
        for name, argv_ in steps:
            if stopped and name != 'post-cleanup':
                continue
            remaining = budget - (time.time() - t_run) - (0 if name == 'post-cleanup' else CLEANUP_RESERVE_SECONDS)
            if name != 'post-cleanup' and remaining <= 0:               # the run's wall-clock budget is gone: straight to the cleanup
                budget_exceeded = stopped = True
                emit(dict(kind='budget', run_id=args.run_id, step=name, budget_seconds=budget, skipped=True))
                results[name] = dict(exit_status=None, timed_out=True, guest_present=False, guest_exit_status=None, guest_timed_out=None,
                                     panic_detected=None, ok=False, skipped='run budget exhausted')
                continue
            outer = step_outer_timeout(argv_)
            if name == 'post-cleanup':                                  # the cleanup always runs, with what is left of the budget (never less than 60 s)
                outer = min(outer, max(int(remaining), 60))
                clamped = False
            elif remaining < outer:
                outer = max(int(remaining), 1)
                clamped = True
            else:
                clamped = False
            command = [sys.executable, str(HARNESS), argv_[0], '--slot', str(args.slot), '--host', args.host, *argv_[1:]]
            started = time.time()
            if name == 'run-pid1' and getattr(args, 'probes', False):
                (status, out, err, timed_out), probe_result = run_with_probes(args, names, command, emit, outer)
            else:
                try:
                    r = subprocess.run(command, cwd=ROOT, capture_output=True, text=True, timeout=outer)
                    status, out, err, timed_out = r.returncode, r.stdout, r.stderr, False
                except subprocess.TimeoutExpired as e:
                    status, out, err, timed_out = None, text_of(e.stdout), text_of(e.stderr), True
                except OSError as error:
                    status, out, err, timed_out = None, '', str(error), False
            if clamped and timed_out:
                budget_exceeded = True
                emit(dict(kind='budget', run_id=args.run_id, step=name, budget_seconds=budget, outer_seconds=outer))
            records = []
            for line in out.splitlines():
                if line.startswith('{') and '"exit_status"' in line:
                    try:
                        records.append(json.loads(line))
                    except json.JSONDecodeError:
                        pass
            guest = records[-1] if records else None
            needs_guest = argv_[0] == 'run'
            guest_ok = (guest is not None and ok(guest.get('exit_status')) and guest.get('timed_out') is False
                        and guest.get('panic_detected') is False) if needs_guest else True
            results[name] = dict(exit_status=status, timed_out=timed_out, guest_present=guest is not None,
                                 guest_exit_status=guest.get('exit_status') if guest else None,
                                 guest_timed_out=guest.get('timed_out') if guest else None,
                                 panic_detected=guest.get('panic_detected') if guest else None,
                                 timeout_seconds=outer,
                                 guest_timeout_seconds=int(argv_[argv_.index('--timeout') + 1]) if '--timeout' in argv_ else None,
                                 ok=(ok(status) and timed_out is False and guest_ok))
            emit(dict(kind='command', step=name, command=command, started=started, ended=time.time(),
                      blob_sha256=getattr(args, 'blob_sha256', None), stdout=out, stderr=err, guest=guest,
                      **results[name]))
            print(json.dumps(dict(step=name, ncpus=ncpus, **results[name])), flush=True)
            if name == 'run-pid1' and guest:
                guest_stdout = guest.get('stdout', '')
            if not results[name]['ok'] and name not in ('run-pid1', 'post-cleanup'):
                stopped = True
        stall_abort = any(line.startswith('STALL_ABORT') for line in guest_stdout.splitlines())
        dead_detected = any(line.startswith('DEAD_BEFORE_HALT=1') or ('"state":5' in line and line.startswith(('PROGRESS', 'STATE_BEFORE_HALT')))
                            for line in guest_stdout.splitlines())
        local_log.write_text(guest_stdout)
        evidence = judge(local_log) if guest_stdout else {'passed': False}
        commands_passed = len(results) == len(steps) and all(v['ok'] for v in results.values())
        probes_run = probe_result is not None
        probes_passed = probes_run and probe_result.get('passed') is True
        summary = dict(kind='summary', run_id=args.run_id, tier=args.tier, slot=args.slot, ncpus=ncpus, ring_log=str(local_log),
                       blob_sha256=getattr(args, 'blob_sha256', None), steps=results,
                       evidence=evidence, probes=probe_result,
                       evidence_passed=bool(evidence.get('passed')), commands_passed=commands_passed,
                       probes_run=probes_run, probes_passed=probes_passed,
                       probes_note=(probe_result or {}).get('aborted') or (probe_result or {}).get('skipped') or (probe_result or {}).get('error'),
                       stall_abort=stall_abort, dead_detected=dead_detected, budget_exceeded=budget_exceeded,
                       run_budget_seconds=budget, elapsed_seconds=time.time() - t_run,
                       qualified=bool(commands_passed and evidence.get('passed') and probes_passed and not dead_detected
                                      and not getattr(args, 'exploratory_test_blob', False)))
        ledger.write(json.dumps(summary, sort_keys=True) + '\n')
        print(json.dumps(summary), flush=True)
    if not (commands_passed and evidence.get('passed')):
        return 1
    if not probes_run:
        return 3
    return 0 if probes_passed else 4


def run_consecutive(args, *, acceptance=False):
    """Hold slot ownership and the same source/blob identity across every run."""
    base_id = args.run_id
    blob = args.blob if args.blob.is_absolute() else ROOT / args.blob
    selected = [blob, blob.parent / 'bundle']
    if args.seed_local:
        selected.append(ROOT / args.seed_local)
    identity = hashlib.sha256(args.host.encode()).hexdigest()[:12]
    lock_path = Path(tempfile.gettempdir()) / f'klkl-k6-{os.getuid()}-{identity}-slot{args.slot}.lock'
    codes = []
    blob_hashes = []
    before = after = None
    error = None
    try:
        with lock_path.open('a') as lock:
            fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
            before = source_fingerprint(ROOT, selected)
            for ordinal in range(1, args.runs + 1):
                args.run_id = base_id if args.runs == 1 else f'{base_id}-r{ordinal}'
                args.blob_sha256 = bank(args)
                if blob_hashes and args.blob_sha256 != blob_hashes[0]:
                    raise ValueError('blob changed between consecutive acceptance runs')
                blob_hashes.append(args.blob_sha256)
                names, steps = plan(args)
                codes.append(execute(args, names, steps))
                after = source_fingerprint(ROOT, selected)
                if codes[-1] != 0 or before != after:
                    break
    except (OSError, KeyError, ValueError) as failure:
        error = str(failure)
    stable = before is not None and before == after
    passed = (error is None and stable and len(codes) == args.runs and all(ok(code) for code in codes)
              and args.runs >= (2 if acceptance else 1) and not args.no_probes and not args.exploratory_test_blob)
    summary = dict(schema=2, kind='ubuntu_pid1_acceptance_summary', backend='core', run_id=base_id,
                   tier=args.tier, slot=args.slot, ncpus=args.ncpus,
                   required_consecutive_runs=args.runs, completed_runs=len(codes),
                   consecutive_passes=sum(ok(code) for code in codes), exit_statuses=codes, blob_sha256=blob_hashes,
                   expected_source_image_sha256=IMAGE_SHA256, source_fingerprint_before=before,
                   source_fingerprint_after=after, source_stable=stable, error=error, passed=passed)
    args.output.parent.mkdir(parents=True, exist_ok=True)
    with args.output.open('a') as ledger:
        ledger.write(json.dumps(summary, sort_keys=True) + '\n')
    print(json.dumps(summary, sort_keys=True), flush=True)
    if error is not None or not stable:
        return 1
    if any(not ok(code) for code in codes):
        return next(code for code in codes if not ok(code))
    return 0 if passed else 3



def main(argv=None, *, acceptance=False):
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument('--slot', type=int, choices=range(1, 7), default=4, required=acceptance)
    p.add_argument('--tier', choices=('11', '11.0', '14', '11d', '14d'), default='14')
    p.add_argument('--host', default='kvmhost')
    p.add_argument('--smp', type=int, choices=range(1, 9), metavar='N',
                   help='FreeBSD VM vCPUs, 1..8 (default: 2)')
    p.add_argument('--blob', type=Path, default=Path('build/core/lkl-core.bin'), help='production blob (LKL_CORE_TEST=0)')
    p.add_argument('--seed-guest', default='/home/builder/lkl-inputs/cidata.img',
                   help='NoCloud seed already in the guest (stage-inputs); copied privately per run')
    p.add_argument('--seed-local', type=Path, default=None,
                   help='alternative: a seed made on the workstation (repo-relative), synced into the guest')
    p.add_argument('--run-id', default=f'core-k6-{time.time_ns()}')
    p.add_argument('--memory-mib', type=int, default=DEFAULT_MEMORY_MIB,
                   help=f'LKL guest RAM, {MIN_MEMORY_MIB}..{MAX_MEMORY_MIB} MiB (default {DEFAULT_MEMORY_MIB})')
    p.add_argument('--ncpus', type=int, choices=range(1, 9), metavar='N',
                   help='LKL CPUs, 1..8 (default: leave boot unchanged)')
    p.add_argument('--runtime-port', type=int, default=2223)
    p.add_argument('--vnc-port', type=int)
    p.add_argument('--bind', default='0.0.0.0', choices=('0.0.0.0', '127.0.0.1'))
    p.add_argument('--init-timeout', type=int, default=DEFAULT_INIT_TIMEOUT,
                   help='seconds, from BOOT, to wait for sshd + the probes to finish (observed passing runs: boot to probes-done 53-77 s on both tiers, '
                        'also under the slot-6 load runs; default %d = ~3.9x the worst observed 77 s)' % DEFAULT_INIT_TIMEOUT)
    p.add_argument('--run-budget', type=int, default=DEFAULT_RUN_BUDGET,
                   help='seconds: hard wall-clock cap of ONE run (every step from up to post-cleanup); the steps before cleanup get the remaining budget as '
                        'their outer deadline, an exhausted budget skips to post-cleanup (which always runs) and fails the run (budget_exceeded in the summary)')
    p.add_argument('--stall-timeout', type=int, default=DEFAULT_STALL_TIMEOUT,
                   help='seconds: a guest that made fewer than --stall-min-syscalls syscalls in this sliding window is STALLED: diagnostics are captured '
                        '(snapshot core/tasks/census/lease, procstat -kka, per-process /proc, kernel ring) and the run is aborted as failed')
    p.add_argument('--stall-min-syscalls', type=int, default=DEFAULT_STALL_MIN_SYSCALLS,
                   help='syscalls per --stall-timeout below which the guest counts as stalled (a booted systemd alone makes thousands)')
    p.add_argument('--poweroff-wait', type=int, default=240, help='seconds to wait for the PID 1 exit after the orderly poweroff request (systemd-shutdown may wait out its 90 s kill timeouts)')
    p.add_argument('--source-tree', default=None, help='repo-relative matching native source copy; the complete sealed SDK is staged over it')
    p.add_argument('--output', type=Path, default=ROOT / 'artifacts/core-k6.jsonl')
    p.add_argument('--exploratory-test-blob', action='store_true',
                   help='NOT acceptance: allow a LKL_CORE_TEST=1 blob (loader built with LKL_CORE_TEST=1) for a one-off exploratory run')
    p.add_argument('--execute', action='store_true', help='run the plan (default: print it)')
    p.add_argument('--no-probes', action='store_true', help='exploratory: boot and judge the native side only (no SSH probes; never qualified)')
    p.add_argument('--runs', type=int, default=2, help='driver rows may use 1; acceptance requires at least 2 consecutive runs')
    p.add_argument('--allow-pid1', action='store_true',
                   help='required with --execute: PID 1 may only be booted after K2-K4 pass (decision of Main)')
    args = p.parse_args(argv)
    exploratory = args.no_probes or args.exploratory_test_blob
    if acceptance and exploratory:
        p.error('acceptance requires the production blob and every real external probe')
    if args.runs < (2 if acceptance and not exploratory else 1):
        p.error('acceptance requires at least two consecutive runs')
    if not re.fullmatch(r'[A-Za-z0-9_.-]+', args.run_id):
        p.error('--run-id must contain only letters, digits, dot, underscore or dash')
    if args.init_timeout < 1:
        p.error('--init-timeout must be positive')
    if any(port is not None and not 1 <= port <= 65535 for port in (args.runtime_port, args.vnc_port)):
        p.error('listener ports must be between 1 and 65535')
    if args.seed_local and (args.seed_local.is_absolute() or '..' in args.seed_local.parts):
        p.error('--seed-local must be repository-relative')
    args.probes = not args.no_probes
    args.probe_fn = external_probes
    names, steps = plan(args)
    if not args.execute:
        print(json.dumps({'qualified': False, 'dry_run': True, 'ncpus': args.ncpus, 'required_consecutive_runs': args.runs,
                          'tunnel': tunnel_command(args.slot, args.host, (args.runtime_port, *([args.vnc_port] if args.vnc_port else [])))}))
        for name, argv_ in steps:
            print(json.dumps({'step': name, 'ncpus': args.ncpus,
                              'harness': ['kvm-kmod.py', *argv_[:1], '--slot', str(args.slot), *argv_[1:]]}))
        return 0
    if not args.allow_pid1:
        raise SystemExit('refusing to boot PID 1 without --allow-pid1 (Main: only after K2-K4 basics pass)')
    if exploratory:
        args.runs = 1 if args.runs == 2 else args.runs
    return run_consecutive(args, acceptance=acceptance)


if __name__ == '__main__':
    sys.exit(main())
