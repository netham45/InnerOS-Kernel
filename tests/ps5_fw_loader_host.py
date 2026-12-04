#!/usr/bin/env python3
"""Stage the release loader, then exercise its real cache/profile code on a fake kernel."""
import hashlib
import importlib.util
import json
from pathlib import Path
import re
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[1]
BUILDER = ROOT / 'ps5/build_module_loader.py'


def run(*command, **kwargs):
    subprocess.run([str(x) for x in command], cwd=ROOT, check=True, **kwargs)


def version(path, name):
    match = re.search(r'^#define ' + name + r'\s+(\d+)u$', path.read_text(), re.M)
    assert match, (path, name)
    return int(match.group(1))


def main():
    spec = importlib.util.spec_from_file_location('build_module_loader', BUILDER)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    release = json.loads((ROOT / 'ps5/release/loader.json').read_text())
    assert release['patches'][-1] == '9b-fw-table'
    with tempfile.TemporaryDirectory(prefix='fw-cutover-loader-host-', dir=ROOT / 'build') as tmp:
        tmp = Path(tmp)
        source, _ = module.stage_source(Path.home() / 'inneros/InnerOS-Loader', tmp,
                                        ['00-build-knobs', *release['patches']])
        module.apply_patches(source, ['00-build-knobs', *release['patches']])
        header = (source / 'include/ml_lib.h').read_text()
        library = (source / 'ml_lib1060.c').read_text()
        assert 'uint64_t ml_fw_table_kernel(void);' in header
        accessor = library.split('uint64_t ml_fw_table_kernel(void)', 1)[1].split('uint64_t ml_dispatch(', 1)[0]
        for required in ('!g_ml.attached', 'g.state_address + PHASE3_FW_SLOT',
                         'address < 0xffff800000000000ULL', '(address & 7)',
                         'kernel_copyout(address + off, verify, n)',
                         'memcmp(g_loader_fw_table_owned + off, verify, n)',
                         'return address;'):
            assert required in accessor, required
        golden = tmp / 'golden.bin'
        run(sys.executable, ROOT / 'tools/ps5-fw-table-gen.py', '--check', '--golden-table', golden)
        run('make', '-C', source, 'host-smoke', env=__import__('os').environ |
            {'PS5_FW_GOLDEN_TABLE': str(golden)})
        fake = tmp / 'ps5-fw-loader-host'
        run('cc', '-std=c11', '-Wall', '-Wextra', '-Werror', '-I' + str(ROOT / 'tests/ps5_loader_fake_sdk'),
            '-I' + str(source), '-I' + str(source / 'include'),
            '-DPHASE3_FW_CACHE_DIR="' + str(tmp / 'fw') + '"',
            ROOT / 'tests/ps5_fw_loader_host.c', source / 'loader_fw_table.c',
            source / 'firmware_profile1060.c', source / 'kdlsym.c', '-o', fake)
        locator = tmp / 'ps5-fw-loader-locator-host'
        run('cc', '-std=gnu11', '-D_GNU_SOURCE', '-Wall', '-Wextra', '-Werror',
            '-I' + str(ROOT / 'tests/ps5_loader_fake_sdk'),
            '-I' + str(source), '-I' + str(source / 'include'),
            '-DPHASE3_FW_LOCATOR_PATH="' + str(tmp / 'module.locator') + '"',
            ROOT / 'tests/ps5_fw_loader_locator_host.c',
            source / 'phase2_router1060.c', '-o', locator)
        run(locator)
        ids = re.search(r'^#define PS5_FW_ID_SET_SHA256 "([a-f0-9]{64})"$',
                        (ROOT / 'core/target/ps5/ps5_fw_ids.h').read_text(), re.M).group(1)
        values = {r['id']: r['value'] for r in json.loads((ROOT / 'ps5/fw/registry.json').read_text())['records']}
        identity = {'firmware': 0x10600006, 'soc_id': 0x840f80,
                    'build': 'r222754/releases/10.60 Jan 16 2025 02:17:16',
                    'masked_text_sha256': '0' * 64, 'recipes_sha256': '1' * 64,
                    'id_set_sha256': ids, 'table_schema': 1,
                    'kimports_version': version(ROOT / 'core/include/lkl_kimports.h', 'LKL_KIMPORTS_VERSION'),
                    'kabi_version': version(ROOT / 'core/include/lkl_kabi.h', 'LKL_KABI_VERSION')}
        cache_dir = tmp / 'fw'
        cache_dir.mkdir()
        run(fake, 'absent')
        for case in ('valid', 'not-verified', 'wrong-id-set', 'wrong-build', 'wrong-kernel-build', 'wrong-soc'):
            entry_identity = dict(identity)
            if case == 'wrong-id-set':
                entry_identity['id_set_sha256'] = 'f' * 64
            if case == 'wrong-build':
                entry_identity['build'] = 'r222754/releases/10.61 Jan 16 2025 02:17:16'
            if case == 'wrong-soc':
                entry_identity['soc_id'] += 1
            canonical = json.dumps(entry_identity, separators=(',', ':')).encode()
            key = hashlib.sha256(canonical).hexdigest()
            path = cache_dir / (key + '.json')
            path.write_text(json.dumps({'schema': 1, 'key': key,
                'identity': entry_identity,
                'state': 'discovered' if case == 'not-verified' else 'verified',
                'values': values}, separators=(',', ':')))
            run(fake, case)
            path.unlink()
    print('ps5-fw-loader-host: all cases PASS')


if __name__ == '__main__':
    main()
