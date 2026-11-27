#!/bin/sh
# Require native JSONL trace coverage, then correlate the real session labels.
set -eu
root=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)

transcript=${LKL_SESSION_TRANSCRIPT:-artifacts/ubuntu-session-stack.log}
runtime_log=${LKL_SESSION_RUNTIME_LOG:-artifacts/ubuntu-session-stack-runtime.log}
audit=${LKL_SESSION_TRACE_AUDIT:-artifacts/ubuntu-session-stack-trace.jsonl}
summary=${LKL_SESSION_TRACE_SUMMARY:-artifacts/ubuntu-session-stack-trace-status.txt}

[ -f "$transcript" ] || {
    echo "session transcript not found: $transcript" >&2
    exit 2
}
[ -f "$runtime_log" ] || {
    echo "session runtime log not found: $runtime_log" >&2
    exit 2
}
mkdir -p "$(dirname -- "$audit")" "$(dirname -- "$summary")"

python3 - "$root" "$transcript" "$runtime_log" "$audit" "$summary" <<'PY'
import json
from pathlib import Path
import re
import sys

sys.path.insert(0, str(Path(sys.argv[1]) / 'scripts'))
from pid1_evidence import native_trace_coverage
transcript_path, runtime_path, audit_path, summary_path = map(Path, sys.argv[2:])
trace_text = runtime_path.read_text()
try:
    coverage = native_trace_coverage(trace_text)
except (OSError, ValueError) as error:
    summary_path.write_text('SESSION_TRACE_COVERAGE=false\n')
    raise SystemExit('native trace coverage rejected: ' + str(error))
exec_re = re.compile(r'^SESSION_PROBE_EXEC label=([^ ]+) pid=([0-9]+) command=(.*)$')
status_re = re.compile(r'^SESSION_PROBE_STATUS label=([^ ]+) status=([0-9]+)$')
roots = {}
statuses = {}
for raw in transcript_path.read_text(errors='replace').splitlines():
    match = exec_re.match(raw)
    if match:
        label, pid, command = match.groups()
        if label in roots:
            raise SystemExit(f'duplicate SESSION_PROBE_EXEC label: {label}')
        roots[label] = {'pid': int(pid), 'command': command}
        continue
    match = status_re.match(raw)
    if match:
        if match.group(1) in statuses:
            raise SystemExit('duplicate SESSION_PROBE_STATUS label: ' + match.group(1))
        statuses[match.group(1)] = int(match.group(2))

expected_labels = set('identity xdg_runtime loginctl dbus_session systemd_user systemd_run_user '
                      'systemd_user_timer journal_user polkit_actions polkit_pkexec accountsservice '
                      'display_manager gnome_keyring_secret_service sudo_root sudo_target_user '
                      'pam_graphical_audit locale font_cache update_alternatives dpkg_reconfigure'.split())
if set(roots) != expected_labels or set(statuses) != expected_labels:
    raise SystemExit('session trace requires all 20 labels and their statuses')

pid_label = {entry['pid']: label for label, entry in roots.items()}
pid_path = {}
descendants = {label: {entry['pid']} for label, entry in roots.items()}
failure_counts = {label: 0 for label in roots}
syscall_counts = {label: 0 for label in roots}
exec_counts = {label: 0 for label in roots}
records = []
unmatched_records = []

def event_label(event):
    for key in ('linux_pid', 'pid'):
        value = event.get(key)
        if isinstance(value, int) and value in pid_label:
            return pid_label[value]
    return None

def event_pid(event):
    for key in ('linux_pid', 'pid'):
        value = event.get(key)
        if isinstance(value, int):
            return value
    return None

def targeted_service(pid):
    path = pid_path.get(pid, '')
    return path.rsplit('/', 1)[-1] in {
        'accounts-daemon',
        'dbus-broker',
        'dbus-daemon',
        'gnome-keyring-daemon',
        'polkitd',
    }

def is_failure(event):
    name = event.get('event')
    result = event.get('result')
    if name == 'syscall_error' and isinstance(result, int) and result < 0:
        return True
    if name == 'linux_process_fault':
        return True
    if name == 'linux_process_exit':
        wait_status = event.get('requested_wait_status')
        return isinstance(wait_status, int) and wait_status != 0
    return False

