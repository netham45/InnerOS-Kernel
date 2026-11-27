#!/usr/bin/env python3
"""Extract the exact Git index into a new source directory for checkpoint tests.

After staging ONLY the checkpoint's approved files, run:
    python3 scripts/freeze-staged-source.py --output build/<checkpoint>/source
The new archive contains .private-source.json with the original root, the exact
staged tree and the scopes/object_format/snapshot_sha256/changes fields that
core/build/provenance.py requires, computed by the frozen tree's own
core/build/private.py. Run all checkpoint tests from that extracted source, never
from the live checkout. The marker is also required to resolve external FreeBSD
header paths and historical compiled-source hashes from a detached Git archive.
This tool never stages files, changes the worktree, or overwrites an archive.
"""

import argparse
import json
import os
from pathlib import Path
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[1]
BUILDER_MODULES = ('layout', 'provenance', 'publication', 'includes', 'private')


def git(repo, *args):
    return subprocess.run(['git', '-C', str(repo), *args], check=True,
                          capture_output=True, text=True).stdout.strip()


def describe(repo, destination):
    """Builder marker fields from the frozen tree's own core/build/private.py."""
    build = destination / 'core/build'
    if not (build / 'private.py').is_file():
        raise FileNotFoundError(f'frozen tree has no core/build/private.py: {destination}')
    saved = {name: sys.modules.pop(name, None) for name in BUILDER_MODULES}
    sys.path.insert(0, str(build))
    try:
        import private

        def run_git(*args):
            return subprocess.run(['git', '-C', str(repo), *args], check=True, capture_output=True,
                                  env=dict(os.environ, GIT_OPTIONAL_LOCKS='0')).stdout

        return private.describe(destination, private.source_scopes(destination), run_git, repo)
    finally:
        sys.path.remove(str(build))
        for name in BUILDER_MODULES:
            sys.modules.pop(name, None)
            if saved[name] is not None:
                sys.modules[name] = saved[name]


def freeze(repo, destination):
    repo, destination = repo.resolve(), destination.resolve()
    if Path(git(repo, 'rev-parse', '--show-toplevel')).resolve() != repo:
        raise ValueError(f'--repo must be the Git worktree root: {repo}')
    if destination.exists():
        raise FileExistsError(f'refusing to overwrite frozen source: {destination}')
    tree = git(repo, 'write-tree')
    head = git(repo, 'rev-parse', 'HEAD')
    destination.mkdir(parents=True)
    archive = subprocess.Popen(['git', '-C', str(repo), 'archive', '--format=tar', tree],
                               stdout=subprocess.PIPE, stderr=subprocess.PIPE)
    unpack = subprocess.run(['tar', '-xf', '-', '-C', str(destination)],
                            stdin=archive.stdout, capture_output=True)
    archive.stdout.close()
    _, archive_error = archive.communicate()
    if archive.returncode or unpack.returncode:
        raise RuntimeError(f'archive rc={archive.returncode}: {archive_error.decode(errors="replace")}; '
                           f'extract rc={unpack.returncode}: {unpack.stderr.decode(errors="replace")}')
    record = describe(repo, destination)
    if record['git_head'] != head:
        raise RuntimeError(f'HEAD moved while freezing: {head} -> {record["git_head"]}')
    record.update(staged_tree=tree, source_method='git archive <staged tree>',
                  archive_exit_status=archive.returncode,
                  extract_exit_status=unpack.returncode)
    (destination / '.private-source.json').write_text(
        json.dumps(record, indent=2, sort_keys=True) + '\n')
    return record


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--repo', type=Path, default=ROOT)
    parser.add_argument('--output', type=Path, required=True)
    args = parser.parse_args()
    print(json.dumps(freeze(args.repo, args.output), sort_keys=True))


if __name__ == '__main__':
    main()
