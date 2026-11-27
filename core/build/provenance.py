"""Deterministic source identity and sealed-manifest build IDs.

The build ID is SHA-256 of compact, sorted-key, ASCII-escaped JSON, excluding
only the top-level build_id/blob_sha256/elf_sha256 fields. Excluding the final
artifact hashes avoids a circular dependency when that ID is embedded in the
blob. The complete artifact hashes are still mandatory and checked separately.
Live-tree stability covers the source scopes used by the core build and its
loader/controller bundle, not HEAD movement, documentation or evidence files.
"""
import argparse
import hashlib
import json
import os
from pathlib import Path
import stat
import subprocess
from layout import ROOT


def sha256(data):
    return hashlib.sha256(data).hexdigest()


def canonical(value):
    return json.dumps(value, sort_keys=True, separators=(',', ':'), ensure_ascii=True).encode('ascii')


def build_id(manifest):
    return sha256(canonical({key: value for key, value in manifest.items()
                            if key not in ('build_id', 'blob_sha256', 'elf_sha256')}))


PRIVATE_MARKER = '.private-source.json'
BUILD_INPUT_SCOPES = ('core', 'kernel', 'kmod', 'tools/lklctl', 'include',
                      'config', 'Makefile', 'core/build/core.mk')
BUILD_INPUT_EXCLUDES = ('**/__pycache__/**', '**/*.pyc', '**/*.pyo',
                        '**/*.orig', '**/*.rej')


def build_input_scopes(root):
    from includes import closure, controller_inputs, controller_roots
    selected, _ = closure(root, controller_inputs(root), controller_roots(root))
    extra = [str(path) for path in selected if not any(
        str(path) == scope or str(path).startswith(scope + '/')
        for scope in BUILD_INPUT_SCOPES)]
    return (*BUILD_INPUT_SCOPES, *extra)


def build_input_path(name, scopes=BUILD_INPUT_SCOPES):
    from fnmatch import fnmatchcase
    path = Path(name)
    if '__pycache__' in path.parts or any(fnmatchcase(name, pattern)
                                         for pattern in BUILD_INPUT_EXCLUDES):
        return False
    return any(name == scope or name.startswith(scope + '/') for scope in scopes)


def input_record(files, scopes=BUILD_INPUT_SCOPES):
    return dict(build_inputs_format='source-scopes-content-v1',
                build_inputs_scopes=list(scopes),
                build_inputs_excludes=list(BUILD_INPUT_EXCLUDES),
                build_inputs_sha256=sha256(canonical(files)),
                build_inputs_files=files)


def same_build_inputs(recorded, current):
    """Keep captured HEAD/dirty evidence, but compare only compiled inputs."""
    if 'build_inputs_sha256' not in recorded or 'build_inputs_sha256' not in current:
        return recorded == current
    fields = ('build_inputs_format', 'build_inputs_scopes',
              'build_inputs_excludes', 'build_inputs_sha256')
    return all(recorded.get(name) == current.get(name) for name in fields)


def snapshot_files(root, scopes, object_format='sha1'):
    """Hash only copied source scopes, never generated top-level build output."""
    files = {}
    for scope in scopes:
        base = root / scope
        paths = [base] if base.is_file() else sorted(base.rglob('*'))
        for path in paths:
            if '__pycache__' in path.parts or path.suffix in ('.pyc', '.pyo'):
                continue
            if path.is_symlink():
                raise ValueError('private source must dereference symlinks: ' + str(path))
            if not path.is_file():
                continue
            data = path.read_bytes()
            git_hash = hashlib.new(object_format)
            git_hash.update(f'blob {len(data)}\0'.encode('ascii'))
            git_hash.update(data)
            files[str(path.relative_to(root))] = dict(
                mode='100755' if path.stat().st_mode & 0o111 else '100644',
                sha256=sha256(data), git_blob=git_hash.hexdigest())
    return files


