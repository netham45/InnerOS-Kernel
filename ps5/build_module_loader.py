#!/usr/bin/env python3
"""Build `module_loader.elf` from the recorded standalone loader copy plus this repository's patches.

The user's loader tree (default ~/inneros/InnerOS-Loader) is NEVER modified: its source files are verified against
`ps5/loader-patches/loader.lock.json`, copied to `build/ps5loader-<label>/src`, patched there with
`ps5/loader-patches/standalone-*.patch` and built with the pinned PS5 payload SDK (ps5/sdk.lock.json).

Toolchains:
  sdk-host   (default) the SDK's wrappers over the host clang-18/lld-18: the toolchain that produced the user's
             console-proven ELF (its .text/.rodata/.data are byte-identical to an unpatched build here).
  container  the project's podman image via ps5/env/run (clang 23.1.1): different code generation, NOT the proven one.

Knobs are default off. A patch may be applied with its knob off (the ELF sections then equal the unpatched build;
checked with --compare-sections). The receipt (receipt.json) records everything that defines the source state.
"""
import argparse
import hashlib
import json
import os
from pathlib import Path
import shutil
import struct
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[1]
PATCHES = ROOT / 'ps5/loader-patches'
LOCK = PATCHES / 'loader.lock.json'
DEFAULT_SOURCE = Path.home() / 'inneros' / 'InnerOS-Loader'
PATCH_FILES = {
    '00-build-knobs': 'standalone-00-build-knobs.patch',
    '10-ack-channel': 'standalone-10-ack-channel.patch',
    '20-iface-test-mode': 'standalone-20-iface-test-mode.patch',
    '30-segment-permissions': 'standalone-30-segment-permissions.patch',
    '40-core-mode': 'standalone-40-core-mode.patch',
    '50-klog-capture': 'standalone-50-klog-capture.patch',
    '60-reinit': 'standalone-60-reinit.patch',
    '70-session-mode': 'standalone-70-session-mode.patch',
    '80-session-loop': 'standalone-80-session-loop.patch',
    '89-ml-lib': 'standalone-89-ml-lib.patch',
    '90-cfi-diag': 'standalone-90-cfi-diag.patch',
    '93-bootstrap-harden': 'standalone-93-bootstrap-harden.patch',
    '94-prev-ring': 'standalone-94-prev-ring.patch',
    '95-unquarantine': 'standalone-95-unquarantine.patch',
    '97-sync-before-marker': 'standalone-97-sync-before-marker.patch',
    '98-core-stage3': 'standalone-98-core-stage3.patch',
    '99-session-syscall': 'standalone-99-session-syscall.patch',
    '99z-fresh-path-acks': 'standalone-99z-fresh-path-acks.patch',
    '96-dead-attachment': 'standalone-96-dead-attachment.patch',
    '99y-temp-route-trace': 'standalone-99y-temp-route-trace.patch',
    '92-sync-pmap-arg': 'standalone-92-sync-pmap-arg.patch',
    '99h-reinit-hold': 'standalone-99h-reinit-hold.patch',          # applies AFTER 99y (same file)
    '99zs-reinit-soft': 'standalone-99zs-reinit-soft.patch',        # sorts after 99y/99z, before 99zz
    '99zsr-fini-retry': 'standalone-99zsr-fini-retry.patch',        # after 99zs (both FINI call sites), needs 60-reinit
    '99zt-reinit-auto': 'standalone-99zt-reinit-auto.patch',    # reads core booted before HOLD; SOFT follows
    '99zzz-layout-pad': 'standalone-99zzz-layout-pad.patch',        # after 99zz (it edits the gate 99zz adds)
    '99zzzz-layout-reload': 'standalone-99zzzz-layout-reload.patch',  # after local-sync and layout-pad
    '99zz-local-sync': 'standalone-99zz-local-sync.patch',          # patches apply in sorted-name order: this one LAST (after 92, 96, 99y, 99z: same files and functions)
    '9a-drop-dead-kdlsym': 'standalone-9a-drop-dead-kdlsym.patch',
    '9b-fw-table': 'standalone-9b-fw-table.patch',
    '9c-xom-guard': 'standalone-9c-xom-guard.patch',                # applies AFTER 9b and 99z (it edits their preflight and diagnostic read)
    '9d-old-core': 'standalone-9d-old-core.patch',                  # after 9c: an old core is stopped with its own table, or left aside for a new one
    '9e-old-core-free': 'standalone-9e-old-core-free.patch',        # after 9d: a core left aside gives its memory back once it has stopped
    '9f-living-app': 'standalone-9f-living-app.patch',              # after 9e: orders come from this PS5 only, and a running app keeps its core and its disks
}
RELEASE_CFLAGS = ('-O2', '-g0', '-DNDEBUG')
KNOBS = {  # knob -> (required patch, extra cflags)
    'PHASE3_ACK_CHANNEL': ('10-ack-channel', []),
    'PHASE3_IFACE_MODE': ('20-iface-test-mode', ['-pthread', '-I' + str(ROOT / 'ps5')]),
    # Bootstrap hardening (docs: ps5/open-issue-bootstrap-repeat-freeze.md): real kernel_pmap argument for the all-core invalidation routine, skip stores that change nothing.
    'PHASE3_BOOTSTRAP_HARDEN': ('93-bootstrap-harden', []),
    # Root cause of the bootstrap/permission-sync freezes (ps5/open-issue-bootstrap-repeat-freeze.md): the temporary-route handlers call pmap_invalidate_all with rdi = td; pass kernel_pmap.
    'PHASE3_SYNC_PMAP': ('92-sync-pmap-arg', []),
    'PHASE3_SEGMENT_PERMISSIONS': ('30-segment-permissions', []),
    # Re-enables THREAD owners, +CLONE/+FAULT/+REENTER modes (pthreads, user mmap fault sibling): banned for run 1.
    'PHASE3_IFACE_CALLBACKS': ('20-iface-test-mode', []),
    # Core run: staged 504 call + read-only log-ring read-out over the ack channel (value form: PHASE3_CORE_STAGE=N).
    'PHASE3_CORE_MODE': ('40-core-mode', []),
    'PHASE3_CORE_STAGE': ('40-core-mode', []),
    # Bounded /dev/klog read before and after the run, sent over the ack channel (Sony /dev/klog semantics unproven).
    'PHASE3_KLOG_CAPTURE': ('50-klog-capture', []),
    # Re-init without reboot: FINI (504 op 3), drain, restore leaves, overwrite the pinned block, re-run. The first run
    # of a boot must use a REINIT build too (routers and context carry the FINI op).
    'PHASE3_REINIT': ('60-reinit', []),
    # One ELF for a whole boot: per-run mode (interface module | core stage N | plain hello) read from a digest-bound
    # config file; includes the interface mode, so it replaces patch 20 (never combined with PHASE3_IFACE_MODE).
    'PHASE3_SESSION_MODE': ('70-session-mode', ['-pthread', '-I' + str(ROOT / 'ps5')]),
    # One loader process for a whole boot: ONE bootstrap (PTE writes + all-core sync), modules re-init'ed in the same process.
    # (a resident loop loader waits up to 15 minutes for the next step's collector instead of the stock 150 s)
    # The resident loop loader waits for the NEXT step's collector for this long after each step, then exits (loader_ack_open status 20, the loop ends): 15 min (900000) made the resident loader vanish
    # between two console sessions (g23 m3ax: the step was uploaded 30 min after the previous one, `session loop loader not resident`). 12 h: the loader is the system host's resident helper.
    'PHASE3_SESSION_LOOP': ('80-session-loop', ['-DLOADER_ACK_ACCEPT_MS=43200000']),
    # Re-arm trace (wedge #3, docs/PS5_FIRST_CORE_RUN.md): ack markers only (loader-clock with the console's monotonic ns + per-boot re-arm ordinal; temp-syscall-begin/return around every temporary
    # route handler call of the re-init).  The heartbeat adds a thread sending temp-hb every ~1 ms while the syscall is outstanding: a separate knob because it changes the concurrency of that window.
    'PHASE3_TEMP_TRACE': ('99y-temp-route-trace', []),
    'PHASE3_TEMP_HEARTBEAT': ('99y-temp-route-trace', ['-pthread']),
    # Same blob already installed and ACTIVE (after the dead-attachment recovery when a previous loader died attached): report the router/module/attachment state read-only and return success
    # WITHOUT any FINI, landing/leaf write, temporary route, sync or bootstrap (docs/PS5_FIRST_CORE_RUN.md 'Resuming a module without a loader').  HOLD_ONLY refuses instead of re-initing.
    'PHASE3_REINIT_HOLD': ('99h-reinit-hold', []),
    'PHASE3_REINIT_HOLD_ONLY': ('99h-reinit-hold', []),
    # Pin the loader thread for ordinary publishes and flush that CPU locally instead of using Sony's
    # unbounded all-CPU visibility routines. Reloads that change NX/X roles additionally invalidate
    # affected kernel-pmap leaves across CPUs using the production projection-revoke primitive.
    'PHASE3_LOCAL_SYNC': ('99zz-local-sync', []),
    # Pad rule of the local sync's layout gate: zero padding pages that are NX in the installed layout and X in the new segment map keep their NX leaf (never flipped), so a re-arm across a code-region
    # growth of a blob that does not put real code on those pages passes the gate (docs/PS5_FIRST_CORE_RUN.md 'Layout pad').
    'PHASE3_LAYOUT_PAD': ('99zzz-layout-pad', []),
    # SOFT same-blob re-init (a core that has booted can only be made bootable again by a new INIT from the blob's initial data): FINI, drain, rewrite ONLY the writable data segments through their
    # present+writable+NX leaves, reset the module to PREPARED, normal attached INIT + stage: no landing/leaf write, no temporary route, no sync, no bootstrap (docs/PS5_FIRST_CORE_RUN.md).
    # SOFT_ONLY refuses a different blob instead of taking the normal re-arm.
    'PHASE3_REINIT_SOFT': ('99zs-reinit-soft', []),
    'PHASE3_REINIT_SOFT_ONLY': ('99zs-reinit-soft', []),
    'PHASE3_REINIT_AUTO': ('99zt-reinit-auto', []),
}
KNOB_NEEDS = {'PHASE3_IFACE_MODE': ['PHASE3_ACK_CHANNEL'], 'PHASE3_IFACE_CALLBACKS': ['PHASE3_IFACE_MODE'],
              'PHASE3_CORE_MODE': ['PHASE3_ACK_CHANNEL'], 'PHASE3_CORE_STAGE': ['PHASE3_CORE_MODE'],
              'PHASE3_KLOG_CAPTURE': ['PHASE3_ACK_CHANNEL'], 'PHASE3_REINIT': ['PHASE3_ACK_CHANNEL'],
              'PHASE3_SESSION_MODE': ['PHASE3_ACK_CHANNEL', 'PHASE3_CORE_MODE', 'PHASE3_REINIT'],
              'PHASE3_SESSION_LOOP': ['PHASE3_SESSION_MODE'],
              'PHASE3_TEMP_TRACE': ['PHASE3_REINIT'], 'PHASE3_TEMP_HEARTBEAT': ['PHASE3_TEMP_TRACE'],
              'PHASE3_REINIT_HOLD': ['PHASE3_REINIT'], 'PHASE3_REINIT_HOLD_ONLY': ['PHASE3_REINIT_HOLD'],
              'PHASE3_LOCAL_SYNC': ['PHASE3_REINIT', 'PHASE3_SYNC_PMAP'],
              'PHASE3_LAYOUT_PAD': ['PHASE3_LOCAL_SYNC', 'PHASE3_SEGMENT_PERMISSIONS'],
              'PHASE3_REINIT_SOFT': ['PHASE3_REINIT'], 'PHASE3_REINIT_SOFT_ONLY': ['PHASE3_REINIT_SOFT'],
              'PHASE3_REINIT_AUTO': ['PHASE3_REINIT_HOLD', 'PHASE3_REINIT_SOFT', 'PHASE3_CORE_MODE']}
