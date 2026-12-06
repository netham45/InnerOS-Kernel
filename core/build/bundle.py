"""Keep the exact loader/controller ABI inputs beside each packed blob."""
import json
from pathlib import Path
import shutil
from layout import ROOT, layout
from provenance import build_id, sha256, source_identity, same_build_inputs
from includes import closure, controller_roots, controller_inputs


def include_roots(root):
    return controller_roots(root) + ['core/target/ps5']


def snapshot(output, elf_path, blob, contract, provenance, config):
    destination = output.parent / 'bundle'
    temporary = output.parent / '.bundle.new'
    if temporary.exists():
        shutil.rmtree(temporary)
    temporary.mkdir()
    roots = include_roots(ROOT)
    entries = sorted(path.relative_to(ROOT) for path in (ROOT / 'core/include').glob('*.h'))
    entries += controller_inputs(ROOT)
    selected, system_headers = closure(ROOT, entries, roots)
    paths = [ROOT / path for path in selected]
    hashes = {}
    for path in paths:
        relative = path.relative_to(ROOT)
        target = temporary / relative
        target.parent.mkdir(parents=True, exist_ok=True)
        shutil.copyfile(path, target)
        hashes[str(relative)] = sha256(target.read_bytes())
    frozen = layout(include_dir=temporary / 'core/include')
    for key in ('LKL_CORE_ABI_VERSION', 'LKL_KIMPORTS_VERSION', 'LKL_KABI_VERSION',
                'header_size', 'sizeof_imports', 'sizeof_kabi'):
        if frozen[key] != contract[key]:
            raise ValueError('ABI headers changed during packing; rebuild from stable inputs')
    shutil.copyfile(config, temporary / 'lkl.config')
    hashes['lkl.config'] = sha256((temporary / 'lkl.config').read_bytes())
    manifest = dict(provenance, blob=output.name,
                    core_version=contract['LKL_CORE_ABI_VERSION'][0],
                    kimports_version=contract['LKL_KIMPORTS_VERSION'][0],
                    kabi_version=contract['LKL_KABI_VERSION'][0], files=hashes,
                    include_roots=roots, include_entries=[str(path) for path in entries],
                    system_headers=system_headers)
    offset, size = contract['build_id']
    if size != 32:
        raise ValueError('unsupported build_id header slot size')
    blob[offset:offset + size] = bytes(size)
    # Also bind the identity to exact generated code, not just build inputs.
    manifest['blob_unstamped_sha256'] = sha256(blob)
    manifest['build_id'] = build_id(manifest)
    blob[offset:offset + size] = bytes.fromhex(manifest['build_id'])
    manifest['blob_sha256'] = sha256(blob)
    manifest['elf_sha256'] = sha256(elf_path.read_bytes())
    if not same_build_inputs(provenance['source'], source_identity()):
        raise ValueError('build inputs changed while sealing bundle; rebuild from stable inputs')
    (temporary / 'manifest.json').write_text(json.dumps(manifest, sort_keys=True, indent=2) + '\n')
    if destination.exists():
        shutil.rmtree(destination)
    temporary.rename(destination)


def validate_snapshot(blob_path, elf_path, contract):
    """Verify the sealed bundle, including its self-reference normalization."""
    destination = blob_path.parent / 'bundle'
    manifest = json.loads((destination / 'manifest.json').read_text())
    required = ('manifest_version', 'source', 'toolchain', 'core_cflags',
                'lkl_core_test', 'lkl_config', 'build_id_algorithm', 'files',
                'build_id', 'blob_sha256', 'elf_sha256', 'blob_unstamped_sha256',
                'include_roots', 'include_entries', 'system_headers')
    missing = [name for name in required if name not in manifest]
    if missing:
        return ['manifest missing provenance fields: ' + ', '.join(missing)]
    errors = []
    if manifest['manifest_version'] != 1:
        errors.append('unsupported provenance manifest version')
    if manifest['build_id_algorithm'] != 'sha256-canonical-json-excluding-build_id-blob_sha256-elf_sha256-v1':
        errors.append('unsupported manifest build ID algorithm')
    for field in ('git_head', 'dirty', 'dirty_sha256', 'dirty_digest_format',
                  'lkl_upstream', 'lkl_delete_sha256'):
        if field not in manifest['source']:
            errors.append('manifest source missing ' + field)
    for tool in ('gcc', 'ld', 'objcopy'):
        if not manifest['toolchain'].get(tool, {}).get('version'):
            errors.append('manifest toolchain missing ' + tool + ' version')
    if 'container_image_id' not in manifest['toolchain']:
        errors.append('manifest toolchain missing container image identity')
    if not manifest['core_cflags']:
        errors.append('manifest missing effective CORE_CFLAGS')
    if manifest['build_id'] != build_id(manifest):
        errors.append('manifest build ID digest mismatch')
    blob = blob_path.read_bytes()
    if manifest.get('blob') != blob_path.name or manifest['blob_sha256'] != sha256(blob):
        errors.append('manifest blob identity/hash mismatch')
    if manifest['elf_sha256'] != sha256(elf_path.read_bytes()):
        errors.append('manifest ELF hash mismatch')
    offset, size = contract['build_id']
    if blob[offset:offset + size].hex() != manifest['build_id']:
        errors.append('embedded build ID does not match manifest')
    unstamped = bytearray(blob)
    unstamped[offset:offset + size] = bytes(size)
    if manifest['blob_unstamped_sha256'] != sha256(unstamped):
        errors.append('manifest unstamped blob hash mismatch')
    flags_off, flags_size = contract['flags']
    flags = int.from_bytes(blob[flags_off:flags_off + flags_size], 'little')
    if manifest['lkl_core_test'] not in (0, 1) or manifest['lkl_core_test'] != bool(flags & contract['LKL_BLOB_F_CORE_TEST'][0]):
        errors.append('manifest LKL_CORE_TEST does not match blob flags')
    for relative, expected in manifest['files'].items():
        path = (destination / relative).resolve()
        if not path.is_relative_to(destination.resolve()):
            errors.append('manifest bundle path escapes bundle: ' + relative)
        elif not path.is_file() or sha256(path.read_bytes()) != expected:
            errors.append('manifest bundle file hash mismatch: ' + relative)
    config = manifest['lkl_config']
    if config != dict(path='lkl.config', sha256=manifest['files'].get('lkl.config')):
        errors.append('manifest effective configuration identity mismatch')
    if config.get('path') == 'lkl.config':
        content = (destination / 'lkl.config').read_bytes()
        if sha256(content) != config.get('sha256') or b'CONFIG_LKL_HOST_FREEBSD_KERNEL=y\n' not in content:
            errors.append('manifest effective LKL configuration mismatch')
    for field, key in (('core_version', 'LKL_CORE_ABI_VERSION'),
                       ('kimports_version', 'LKL_KIMPORTS_VERSION'),
                       ('kabi_version', 'LKL_KABI_VERSION')):
        if manifest.get(field) != contract[key][0]:
            errors.append('manifest ABI version mismatch: ' + field)
    for path in controller_inputs(destination):
        if str(path) not in manifest['files']:
            errors.append('unsealed native controller build input: ' + str(path))
    if include_roots(destination) != manifest['include_roots']:
        errors.append('native controller include roots do not match sealed Makefile')
    selected, system_headers = closure(destination, manifest['include_entries'],
                                       manifest['include_roots'], manifest['system_headers'])
    for path in selected:
        if str(path) not in manifest['files']:
            errors.append('unsealed transitive project include: ' + str(path))
    return errors
