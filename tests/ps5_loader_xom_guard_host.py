#!/usr/bin/env python3
"""Stage the release loader (patch chain incl. 9c-xom-guard) and run the XOM guard against a fake kernel (tests/ps5_loader_xom_guard_host.c).  Also checks, on the staged source, that the guard sits
before the first text read: after profile-preflight-end and before stock-preflight-begin, that the diagnostic getpid read is gated, and that no new loader status collides with the existing ones."""
import importlib.util
import json
import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[1]


def run(*command, **kwargs):
    subprocess.run([str(x) for x in command], cwd=ROOT, check=True, **kwargs)


def main():
    spec = importlib.util.spec_from_file_location('build_module_loader', ROOT / 'ps5/build_module_loader.py')
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    release = json.loads((ROOT / 'ps5/release/loader.json').read_text())
    assert '9c-xom-guard' in release['patches'] and release['patches'].index('9c-xom-guard') > release['patches'].index('9b-fw-table')
    loader_source = Path.home() / 'inneros/InnerOS-Loader'
    if not loader_source.is_dir():
        print(f'SKIP loader source unavailable: {loader_source}')
        return
    names = sorted(['00-build-knobs', *release['patches']])
    with tempfile.TemporaryDirectory(prefix='xom-guard-host-', dir=str(ROOT / 'build') if (ROOT / 'build').is_dir() else None) as tmp:
        tmp = Path(tmp)
        source, _ = module.stage_source(loader_source, tmp, names)
        module.apply_patches(source, names)
        main_c = (source / 'phase3_runtime1060.c').read_text()
        guard = main_c.index('loader_xom_guard(client)')
        assert main_c.index('profile-preflight-end') < guard < main_c.index('stock-preflight-begin')
        assert 'if(!diag_rc&&fn&&loader_xom_text_ok(fn)){' in main_c
        first_text_read = min(i for i in (main_c.index('diag-getpid-text-read-begin'), main_c.index('p3_stock_preflight(client)')) if i)
        assert guard < first_text_read
        assert len(re.findall(r'status=xom', main_c)) == 1
        assert not re.search(r'status=7[56]\b', main_c.replace('status=xom', ''))      # 75 and 76 are produced only by the guard
        golden = tmp / 'golden.bin'
        run(sys.executable, ROOT / 'tools/ps5-fw-table-gen.py', '--check', '--golden-table', golden)
        binary = tmp / 'xom-guard-host'
        run(os.environ.get('CC', 'cc'), '-std=gnu11', '-D_GNU_SOURCE', '-Wall', '-Wextra', '-Werror', '-Wno-unused-function', '-I' + str(ROOT / 'tests/ps5_loader_fake_sdk'), '-I' + str(source), '-I' + str(source / 'include'),
            ROOT / 'tests/ps5_loader_xom_guard_host.c', source / 'firmware_profile1060.c', source / 'kdlsym.c', '-o', binary)
        run(binary, env={**os.environ, 'PS5_FW_GOLDEN_TABLE': str(golden)})


if __name__ == '__main__':
    main()