# Repository files an enabled knob compiles in (part of the source state).
_IFACE_INPUTS = ['ps5/iface_runtime_mode.h', 'ps5/iface/runtime_register_witness.h',
                 'ps5/iface/runtime_witness_user.h', 'ps5/iface/runtime_witness.h',
                 'ps5/iface/runtime/clone_extension.h', 'ps5/iface/runtime/callback_wait.h']
KNOB_INPUTS = {'PHASE3_IFACE_MODE': _IFACE_INPUTS, 'PHASE3_SESSION_MODE': _IFACE_INPUTS}
FW_TABLE_INPUTS = (
    'ps5/fw/table/ps5_fw_table.h', 'ps5/fw/table/ps5_fw_table_build.c',
    'core/target/ps5/ps5_fw_ids.h',
    'core/include/lkl_kimports.h', 'core/include/lkl_kabi.h',
    'core/include/lkl_core_abi.h',
)
SECTIONS = ('.text', '.rodata', '.data', '.data.rel.ro', '.dynstr', '.dynsym', '.rela.dyn')


def sha256(data):
    return hashlib.sha256(data).hexdigest()


def sections(path):
    """SHA-256 of selected sections of a little-endian ELF64 (no external tools)."""
    data = Path(path).read_bytes()
    if data[:4] != b'\x7fELF' or data[4] != 2 or data[5] != 1:
        raise ValueError(f'{path} is not a little-endian ELF64')
    shoff, = struct.unpack_from('<Q', data, 0x28)
    shentsize, shnum, shstrndx = struct.unpack_from('<HHH', data, 0x3a)

    def header(i):
        return struct.unpack_from('<IIQQQQIIQQ', data, shoff + i * shentsize)

    names = header(shstrndx)
    strtab = data[names[4]:names[4] + names[5]]
    out = {}
    for i in range(shnum):
        name_off, kind, _flags, _addr, offset, size = header(i)[:6]
        name = strtab[name_off:strtab.index(b'\0', name_off)].decode()
        if name in SECTIONS and kind != 8:  # not NOBITS
            out[name] = sha256(data[offset:offset + size])
    return out


