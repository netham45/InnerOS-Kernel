#!/usr/bin/env python3
"""Run tests/core_host_suite.json with immutable per-attempt output files."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import signal
import subprocess
import sys
import time

ROOT = Path(__file__).resolve().parents[1]


def source_state():
    result = subprocess.run(
        ['git', 'status', '--porcelain=v1', '-z', '--untracked-files=all'],
        cwd=ROOT, capture_output=True, check=False)
    values = {}
    if result.returncode == 0:
        for item in result.stdout.decode().split('\0'):
            path = item[3:]
            if not item or path.startswith(('artifacts/', 'build/')):
                continue
            source = ROOT / path
            if source.is_file():
                values[path] = hashlib.sha256(source.read_bytes()).hexdigest()
    return {'git_exit_status': result.returncode, 'sha256': values,
            'stderr': result.stderr.decode(errors='replace')}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--output', type=Path, required=True,
                        help='new invocation directory; an existing path is refused')
    parser.add_argument('--only', action='append', default=[],
                        help='exact registered task name; repeat to select multiple tasks')
    parser.add_argument('--provenance', type=Path,
                        help='existing K6 benchmark provenance; default builds it from this source')
    args = parser.parse_args()
    manifest = json.loads((ROOT / 'tests/core_host_suite.json').read_text())
    names = {task['name'] for task in manifest['tasks']}
    unknown = set(args.only) - names
    if unknown:
        parser.error('unknown task names: ' + ', '.join(sorted(unknown)))
    tasks = [task for task in manifest['tasks']
             if not args.only or task['name'] in args.only]
    output = args.output.resolve()
    output.mkdir(parents=True, exist_ok=False)
    provenance = args.provenance or output / 'k6-benchmark/getppid-linux.provenance.json'
    replacements = {'{root}': str(ROOT), '{output}': str(output),
                    '{python}': sys.executable,
                    '{provenance}': str(provenance.resolve())}

    def expand(value):
        for key, replacement in replacements.items():
            value = value.replace(key, replacement)
        return value

    def record(name, value):
        (output / name).write_text(json.dumps(value, indent=2) + '\n')

    record('manifest.json', manifest)
    record('source-before.json', source_state())
    if args.provenance is None and any(task['name'] == 'test_k6_probes' for task in tasks):
        sys.path.insert(0, str(ROOT / 'scripts/kvm-kmod'))
        from k6_benchmark import build_benchmark
        build_benchmark(provenance.parent)
    results = []
    for index, task in enumerate(tasks, 1):
        command = [expand(word) for word in task['command']]
        environment = dict(os.environ, PYTHONDONTWRITEBYTECODE='1')
        environment.update({key: expand(value)
                            for key, value in task.get('env', {}).items()})
        key = f'{index:03d}-' + task['name']
        started = time.monotonic()
        process = subprocess.Popen(command, cwd=ROOT, env=environment,
                                   stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                                   start_new_session=True)
        timed_out = False
        try:
            stdout, stderr = process.communicate(timeout=task.get('timeout_seconds', manifest['timeout_seconds']))
        except subprocess.TimeoutExpired:
            timed_out = True
            os.killpg(process.pid, signal.SIGKILL)
            stdout, stderr = process.communicate()
        (output / (key + '.stdout')).write_bytes(stdout)
        (output / (key + '.stderr')).write_bytes(stderr)
        result = {'name': task['name'], 'command': command,
                  'env': {key: environment[key] for key in task.get('env', {})},
                  'exit_status': process.returncode,
                  'timed_out': timed_out,
                  'seconds': round(time.monotonic() - started, 3),
                  'stdout': key + '.stdout', 'stderr': key + '.stderr',
                  'scope': task.get('scope', manifest['scope'])}
        record(key + '.json', result)
        results.append(result)
        print(json.dumps(result), flush=True)
    failures = [result for result in results
                if result['exit_status'] != 0 or result['timed_out']]
    summary = {'commands': len(results), 'passed': len(results) - len(failures),
               'failures': failures, 'results': results}
    record('source-after.json', source_state())
    record('summary.json', summary)
    return 1 if failures else 0


if __name__ == '__main__':
    sys.exit(main())
