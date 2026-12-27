"""Shared immutable LKL build entries with process locks and bounded LRU use."""
import contextlib
import fcntl
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import time

FORMAT = 'lkl-kernel-cache-v1'
OUTPUTS = ('lkl.o', '.config', '.lkl-kcflags', 'modules.builtin', 'modules.builtin.bin', 'modules_builtin.h')


def canonical(value):
    return json.dumps(value, sort_keys=True, separators=(',', ':'), ensure_ascii=True).encode('ascii')


def digest(data):
    return hashlib.sha256(data).hexdigest()


def file_digest(path):
    checksum = hashlib.sha256()
    with path.open('rb') as stream:
        for block in iter(lambda: stream.read(1024 * 1024), b''):
            checksum.update(block)
    return checksum.hexdigest()


def overlay_files(overlay):
    return {str(path.relative_to(overlay)): dict(sha256=file_digest(path),
                mode=path.stat().st_mode & 0o777)
            for path in sorted(overlay.rglob('*')) if path.is_file()}


def identity(root, upstream_commit, base_config, host_mode, kcflags, toolchain, environment, containers=False, ps5_kernel=False, thp=False, smp=False, diag=False, usb=False, release=False):
    inputs = dict(format=FORMAT, upstream_commit=upstream_commit,
                overlay=overlay_files(root / 'kernel'),
                base_config_sha256=digest(base_config),
                config_fragment_sha256=file_digest(root / 'config/lkl-systemd.config'),
                required_policy_sha256=file_digest(root / 'config/required-kernel-options.txt'),
                host_mode=host_mode, kcflags=kcflags, arch='lkl',
                toolchain=toolchain, build_environment=environment,
                builder={name: file_digest(Path(__file__).with_name(name))
                         for name in ('kernel.py', 'kernel_cache.py')})
    if '-DLKL_PF=1' in kcflags.split():
        include = root / 'core/include'
        paths = (include / 'lkl_pf.h', *sorted(include.glob('lkl_pf_kinds_*.h')))
        inputs['pf_headers'] = {path.name: file_digest(path) for path in paths}
    if containers:                       # absent otherwise, so default-build cache keys are unchanged
        inputs['containers_fragment_sha256'] = file_digest(root / 'config/lkl-containers.fragment')
    if ps5_kernel:                       # PS5 kernels (docs/PS5_OWNED_PAGE_TABLES.md): absent otherwise
        inputs['ps5_fragment_sha256'] = file_digest(root / 'config/lkl-ps5.config')
    if thp:                              # opt-in PS5 guest THP (docs/PS5_PT_CAPACITY_DESIGN.md L1; core built with LKL_PS5_MAP2M): absent otherwise, so default keys are unchanged
        inputs['thp_fragment_sha256'] = file_digest(root / 'config/lkl-ps5-thp.config')
    if smp:
        inputs['smp_fragment_sha256'] = file_digest(root / 'config/lkl-smp.fragment')
    if diag:
        inputs['ps5_hung_task_fragment_sha256'] = file_digest(root / 'config/lkl-ps5-hung-task.fragment')
    if usb:
        inputs['usb_fragment_sha256'] = file_digest(root / 'config/lkl-usb.fragment')
    if release:
        inputs['release_fragment_sha256'] = file_digest(root / 'config/lkl-release.fragment')
    return inputs


def content_key(inputs):
    return digest(canonical(inputs))


def allocated_bytes(directory):
    return sum(path.lstat().st_blocks * 512 for path in (directory, *directory.rglob('*')))