for line_number, text in enumerate(trace_text.splitlines(), 1):
        event = json.loads(text)
        name = event.get('event')
        if name == 'linux_process_fork':
            parent = event.get('parent')
            child = event.get('child')
            if isinstance(parent, int) and isinstance(child, int) and parent in pid_label:
                label = pid_label[parent]
                pid_label[child] = label
                descendants[label].add(child)
        if name == 'linux_process_exec':
            pid = event.get('pid')
            path_hex = event.get('path_hex')
            if isinstance(pid, int) and isinstance(path_hex, str):
                try:
                    pid_path[pid] = bytes.fromhex(path_hex).decode(
                        errors='replace')
                except ValueError:
                    pass
            if isinstance(pid, int) and pid in pid_label:
                exec_counts[pid_label[pid]] += 1
        if name in ('syscall', 'syscall_error'):
            label = event_label(event)
            if label is not None:
                syscall_counts[label] += 1
        if not is_failure(event):
            continue
        label = event_label(event)
        pid = event_pid(event)
        if label is not None:
            failure_counts[label] += 1
            records.append({
                'session_probe': label,
                'runtime_line': line_number,
                'linux_root_pid': roots[label]['pid'],
                'event': event,
            })
            continue
        critical = name == 'linux_process_fault'
        if critical or targeted_service(pid):
            unmatched_records.append({
                'session_probe': None,
                'runtime_line': line_number,
                'linux_pid': pid,
                'exec_path': pid_path.get(pid),
                'event': event,
            })

with audit_path.open('w') as output:
    output.write(json.dumps({
        'event': 'session_trace_audit_begin',
        'transcript': str(transcript_path),
        'runtime_log': str(runtime_path),
        'probe_count': len(roots),
        'coverage': coverage,
    }, sort_keys=True) + '\n')
    for record in records:
        output.write(json.dumps(record, sort_keys=True) + '\n')
    for record in unmatched_records:
        output.write(json.dumps(record, sort_keys=True) + '\n')
    for label, entry in roots.items():
        output.write(json.dumps({
            'event': 'session_trace_probe_summary',
            'session_probe': label,
            'command': entry['command'],
            'linux_root_pid': entry['pid'],
            'descendant_pids': sorted(descendants[label]),
            'command_status': statuses.get(label),
            'correlated_failure_events': failure_counts[label],
            'syscall_events': syscall_counts[label],
            'exec_events': exec_counts[label],
            'nonzero_without_correlated_failure': (
                statuses.get(label, 0) != 0 and failure_counts[label] == 0
            ),
        }, sort_keys=True) + '\n')

uncovered = [label for label in roots if not syscall_counts[label] or not exec_counts[label]]
with summary_path.open('w') as output:
    output.write('SESSION_TRACE_COVERAGE=true\n')
    output.write(f'SESSION_TRACE_CORRELATION_COMPLETE={str(not uncovered).lower()}\n')
    output.write(f'SESSION_TRACE_SCHEMA={coverage["schema"]}\n')
    output.write(f'SESSION_TRACE_EVENTS={coverage["events"]}\n')
    output.write(f'SESSION_TRACE_NEXT_SEQ={coverage["next_seq"]}\n')
    output.write(f'SESSION_TRACE_LOST={coverage["lost"]}\n')
    output.write(f'SESSION_TRACE_DROPPED={coverage["dropped"]}\n')
    output.write(f'SESSION_TRACE_PROBES={len(roots)}\n')
    output.write(
        f'SESSION_TRACE_FAILURE_EVENTS={len(records) + len(unmatched_records)}\n')
    output.write(f'SESSION_TRACE_CORRELATED_FAILURE_EVENTS={len(records)}\n')
    output.write(
        f'SESSION_TRACE_UNMATCHED_SERVICE_FAILURE_EVENTS={len(unmatched_records)}\n')
    for label in roots:
        output.write(
            'SESSION_TRACE_PROBE '
            f'label={label} root_pid={roots[label]["pid"]} '
            f'status={statuses.get(label, "missing")} '
            f'descendants={len(descendants[label])} '
            f'failure_events={failure_counts[label]}\n'
        )

if uncovered:
    print('missing per-label syscall/exec coverage: ' + ','.join(uncovered), file=sys.stderr)
    raise SystemExit(1)
print(summary_path.read_text(), end='')
PY