def source_identity():
    scopes = build_input_scopes(ROOT)
    marker = ROOT / PRIVATE_MARKER
    if marker.is_file():
        saved = json.loads(marker.read_text())
        copied = snapshot_files(ROOT, saved['scopes'], saved['object_format'])
        current = sha256(canonical(copied))
        if current != saved['snapshot_sha256']:
            raise ValueError('private source copy changed during build; take a new snapshot')
        inputs = {name: dict(kind='file', executable=value['mode'] == '100755',
                             sha256=value['sha256'])
                  for name, value in copied.items() if build_input_path(name, scopes)}
        return dict(**input_record(inputs, scopes), git_head=saved['git_head'], dirty=bool(saved['changes']),
                    dirty_sha256=sha256(canonical(saved['changes'])),
                    dirty_digest_format='private-snapshot-changes-v1',
                    snapshot_sha256=current, snapshot_scopes=saved['scopes'],
                    changes_from_head=saved['changes'],
                    lkl_upstream=(ROOT / 'kernel/.upstream').read_text().strip(),
                    lkl_delete_sha256=sha256((ROOT / 'kernel/.delete').read_bytes()))
    environment = dict(os.environ, GIT_OPTIONAL_LOCKS='0')

    def git(*args):
        return subprocess.check_output(['git', '-C', str(ROOT), *args], env=environment)

    head = git('rev-parse', 'HEAD').decode('ascii').strip()
    pathspecs = (*scopes, *(':(exclude)' + pattern for pattern in BUILD_INPUT_EXCLUDES))
    diff = git('diff', '--binary', '--no-ext-diff', '--no-textconv', head, '--', *pathspecs)
    names = set(filter(None, git('ls-files', '--cached', '--others', '--exclude-standard',
                                '-z', '--', *scopes).split(b'\0')))
    untracked_names = set(filter(None, git('ls-files', '--others', '--exclude-standard',
                                          '-z', '--', *scopes).split(b'\0')))
    # Explicit native assets remain inputs even if their fetched directory is ignored.
    external_names = {os.fsencode(scope) for scope in scopes if scope not in BUILD_INPUT_SCOPES}
    untracked_names.update(external_names - names)
    names.update(external_names)
    files, untracked = {}, []
    for raw_name in sorted(names):
        name = os.fsdecode(raw_name)
        if not build_input_path(name, scopes):
            continue
        path = ROOT / name
        try:
            mode = path.lstat().st_mode
        except FileNotFoundError:
            continue                 # A deleted input is absent from the digest.
        if stat.S_ISLNK(mode):
            value = dict(kind='symlink', executable=bool(mode & 0o111),
                         sha256=sha256(os.fsencode(os.readlink(path))),
                         target_sha256=sha256(path.read_bytes()))
        elif stat.S_ISREG(mode):
            value = dict(kind='file', executable=bool(mode & 0o111),
                         sha256=sha256(path.read_bytes()))
        else:
            raise ValueError('unsupported build source input: ' + str(path))
        files[name] = value
        if raw_name in untracked_names:
            untracked.append(dict(path=name, **value))
    dirty = dict(tracked_diff_sha256=sha256(diff), untracked=untracked)
    return dict(**input_record(files, scopes), git_head=head, dirty=bool(diff or untracked),
                dirty_sha256=sha256(canonical(dirty)),
                dirty_digest_format='build-scoped-binary-diff+untracked-v1',
                lkl_upstream=(ROOT / 'kernel/.upstream').read_text().strip(),
                lkl_delete_sha256=sha256((ROOT / 'kernel/.delete').read_bytes()))


def capture(output):
    content = json.dumps(source_identity(), sort_keys=True, indent=2) + '\n'
    output.parent.mkdir(parents=True, exist_ok=True)
    if not output.exists() or output.read_text() != content:
        temporary = output.with_name(output.name + '.new')
        temporary.write_text(content)
        temporary.replace(output)


def metadata(source_input, config, flags, cc, ld, objcopy, core_test):
    source = json.loads(source_input.read_text())
    if not same_build_inputs(source, source_identity()):
        raise ValueError('build inputs changed during build; rebuild from stable inputs')
    command = flags.read_text().strip()
    if not command.startswith(cc + ' '):
        raise ValueError('core compiler does not match the recorded effective flags')
    toolchain = {}
    for name, command_name in (('gcc', cc), ('ld', ld), ('objcopy', objcopy)):
        version = subprocess.check_output([command_name, '--version'], env=dict(os.environ, LC_ALL='C'), text=True)
        toolchain[name] = dict(command=command_name, version=version.strip())
    image_id = os.environ.get('CORE_BUILD_IMAGE_ID')
    if not image_id and Path('/run/.containerenv').exists():
        # Public builds pass the immutable image ID explicitly. A direct native
        # make in a container must not silently claim to be a host build.
        raise ValueError('container image ID missing; use make core-blob (the public wrapper)')
    toolchain['container_image_id'] = image_id
    toolchain['container_image_name'] = os.environ.get('CORE_BUILD_IMAGE_NAME') if image_id else None
    return dict(manifest_version=1, source=source, toolchain=toolchain,
                core_cflags=flags.read_text().strip()[len(cc) + 1:],
                lkl_core_test=int(core_test),
                lkl_config=dict(path='lkl.config', sha256=sha256(config.read_bytes())),
                lkl_kcflags=config.with_name('.lkl-kcflags').read_text(),
                build_id_algorithm='sha256-canonical-json-excluding-build_id-blob_sha256-elf_sha256-v1')


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--capture', type=Path, required=True)
    capture(parser.parse_args().capture)
