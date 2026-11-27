#!/usr/bin/env python3
"""scripts/matrix-ops/prepare.py SHA PAIRDIR PROD_SHA TEST_SHA PROD_MANIFEST_SHA TEST_MANIFEST_SHA : export the immutable source archive for the formal matrix and write the launch-binding receipt (does NOT launch).  The K6 control reference defaults to matrix #5's production pair; MATRIX_K6_REFERENCE_PAIR / _NAME / _COMMIT override it."""
import hashlib, json, os, secrets, subprocess, sys, tarfile, shutil
from datetime import datetime, timezone
from pathlib import Path
REPO = Path(__file__).resolve().parents[2]            # the worktree this script is committed in
PAIR = Path(sys.argv[2])                     # directory holding core/ and core-test/ (each with lkl-core.bin and bundle/)
EXPECT = {'core': sys.argv[3], 'core-test': sys.argv[4]}                     # blob sha256 given by the pair's builder
MANIFEST = {'core': sys.argv[5], 'core-test': sys.argv[6]}                   # manifest sha256
SMOKE = os.environ.get('MATRIX_MODE', 'smoke') != 'full'       # the release smoke (default); MATRIX_MODE=full is the per-gate matrix with K6 (old behaviour)
SLOTS = [int(n) for n in os.environ.get('MATRIX_SLOTS', '4,5').split(',')]
REFERENCE_PAIR = Path(os.environ.get('MATRIX_K6_REFERENCE_PAIR', REPO / 'build/loader8-matrix5-C-20261115-1/source/build/core'))      # matrix #5's production pair (926482c1, commit 4007c8b0): the K6 paired-control reference
REFERENCE_NAME = os.environ.get('MATRIX_K6_REFERENCE_NAME', 'v16.3 matrix #5 production pair 926482c1 (4007c8b0)')
REFERENCE_COMMIT = subprocess.check_output(['git', 'rev-parse', '--verify', os.environ.get('MATRIX_K6_REFERENCE_COMMIT', '4007c8b05') + '^{commit}'], cwd=REPO).decode().strip()
def sha(p):
    h = hashlib.sha256()
    with open(p, 'rb') as f:
        for c in iter(lambda: f.read(1 << 20), b''): h.update(c)
    return h.hexdigest()