def find_sdk():
    explicit = os.environ.get('LKLFB_PS5_SDK')
    candidates = [Path(explicit)] if explicit else [ROOT / '.sdk']
    if not explicit:
        listing = subprocess.run(['git', '-C', str(ROOT), 'worktree', 'list', '--porcelain'],
                                 capture_output=True, text=True).stdout
        tree = None
        for line in listing.splitlines():
            if line.startswith('worktree '):
                tree = line[9:]
            if line == 'branch refs/heads/main' and tree:
                candidates.append(Path(tree) / '.sdk')
    pin = json.loads((ROOT / 'ps5/sdk.lock.json').read_text())
    for sdk in candidates:
        marker = sdk / '.ps5-sdk-sha256'
        if marker.is_file():
            if marker.read_text().strip() != pin['sha256']:
                raise SystemExit(f'SDK {sdk} does not match ps5/sdk.lock.json {pin["sha256"]}')
            return sdk, pin
    raise SystemExit('no pinned PS5 SDK found (set LKLFB_PS5_SDK or run ps5/install-sdk.sh)')


def lock_files(source):
    sums = (source / 'SHA256SUMS').read_text()
    listed = {}
    for line in sums.splitlines():
        digest, name = line.split(None, 1)
        listed[name.strip().lstrip('*')] = digest
    return sums, listed


