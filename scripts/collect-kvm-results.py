#!/usr/bin/env python3
"""Collect KVM qualification records without inferring success from output text."""
import json
from pathlib import Path
import re

ROOT = Path(__file__).resolve().parents[1]
ARTIFACTS = ROOT / 'artifacts'
KVM_ARTIFACTS = ARTIFACTS / 'kvmhost'
GATE_ARTIFACTS = {
    'probe-instrumentation-guard': 'instrumentation-guard-sealed.json',
    'probe-shared-window': 'lkl-native-shared-window.json',
    'probe-shared-memory': 'lkl-native-shared-memory.json',
    'probe-ubuntu-translated-runtime': 'ubuntu-translated-systemd-version.json',
    'probe-ubuntu-translated-generator-critical-path': 'ubuntu-translated-generator-critical-path.json',
    'probe-ubuntu-translated-journald': 'ubuntu-persistent-alias-journald-mounted-initialization-profile.json',
    'probe-ubuntu-translated-init': 'ubuntu-translated-systemd-init.json',
}


def read_json(name, directory=ARTIFACTS):
    path = directory / name
    return json.loads(path.read_text()) if path.exists() else {'executed': False}


def read_kvm_harness(name):
    record = read_json(name, KVM_ARTIFACTS)
    accelerator = record.get('vm_provenance', {}).get('accelerator')
    command = record.get('vm_command', [])
    if accelerator is None and '-accel' in command:
        index = command.index('-accel')
        if index + 1 < len(command):
            accelerator = command[index + 1]
    if accelerator != 'kvm':
        return {
            'executed': False,
            'reason': 'artifact is absent or is not from the KVM VM',
            'observed_accelerator': accelerator,
        }
    return record


def ubuntu_image_record():
    records = sorted((KVM_ARTIFACTS / 'images').glob('*/*-provision.json'))
    if not records:
        return {'executed': False}
    path = records[-1]
    return {
        'path': str(path.relative_to(ROOT)),
        'metadata': json.loads(path.read_text()),
    }


def main():
    outer = read_json('kvm-gates.json')
    outer_by_gate = {run['gate']: run for run in outer.get('runs', [])}
    baseline = read_json('tcg-qualification-baseline.json')
    gates = {}
    for gate in baseline.get('gates', {}):
        gates[gate] = {
            'tcg': baseline['gates'][gate],
            'kvm_outer': outer_by_gate.get(gate, {'executed': False}),
        }
        if gate in GATE_ARTIFACTS:
            gates[gate]['kvm_harness'] = read_kvm_harness(GATE_ARTIFACTS[gate])

    kernel_numbers = set()
    kernel_logs = list(ARTIFACTS.glob('kvm-*.log'))
    kernel_logs.append(KVM_ARTIFACTS / 'lkl-systemd-build.log')
    for log in kernel_logs:
        if not log.exists():
            continue
        for match in re.finditer(r'Linux version[^\n]* #(\d+)', log.read_text(errors='replace')):
            kernel_numbers.add(int(match.group(1)))
    report = {
        'schema_version': 1,
        'vm_provenance': read_json('vm-provenance.json', KVM_ARTIFACTS),
        'environment': read_json('environment.json', KVM_ARTIFACTS),
        'kernel_build': {
            'record': read_json('lkl-systemd-build.json', KVM_ARTIFACTS),
            'observed_build_numbers': sorted(kernel_numbers),
        },
        'ubuntu_image': ubuntu_image_record(),
        'gates': gates,
    }
    (ARTIFACTS / 'kvm-qualification.json').write_text(
        json.dumps(report, indent=2) + '\n'
    )
    print(json.dumps({
        gate: {
            'tcg_status': values['tcg'].get('exit_status'),
            'kvm_status': values['kvm_outer'].get('exit_status'),
            'kvm_wall': values['kvm_outer'].get('elapsed_seconds'),
        }
        for gate, values in gates.items()
    }, indent=2))


if __name__ == '__main__':
    main()