class KernelCache:
    def __init__(self, root, max_bytes):
        self.root = Path(root).resolve()
        self.max_bytes = max_bytes
        if max_bytes <= 0:
            raise ValueError('kernel cache capacity must be positive')
        self.entries = self.root / 'entries'
        self.locks = self.root / 'locks'
        self.trash = self.root / 'trash'
        self.entries.mkdir(parents=True, exist_ok=True)
        self.locks.mkdir(exist_ok=True)
        self.trash.mkdir(exist_ok=True)

    def entry(self, key):
        if re.fullmatch(r'[0-9a-f]{64}', key) is None:
            raise ValueError('invalid kernel cache key')
        return self.entries / key

    @contextlib.contextmanager
    def locked(self, key, blocking=True):
        self.entry(key)
        with (self.locks / (key + '.lock')).open('a') as lock:
            fcntl.flock(lock, fcntl.LOCK_EX | (0 if blocking else fcntl.LOCK_NB))
            yield self.entry(key)

    def valid(self, entry, inputs):
        try:
            record = json.loads((entry / 'complete.json').read_text())
            return (record['format'] == FORMAT and record['key'] == content_key(inputs) and
                    record['inputs'] == inputs and
                    all(file_digest(entry / 'kernel' / name) == record['outputs'][name]
                        for name in OUTPUTS))
        except (OSError, ValueError, KeyError, TypeError):
            return False

    def complete(self, entry, inputs):
        record = dict(format=FORMAT, key=content_key(inputs), inputs=inputs,
                      outputs={name: file_digest(entry / 'kernel' / name) for name in OUTPUTS})
        marker = entry / 'complete.json'
        temporary = entry / 'complete.json.new'
        temporary.write_text(json.dumps(record, sort_keys=True, indent=2) + '\n')
        temporary.replace(marker)
        # Reserve a metadata block in addition to actual allocated data. The
        # small subsequent size field cannot make the LRU undercount the entry.
        record['allocated_bytes'] = allocated_bytes(entry) + 4096
        temporary.write_text(json.dumps(record, sort_keys=True, indent=2) + '\n')
        temporary.replace(marker)
        return record

    def export(self, entry, destination, inputs):
        destination = Path(destination) / 'kernel'
        destination.mkdir(parents=True, exist_ok=True)
        for name in OUTPUTS:
            source, target = entry / 'kernel' / name, destination / name
            if target.is_file() and file_digest(target) == file_digest(source):
                continue
            temporary = target.with_name(target.name + '.cache-new')
            shutil.copy2(source, temporary)
            temporary.replace(target)
        key = content_key(inputs)
        for name, value in (('.lkl-cache-key', key + '\n'),
                            ('.lkl-cache-inputs.json', json.dumps(inputs, sort_keys=True, indent=2) + '\n')):
            target = destination / name
            if not target.exists() or target.read_text() != value:
                temporary = target.with_name(target.name + '.new')
                temporary.write_text(value)
                temporary.replace(target)

    def use(self, inputs, destination, build):
        key = content_key(inputs)
        before = time.monotonic()
        with self.locked(key) as entry:
            waited = time.monotonic() - before
            hit = self.valid(entry, inputs)
            if not hit:
                # No incomplete/corrupt result can become a hit. The caller's
                # builder uses this canonical path, never another worktree's O=.
                if entry.exists():
                    shutil.rmtree(entry)
                entry.mkdir()
                build(entry)
                self.complete(entry, inputs)
            self.export(entry, destination, inputs)
            os.utime(entry, None)
        removed = self.prune()
        return dict(kind='lkl_kernel_cache', key=key, hit=hit,
                    lock_wait_seconds=waited, root=str(self.root), evicted=removed)

    def prune(self, max_bytes=None):
        """Evict least-recently-used entries above the budget; never an entry whose key lock is held.

        The key flock is the only in-use signal: it is held for a user's whole build and export. Each victim is
        renamed out of entries/ while its lock is held (atomic: no user can ever observe a half-deleted entry
        under its key) and only then deleted, after every key lock is released.
        """
        budget = self.max_bytes if max_bytes is None else max_bytes
        removed = []
        # Another exporter may run concurrently; eviction never waits on it.
        with (self.root / '.prune.lock').open('a') as lock:
            fcntl.flock(lock, fcntl.LOCK_EX)
            for stale in self.trash.iterdir():        # holders of .prune.lock finish their own trash
                shutil.rmtree(stale, ignore_errors=True)
            with contextlib.ExitStack() as held:
                entries = []
                for entry in self.entries.iterdir():
                    if entry.is_symlink() or not entry.is_dir() or re.fullmatch(r'[0-9a-f]{64}', entry.name) is None:
                        continue
                    try:
                        held.enter_context(self.locked(entry.name, blocking=False))
                    except BlockingIOError:
                        continue          # Active builders may temporarily exceed the cap.
                    try:
                        record = json.loads((entry / 'complete.json').read_text())
                        size = int(record['allocated_bytes'])
                    except (OSError, ValueError, KeyError, TypeError):
                        size = allocated_bytes(entry)
                    entries.append((entry.stat().st_mtime_ns, entry, size))
                total = sum(size for _, _, size in entries)
                for _, entry, size in sorted(entries):
                    if total <= budget:
                        break
                    entry.rename(self.trash / (entry.name + '.' + str(os.getpid())))
                    total -= size
                    removed.append(entry.name)
            for victim in self.trash.iterdir():
                shutil.rmtree(victim)
        return removed


def main():
    import argparse
    parser = argparse.ArgumentParser(description='Operate on the shared LKL kernel cache without racing its users.')
    sub = parser.add_subparsers(dest='command', required=True)
    prune = sub.add_parser('prune', help='evict idle entries (key flock not held) until under the budget; '
                           'the ONLY supported way for an outside tool to delete entries')
    prune.add_argument('--root', type=Path, default=Path.home() / '.cache/lkl-core/kernel-v1')
    prune.add_argument('--max-gb', type=float, default=12, help='budget in GiB; 0 evicts every idle entry')
    args = parser.parse_args()
    removed = KernelCache(args.root, 1).prune(int(args.max_gb * 1024 ** 3))
    print(json.dumps(dict(kind='lkl_kernel_cache_prune', root=str(args.root.resolve()), evicted=removed), sort_keys=True))


if __name__ == '__main__':
    main()