def write_lock(source):
    sums, listed = lock_files(source)
    files, readme = {}, None
    for name, digest in sorted(listed.items()):
        path = source / name
        if name == 'README.md':
            readme = {'sha256_listed': digest, 'sha256_actual': sha256(path.read_bytes()),
                      'note': 'documentation only; not built, not part of the source state'}
            continue
        if name == 'phase3_hello.blob':
            continue  # generated by `make`, verified separately below
        if sha256(path.read_bytes()) != digest:
            raise SystemExit(f'{name} differs from SHA256SUMS: refuse to lock')
        files[name] = digest
    hello = source / 'phase3_hello.blob'
    lock = {
        'loader': 'standalone retail-10.60 module loader (user tree ~/inneros/InnerOS-Loader; never modified here)',
        'sha256sums_file_sha256': sha256((source / 'SHA256SUMS').read_bytes()),
        'files': files,
        'readme': readme,
        'phase3_hello_blob_sha256': listed['phase3_hello.blob'],
        'user_built_elf': {'sha256': sha256((source / 'module_loader.elf').read_bytes()),
                           'toolchain': 'SDK v0.44 + host Ubuntu clang 18.1.3 / LLD 18.1.3 (from its .comment)',
                           'sections': sections(source / 'module_loader.elf')},
        'hello_blob_present_in_tree': hello.is_file(),
    }
    LOCK.write_text(json.dumps(lock, indent=2, sort_keys=True) + '\n')
    print(f'wrote {LOCK}')


