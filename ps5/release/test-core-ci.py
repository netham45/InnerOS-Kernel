#!/usr/bin/env python3
"""Run host tests on the published snapshot, not the developer worktree."""
import importlib
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]
SKIP = {
    'bsd_iface_inventory_host': 'needs artifacts/ interface inventories, baseline history, native proofs and FreeBSD source',
    'ps5_bindings_host': 'imports the interface inventory from artifacts/',
    'ps5_run1_catalog_host': 'both test classes need the artifacts/ interface inventory to generate the catalog',
    'core_snap_ext_user_prefix_host': 'requires ABI revisions from kernel-lkl history, not the snapshot history',
    'ps5_blob_exec_host': 'requires the standalone module loader and dedicated PS5_HOST_TEST blobs',
    'ps5_bfs_map_limit_host': "needs Sony's kernel images, which never go to GitHub",
    'ps5_bfs_sync_sig_host': "needs Sony's kernel images, which never go to GitHub",
    'ps5_loader_fini_retry_host': 'requires module-loader source; run by the tests.yml loader job',
    'ps5_loader_auto_host': 'requires module-loader source; run by loader.yml',
    'ps5_loader_hold_host': 'requires module-loader source; run by loader.yml',
    'ps5_loader_localsync_host': 'requires module-loader source; run by loader.yml',
    'ps5_loader_launch_host': 'requires module-loader source; run by the tests.yml loader job',
    'ps5_loader_update_host': 'requires module-loader source and the released kernels in git; run by loader.yml',
    'ps5_loader_layout_reload_host': 'requires module-loader source; run by the tests.yml loader job',
    'ps5_loader_pad_host': 'requires module-loader source; run by loader.yml',
    'ps5_loader_soft_host': 'requires module-loader source; run by loader.yml',
}
ARTIFACT_CASES = {
    'bsd_iface_drain_host': ('IfaceDrainHost.test_stuck_job_fails_run_and_names_unexecuted_remainder',),
    'bsd_ifacetest_host': (
        'IfaceTestHost.test_inventory_names_and_categories',
        'IfaceTestHost.test_offset_and_inline_examples_have_mock_coverage',
        'IfaceTestHost.test_affinity_cases_require_real_native_execution',
    ),
    'core_prepared_host': ('PreparedTests.test_manifest_matches_documented_sha',),
    'ps5_iface_gateway_host': ('PS5GatewayTest', 'LedgerResumeTest'),
}


def portable_unittests(name, excluded, reason):
    loader = unittest.TestLoader()
    module = importlib.import_module(name)
    tests = unittest.TestSuite()
    for group in loader.loadTestsFromModule(module):
        for test in group:
            case = test.id().removeprefix(name + '.')
            if case in excluded or case.split('.', 1)[0] in excluded:
                print(f'SKIP {test.id()}: {reason}', flush=True)
            else:
                tests.addTest(test)
    return unittest.TextTestRunner().run(tests).wasSuccessful()


def with_test_ssh_key(test):
    # These host test doubles resolve an SSH identity path without using SSH.
    with tempfile.TemporaryDirectory(prefix='inneros-ci-ssh-') as temporary:
        key = str(Path(temporary) / 'key')
        subprocess.run(['ssh-keygen', '-q', '-t', 'ed25519', '-N', '', '-f', key], check=True)
        return subprocess.run([sys.executable, str(test)],
                              env=dict(os.environ, KVM_KMOD_KEY=key)).returncode == 0


def main():
    os.chdir(ROOT)
    sys.path.insert(0, str(ROOT / 'tests'))
    Path('build/ps5core-work').mkdir(parents=True, exist_ok=True)
    failures = []
    args = sys.argv[1:]
    shard, shards = 1, 1
    if args[:1] == ['--shard']:     # --shard I/N: every Nth test of the list, so that N machines share the suite
        shard, shards = map(int, args[1].split('/'))
        args = args[2:]
    tests = [Path(path) for path in args] or sorted(Path('tests').glob('*_host.py'))
    tests = tests[shard - 1::shards]
    for test in tests:
        name = test.stem
        if name in SKIP:
            print(f'SKIP {test}: {SKIP[name]}', flush=True)
            continue
        if name.endswith('_uml_host'):
            print(f'SKIP {test}: boots a User-Mode Linux build; run by the tests.yml uml job', flush=True)
            continue
        if name in ('core_blob_closure_host', 'ps5_blob_pack_host'):
            print(f'DEFER {test}: run on the newly built blob', flush=True)
            continue
        if name == 'hostops_watch_host':
            print(f'SKIP {test} retained-matrix case: artifacts/ is absent; the synthetic cases still run', flush=True)
        print(f'RUN {test}', flush=True)
        if name in ARTIFACT_CASES:
            ok = portable_unittests(name, ARTIFACT_CASES[name], 'requires artifacts/ evidence')
        elif name == 'ps5_loader_deploy_host':
            ok = portable_unittests(name, ('LoaderRunHost',), 'requires module-loader source; run by loader.yml')
        elif name in ('core_k6_driver_host', 'retained_probe_consumers_host'):
            ok = with_test_ssh_key(test)
        else:
            args = ['--core'] if name == 'ps5_freebsd_objdiff_host' else []
            ok = subprocess.run([sys.executable, str(test), *args]).returncode == 0
        if not ok:
            failures.append(str(test))
    if failures:
        print('Failed host tests: ' + ', '.join(failures), file=sys.stderr)
    return bool(failures)


if __name__ == '__main__':
    sys.exit(main())