def main():
    sha_arg = subprocess.check_output(['git', 'rev-parse', '--verify', sys.argv[1] + '^{commit}'], cwd=REPO).decode().strip()
    stamp = datetime.now(timezone.utc).strftime('%Y%m%dT%H%M%SZ')
    root = Path.home() / '.local/share/lkl-matrix-sources' / f'core-matrix-v16.3-immutable-{sha_arg[:8]}-{secrets.token_urlsafe(6)}'
    src = root / 'source'; root.mkdir(parents=True); src.mkdir()
    archive = root / 'source.tar'
    subprocess.run(['git', 'archive', '--format=tar', '-o', str(archive), sha_arg], cwd=REPO, check=True)
    arch_sha = sha(archive)
    with tarfile.open(archive) as t: t.extractall(src, filter='data')
    blobs = {}
    for name in ('core', 'core-test'):
        dst = src / 'build' / name
        shutil.copytree(PAIR / name, dst, symlinks=True)
        blobs[name] = sha(dst / 'lkl-core.bin')
        assert blobs[name] == EXPECT[name], (name, blobs[name])
        assert sha(dst / 'bundle/manifest.json') == MANIFEST[name], name
    for cur, dirs, files in os.walk(src, topdown=False):       # read-only: the controller must never write into its own source
        for f in files:
            p = Path(cur) / f
            if not p.is_symlink(): p.chmod(p.stat().st_mode & ~0o222)
        Path(cur).chmod(Path(cur).stat().st_mode & ~0o222)
    (src / 'artifacts').mkdir(exist_ok=True); (src / 'artifacts').chmod(0o755)   # nightly ledger only (as v16.2)
    (src / 'artifacts/nightly').mkdir(exist_ok=True); (src / 'artifacts/nightly').chmod(0o755)
    out = REPO / f'artifacts/core-matrix-v16.3-nightly-{sha_arg[:8]}-slots45-{stamp}.json'
    cmd = [sys.executable if False else '/usr/bin/python3', str(src / 'scripts/run-nightly-matrix.py'), '--backend', 'core', '--driver-sha', sha_arg,
           '--pair-name', 'v16.3-kabi11-pagecache', '--blob-pair', str(src / 'build/core'), '--slots', ','.join(map(str, SLOTS))]
    if SMOKE:
        cmd += ['--execute', '--output', str(out)]                      # run-nightly-matrix.py's default: the four-row release smoke, one run, production blob only
    else:
        cmd += ['--full', '--include-production', '--include-k6', '--k6-runs-11', '30', '--k6-runs-110', '30', '--runs', '2',
                '--k6-reference-pair', str(REFERENCE_PAIR), '--k6-reference-name', REFERENCE_NAME, '--k6-reference-source', REFERENCE_COMMIT, '--execute', '--output', str(out)]
    rec = {'schema': 1, 'kind': 'formal_immutable_source_nightly_launch_binding', 'version': 'v16.3', 'state': 'PREPARED_NOT_LAUNCHED_AWAITING_MAIN_APPROVAL',
           'controller_commit': sha_arg, 'native_archive_commit': sha_arg, 'source_root': str(src), 'source_root_archive': str(archive),
           'source_root_archive_sha256': arch_sha, 'source_root_export_exit_status': 0,
           'source_policy': 'Execute only the read-only git archive under HOME, not the changing worktree; GIT_DIR (the repository object directory) is used solely for immutable object exports (git show of the drivers); the sealed blob pair is copied into the archive tree read-only.',
           'git_object_directory': subprocess.check_output(['git', 'rev-parse', '--git-dir'], cwd=REPO).decode().strip(),
           'slots': SLOTS, 'excluded_slots': [n for n in range(1, 7) if n not in SLOTS], 'foreign_guests_allowed': True, 'required_consecutive_runs': 1 if SMOKE else 2, 'rows_per_run': 4 if SMOKE else 185, 'mode': 'smoke' if SMOKE else 'full',
           'rows_breakdown': {'smoke-14': 1, 'smoke-11': 1, 'smoke-11.0': 1, 'smoke-14m': 1} if SMOKE else {'tier 14': 19, 'tier 11': 19, 'tier 11.0': 19, 'tier 14m (memguard)': 4, 'k6 11.4': 30, 'k6 11.0': 30, 'k6 14.4': 2, 'k6 control rows (core-ref)': 62},
           'k6_reference': {'pair': str(REFERENCE_PAIR), 'name': REFERENCE_NAME, 'source_commit': REFERENCE_COMMIT, 'blob_sha256': sha(REFERENCE_PAIR / 'lkl-core.bin')},
           'k6_required_runs_per_matrix': {'11': 30, '11.0': 30, '14': 2}, 'k6_flags': ['--runs', '1', '--run-budget', '900', '--stall-timeout', '120', '--init-timeout', '300'],
           'blob_sha256': blobs, 'manifest_sha256': MANIFEST, 'blob_checksum_verification_exit_status': 0, 'pair_commit_note': 'Loader8 pair built from the driver commit, one pair for 14.4, 11.4 and 11.0 (KABI 11 runtime capability detection)',
           'slot_resets': 'to be recorded at launch (artifacts/slot-owners.json must name the slots)', 'command': cmd, 'index': str(out), 'controller_started': False}
    rp = REPO / f'artifacts/core-matrix-v16.3-nightly-launch-{sha_arg[:8]}-{stamp}.json'
    rp.write_text(json.dumps(rec, indent=2) + '\n')
    print(rp); print(root)
main()