def stage_source(source, out, patches=()):
    lock = json.loads(LOCK.read_text())
    src = out / 'src'
    if src.exists():
        shutil.rmtree(src)
    for name, digest in lock['files'].items():
        data = (source / name).read_bytes()
        if sha256(data) != digest:
            raise SystemExit(f'{source / name} differs from the recorded loader (ps5/loader-patches/loader.lock.json): '
                             'the user changed the loader; review and re-lock before building')
        target = src / name
        target.parent.mkdir(parents=True, exist_ok=True)
        target.write_bytes(data)
    if '9b-fw-table' in patches:
        for name in FW_TABLE_INPUTS:
            target = src / name
            target.parent.mkdir(parents=True, exist_ok=True)
            shutil.copy2(ROOT / name, target)
    return src, lock


def apply_patches(src, names):
    applied = []
    for name in names:
        patch = PATCHES / PATCH_FILES[name]
        data = patch.read_bytes()
        for flags in (['--dry-run'], []):
            subprocess.run(['patch', '-p1', '-N', '--no-backup-if-mismatch', '-s', '-d', str(src), *flags],
                           input=data, check=True, capture_output=True)
        applied.append({'name': PATCH_FILES[name], 'sha256': sha256(data)})
    return applied


def toolchain_id(kind, sdk, pin):
    if kind == 'sdk-host':
        version = subprocess.run([str(sdk / 'bin/prospero-clang'), '--version'], capture_output=True,
                                 text=True, check=True).stdout.splitlines()[0]
    else:
        version = 'podman localhost/lklfb-ps5-build (ps5/env/env.lock.json), clang 23.1.1'
    return {'kind': kind, 'sdk_tag': pin['tag'], 'sdk_sha256': pin['sha256'], 'compiler': version}


def compile_elf(src, kind, sdk, knobs, defines=(), release=False):
    # clang applies the LAST matching prefix map: broadest first, the build directory last.
    cflags = ['-fdebug-prefix-map=' + str(ROOT) + '=/lkl', '-fdebug-prefix-map=' + str(sdk) + '=/ps5sdk',
              '-fdebug-prefix-map=' + str(src) + '=/ps5loader/src']
    if release:
        cflags.extend(RELEASE_CFLAGS)
    for knob in knobs:
        cflags.append('-D' + knob)
        cflags.extend(KNOBS[knob.split('=')[0]][1])
    for name, path in defines:
        cflags.append('-D' + name + '=\\\"' + path + '\\\"')
    env = dict(os.environ, PS5_PAYLOAD_SDK=str(sdk), LKLFB_PS5_SDK=str(sdk))
    command = ['make', '-C', str(src), 'module_loader.elf', 'EXTRA_CFLAGS=' + ' '.join(cflags)]
    if kind == 'container':
        command = [str(ROOT / 'ps5/env/run')] + command
    done = subprocess.run(command, env=env, capture_output=True, text=True)
    (src.parent / ('make-' + src.name + '.log')).write_text(done.stdout + done.stderr)
    if done.returncode:
        raise SystemExit(f'build failed ({done.returncode}); see {src.parent}/make-{src.name}.log\n{done.stderr[-2000:]}')
    return src / 'module_loader.elf', cflags


