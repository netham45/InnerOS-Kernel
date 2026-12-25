#!/usr/bin/env python3
"""Run our tests on GitHub with what is in the working tree now, without committing or pushing it.

usage: tools/ci-test.py [--frontend] [--jobs 'core uml'] [--tests 'tests/x_host.py ...'] [--no-wait] [PATH...]

PATH...     your files (or folders), relative to the repo: their working-tree state (new and deleted files too) goes on top of GitHub's head,
            together with every commit not pushed yet.  Other people's uncommitted files stay out.
--frontend  InnerOS-Frontend (~/ps5_wayland, or $TB_FRONTEND) instead of this repo; PATH is relative to it
--jobs      kernel: core loader uml asan vm (default: core loader uml asan); frontend: compositor gpud asan (default: all)
--tests     only these tests of the jobs (kernel: tests/*_host.py names; frontend: meson test names of gpud)
--scenario  vm job: testbed/run.py scenarios
--frontend-paths 'PATH ...'   vm job: your frontend files
Prints the run's page, waits and shows the log of what failed.  Exit status: the run's.
"""
import argparse
import base64
import json
import lzma
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import time

KERNEL = Path(__file__).resolve().parents[1]
REPOS = {'kernel': (KERNEL, 'netham45/InnerOS-Kernel', 'master'),
         'frontend': (Path(os.environ.get('TB_FRONTEND') or Path.home() / 'ps5_wayland'), 'netham45/InnerOS-Frontend', 'main')}


def git(repo, *args, env=None, text=True):
    return subprocess.run(['git', '-C', str(repo), *args], check=True, capture_output=True, text=text, env=env).stdout


def gh(*args, input=None):
    """gh's output.  The account's request limit (5000 an hour) is shared by everyone: a refusal for it, or GitHub failing, is waited out."""
    while True:
        r = subprocess.run(['gh', *args], input=input, capture_output=True, text=True, errors='replace')
        if not r.returncode:
            return r.stdout
        if not any(s in r.stderr for s in ('rate limit', 'HTTP 429', 'HTTP 500', 'HTTP 502', 'HTTP 503', 'HTTP 504', 'timeout', 'connection reset')):
            sys.exit(f'gh {args[0]} {args[1]}: {r.stderr.strip()}')
        print(f'GitHub refused for now, asking again in 2 minutes: {r.stderr.strip().splitlines()[-1]}', file=sys.stderr, flush=True)
        time.sleep(120)


def patch(name, paths):
    repo, slug, branch = REPOS[name]
    url = f'https://github.com/{slug}.git'
    remote = git(repo, 'ls-remote', url, f'refs/heads/{branch}').split()[0]
    if subprocess.run(['git', '-C', str(repo), 'merge-base', '--is-ancestor', remote, 'HEAD'], capture_output=True).returncode:
        sys.exit(f'{repo}: GitHub\'s {branch} {remote[:9]} is not in this checkout; nothing dispatched')
    with tempfile.TemporaryDirectory() as directory:
        env = dict(os.environ, GIT_INDEX_FILE=f'{directory}/index')
        git(repo, 'read-tree', 'HEAD', env=env)
        if paths:
            git(repo, 'add', '-A', '--', *paths, env=env)
        tree = git(repo, 'write-tree', env=env).strip()
    diff = git(repo, 'diff', '--binary', '--full-index', remote, tree, text=False)
    return base64.b64encode(lzma.compress(diff, preset=9 | lzma.PRESET_EXTREME)).decode() if diff else ''


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument('paths', nargs='*')
    p.add_argument('--frontend', action='store_true')
    p.add_argument('--jobs')
    p.add_argument('--tests')
    p.add_argument('--scenario')
    p.add_argument('--frontend-paths')
    p.add_argument('--no-wait', action='store_true')
    a = p.parse_args()
    name = 'frontend' if a.frontend else 'kernel'
    repo, slug, branch = REPOS[name]
    label = f'{os.getpid()}-{int(time.time())}'
    inputs = {'patch': patch(name, a.paths), 'label': label}
    for key, value in (('jobs', a.jobs), ('tests', a.tests), ('scenario', a.scenario)):
        if value:
            inputs[key] = value
    if a.jobs and 'vm' in a.jobs.split() and not a.frontend:
        inputs['frontend_patch'] = patch('frontend', (a.frontend_paths or '').split())
    size = sum(map(len, inputs.values()))
    if size > 65000:
        sys.exit(f'{size} bytes of inputs, GitHub takes 65535: commit in smaller pieces and push, or name fewer files')
    gh('workflow', 'run', 'tests.yml', '-R', slug, '--ref', branch, '--json', input=json.dumps(inputs))
    for _ in range(12):
        time.sleep(10)
        runs = json.loads(gh('run', 'list', '-R', slug, '--workflow', 'tests.yml', '--limit', '30', '--json', 'databaseId,displayTitle,url'))
        found = [r for r in runs if r['displayTitle'] == f'Tests {label}']
        if found:
            break
    else:
        sys.exit('dispatched, but the run did not show up: gh run list')
    run = str(found[0]['databaseId'])
    print(found[0]['url'], flush=True)
    if a.no_wait:
        return 0
    while True:
        time.sleep(60)
        state = json.loads(gh('api', f'repos/{slug}/actions/runs/{run}'))     # one request; `gh run watch` makes several each time
        if state['status'] == 'completed':
            break
    status = int(state['conclusion'] != 'success')
    if status:
        print(gh('run', 'view', run, '-R', slug, '--log-failed'))
    print('PASS' if not status else 'FAIL', found[0]['url'])
    return status


if __name__ == '__main__':
    sys.exit(main())