def build(args):
    knobs = args.enable_knob or []
    defines = []
    for value in args.define or []:
        name, sep, path = value.partition('=')
        if not sep or name not in ('PHASE3_BLOB_PATH', 'PHASE3_SESSION_PATH') or not path.startswith('/') or '"' in path or '\\' in path or any(c.isspace() for c in path):
            raise SystemExit(f'invalid loader path define: {value}')
        if any(previous == name for previous, _ in defines):
            raise SystemExit(f'duplicate loader path define: {name}')
        defines.append((name, path))
    for knob in knobs:
        name = knob.split('=')[0]
        if name not in KNOBS:
            raise SystemExit(f'unknown knob {name}; known: {sorted(KNOBS)}')
        for needed in KNOB_NEEDS.get(name, ()):
            have = [k.split('=')[0] for k in knobs]
            if name == 'PHASE3_IFACE_CALLBACKS' and 'PHASE3_SESSION_MODE' in have:
                continue          # session mode carries the interface mode
            if needed not in have:
                raise SystemExit(f'{name} requires {needed}')
    patch_names = ['00-build-knobs']
    for name in args.patch or []:
        if name not in PATCH_FILES:
            raise SystemExit(f'unknown patch {name}; known: {sorted(PATCH_FILES)}')
        if name not in patch_names:
            patch_names.append(name)
    for knob in knobs:
        if KNOBS[knob.split('=')[0]][0] not in patch_names:
            if knob == 'PHASE3_IFACE_CALLBACKS' and '70-session-mode' in patch_names:
                continue      # the session patch carries the interface mode itself
            raise SystemExit(f'knob {knob} needs patch {KNOBS[knob.split("=")[0]][0]}')
    if '20-iface-test-mode' in patch_names and '10-ack-channel' not in patch_names:
        raise SystemExit('20-iface-test-mode needs 10-ack-channel')
    if '40-core-mode' in patch_names and '10-ack-channel' not in patch_names:
        raise SystemExit('40-core-mode needs 10-ack-channel')
    if '20-iface-test-mode' in patch_names and '40-core-mode' in patch_names:
        raise SystemExit('20-iface-test-mode and 40-core-mode both replace the hello call: apply only one')
    if '70-session-mode' in patch_names:
        missing = {'10-ack-channel', '40-core-mode', '60-reinit'} - set(patch_names)
        if missing:
            raise SystemExit(f'70-session-mode needs {sorted(missing)}')
        if '20-iface-test-mode' in patch_names:
            raise SystemExit('70-session-mode contains the interface mode: do not apply 20-iface-test-mode with it')
    if '9c-xom-guard' in patch_names:
        missing = {'9b-fw-table', '99z-fresh-path-acks'} - set(patch_names)
        if missing:
            raise SystemExit(f'9c-xom-guard needs {sorted(missing)}')
    if '80-session-loop' in patch_names and '70-session-mode' not in patch_names:
        raise SystemExit('80-session-loop needs 70-session-mode')
    if '99zsr-fini-retry' in patch_names and '60-reinit' not in patch_names:
        raise SystemExit('99zsr-fini-retry needs 60-reinit')
    if 'PHASE3_SESSION_MODE' in {k.split('=')[0] for k in knobs}:
        banned = {k for k in knobs if k.split('=')[0] in ('PHASE3_IFACE_MODE', 'PHASE3_CORE_STAGE')}
        if banned:
            raise SystemExit(f'PHASE3_SESSION_MODE chooses mode and stage per run from the config file: drop {sorted(banned)}')
    patch_names.sort()
    sdk, pin = find_sdk()
    out = (args.output_dir or ROOT / 'build' / f'ps5loader-{args.label}').resolve()
    out.mkdir(parents=True, exist_ok=True)
    results = []
    for index in range(2 if args.verify_reproducible else 1):
        work = out if index == 0 else out / 'repro'
        work.mkdir(parents=True, exist_ok=True)
        src, lock = stage_source(args.source, work, patch_names)
        applied = apply_patches(src, patch_names)
        elf, cflags = compile_elf(src, args.toolchain, sdk, knobs, defines, release=args.release)
        final = work / 'module_loader.elf'
        shutil.copy2(elf, final)
        results.append((final, applied, cflags, lock))
    final, applied, cflags, lock = results[0]
    data = final.read_bytes()
    inputs = {}
    for knob in knobs:
        for rel in KNOB_INPUTS.get(knob.split('=')[0], ()):
            inputs[rel] = sha256((ROOT / rel).read_bytes())
    if '9b-fw-table' in patch_names:
        for rel in FW_TABLE_INPUTS:
            inputs[rel] = sha256((ROOT / rel).read_bytes())
    toolchain = toolchain_id(args.toolchain, sdk, pin)
    state = {'loader_files': lock['files'], 'patches': applied, 'knobs': sorted(knobs),
             'defines': dict(defines), 'repo_inputs': inputs, 'toolchain': toolchain}
    if args.release:
        state['release_cflags'] = RELEASE_CFLAGS
    receipt = {
        'label': args.label, 'elf': 'module_loader.elf', 'elf_sha256': sha256(data), 'elf_size': len(data),
        'source_state': sha256(json.dumps(state, sort_keys=True).encode()),
        'loader_lock_sha256': sha256(LOCK.read_bytes()), 'sha256sums_file_sha256': lock['sha256sums_file_sha256'],
        'patches': applied, 'knobs': sorted(knobs), 'repo_inputs': inputs,
        'cflags_extra': [flag.replace(str(ROOT), '$ROOT') for flag in cflags[3:]],
        'defines': dict(defines),
        'toolchain': toolchain, 'sections': sections(final),
        'blob_path_on_console': dict(defines).get('PHASE3_BLOB_PATH', '/data/module-loader/phase3_hello.blob'),
    }
    if args.verify_reproducible:
        second = results[1][0].read_bytes()
        receipt['reproducible'] = {'second_build_sha256': sha256(second), 'identical': second == data,
                                   'second_build_dir': 'repro/src (different path, same debug-prefix-map)'}
    for other in args.compare_sections or []:
        theirs = sections(other)
        receipt.setdefault('section_comparisons', {})[str(other)] = {
            'equal': all(theirs.get(s) == receipt['sections'].get(s) for s in ('.text', '.rodata', '.data', '.data.rel.ro')),
            'compared': ['.text', '.rodata', '.data', '.data.rel.ro']}
    (out / 'receipt.json').write_text(json.dumps(receipt, indent=2, sort_keys=True) + '\n')
    print(json.dumps({k: receipt[k] for k in ('label', 'elf_sha256', 'source_state', 'knobs')}, sort_keys=True))
    if args.verify_reproducible and not receipt['reproducible']['identical']:
        raise SystemExit('NOT reproducible: two builds in different directories differ')
    if args.receipt_copy:
        args.receipt_copy.mkdir(parents=True, exist_ok=True)
        (args.receipt_copy / f'{args.label}.json').write_text(json.dumps(receipt, indent=2, sort_keys=True) + '\n')
    return receipt


def main(argv=None):
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument('--label', help='build directory suffix: build/ps5loader-<label>')
    p.add_argument('--output-dir', type=Path, help='private output directory (default build/ps5loader-<label>)')
    p.add_argument('--source', type=Path, default=DEFAULT_SOURCE)
    p.add_argument('--patch', action='append', help='patch to apply (00-build-knobs is always applied): ' +
                   ', '.join(PATCH_FILES))
    p.add_argument('--enable-knob', action='append', help='compile knob (default none): ' + ', '.join(KNOBS))
    p.add_argument('--define', action='append', help='absolute loader path NAME=/path (PHASE3_BLOB_PATH or PHASE3_SESSION_PATH)')
    p.add_argument('--toolchain', choices=('sdk-host', 'container'), default='sdk-host')
    p.add_argument('--release', action='store_true', help='build optimized with assertions and DWARF disabled')
    p.add_argument('--verify-reproducible', action='store_true')
    p.add_argument('--compare-sections', action='append', type=Path, help='ELF whose key sections to compare')
    p.add_argument('--receipt-copy', type=Path, help='also write <label>.json here (tracked receipts)')
    p.add_argument('--write-lock', action='store_true', help='(re)record loader.lock.json from --source')
    args = p.parse_args(argv)
    if args.write_lock:
        write_lock(args.source)
        return 0
    if not args.label:
        p.error('--label is required')
    build(args)
    return 0


if __name__ == '__main__':
    sys.exit(main())
