#!/usr/bin/env python3
"""K7 cutover gate (docs/KERNEL_LKL_PLAN.md section 7, "Discarded"; K7 native test).

PASSES only when
  1. no file of the plan's "Discarded" list exists any more (user-space runner/translator/worker/zygote/control/
     shared_kernel/elf_loader/x86_decoder stack, the named assembly files, src/lkl worker_process*, task_reactor, service,
     vendor/zydis, vendor/capstone, the discarded docs/tests/probes),
  2. no discarded kernel-side symbol or file remains in the tree (ext_task_fibers mailboxes and direct-entry gates,
     external_fibers.inc, lkl_ext_user_fetch_instruction*, mm_code.inc, stack_window, mm_blocks.inc, lkl_quartet*, the quartet
     reconcile/revoke, alias_sync, lkl_shk_*, the DEFER_* actions, translation grants, the flush_ready/translation_* and PARK
     projection paths, the control-page transport, LKL_STRICT_GRANULE/LKL_FORCE_GRANULE, PS5_SUPERVISOR_PRIO, sigbase_repair),
  3. the Makefile / *.mk / scripts / README / IMPLEMENTATION_PLAN no longer reference any of them, and
  4. the tree builds (`make core-blobs`; --no-build and --list are inventory only, never qualified receipts).

Until K7 this test FAILS by design: the violations list is the K7 work list (tests/kmod_no_translator.py --list).
Writes a JSON record with the real exit status (artifacts/kmod-no-translator.json or the path given as argv[1]).
Usage: tests/kmod_no_translator.py [--list] [--no-build] [OUT.json]
"""
import json
import os
import re
import subprocess
import sys
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
SELF = Path(__file__).resolve()

# ---- 1. files that must not exist (globs relative to ROOT; '**' recursive) ---------------------------------------------
PATH_GLOBS = {
    'runner': ['host/freebsd/runner*'],
    'translation': ['host/freebsd/translation*'],
    'x86_decoder': ['host/freebsd/x86_decoder*', 'vendor/zydis', 'vendor/capstone'],
    'worker': ['host/freebsd/worker*'],
    'zygote': ['host/freebsd/zygote*'],
    'control': ['host/freebsd/control_*'],
    'shared_kernel': ['host/freebsd/shared_kernel*'],
    'elf_loader': ['host/freebsd/elf_loader*'],
    'asm': ['host/freebsd/handoff.S', 'host/freebsd/runner_trampoline.S', 'host/freebsd/runner_memops.S',
            'host/freebsd/translation_dispatch.S'],
    'worker_process': ['src/lkl/worker_process*'],
    'reactor_service': ['src/lkl/task_reactor.*', 'src/lkl/service.c', 'src/lkl/worker_pool_policy.h'],
    'host_support': ['host/freebsd/projection_model.h', 'host/freebsd/projection_registry.h',
                     'host/freebsd/mapping_registry.h', 'host/freebsd/block_array.h',
                     'host/freebsd/native_kill_guard.h', 'host/freebsd/supervisor_spin.h',
                     'host/freebsd/supervisor_vm_alloc.h', 'host/freebsd/process_events.c',
                     'host/freebsd/supervisor_profile.c', 'host/freebsd/lifecycle_trace.h',
                     'host/freebsd/display_runtime.*', 'host/freebsd/lkl_image_file.*',
                     'host/freebsd/socket_passthrough.c',
                     'host/freebsd/crash_dump_standalone.c', 'host/freebsd/crash_dump.h'],
    'host_interfaces': ['include/guest_worker.h', 'include/guest_process_events.h',
                        'include/guest_shared_memory.h', 'include/supervisor_profile.h',
                        'include/lkl_worker_process.h', 'include/lkl_service.h',
                        'include/lkl_procfs.h', 'include/linux_abi.h',
                        'include/lkl_socket_passthrough.h',
                        'src/lkl/display.c', 'src/lkl/procfs.c', 'src/lkl/smoke.c'],
    'host_frontends': ['src/lkl/console_bridge.c', 'include/lkl_console_bridge.h',
                       'ps5/stages/runtime_stage.c', 'ps5/stages/ubuntu_stage.h',
                       'ps5/launcher/supervisor.c', 'ps5/probes/ps5_thread_wrap.c',
                       'ps5/probes/lkl_boot.c', 'ps5/native/native-mn-proof.mk',
                       'ps5/native/ckill.sh', 'ps5/native/cwin16.sh', 'ps5/native/orphan.sh',
                       'ps5/build-mn.sh', 'ps5/build-console-stages.sh',
                       'ps5/build-lkl-runtime.sh', 'ps5/prepare-census.sh',
                       'scripts/build-lkl.sh', 'scripts/ps5-cross-census.sh',
                       'scripts/check-runner-image-closure.py',
                       'scripts/probe-freebsd-crash-runtime.py', 'scripts/shk-rename-sections.sh'],
    'legacy_probes': ['probes/lkl_*.c', 'probes/fixture_install.h',
                      'probes/freebsd_elf_reject.c', 'probes/freebsd_instrumentation_guard.c',
                      'probes/freebsd_control_hang.c', 'probes/freebsd_code_island.c',
                      'probes/freebsd_lkl_host_timer.c', 'probes/projection_model_test.c',
                      'probes/stack_window_host.c', 'probes/quartet_projection_backend.*'],
    'kernel_files': ['kernel/arch/lkl/kernel/external_fibers.inc', 'kernel/arch/lkl/kernel/ext_user/mm_code.inc',
                     'kernel/arch/lkl/kernel/ext_user/mm_blocks.inc', 'kernel/arch/lkl/include/asm/lkl_quartet.h',
                     'kernel/include/linux/lkl_quartet_perm.h', 'kernel/arch/lkl/include/asm/ext_task_fibers.h',
                     'kernel/tools/lkl/include/lkl_ext_task_fibers.h'],
    'docs': ['QUARTET_MM_DESIGN.md', 'NATIVE_OWNERSHIP_DESIGN.md', 'docs/TRANSLATOR_PER_THREAD.md', 'docs/mn-invariants.md',
             'docs/SHARED_KERNEL.md'],
    'tests': ['tests/mn_*', 'tests/translation_*', 'tests/runner_*', 'tests/zygote_*', 'tests/worker_*', 'tests/control_*',
              'tests/lkl_quartet_host*', 'tests/projection_model_test*', 'probes/*translation*', 'probes/*quartet*',
              'probes/shared_kernel', 'scripts/translation-local-harness', 'scripts/splits/runner_*', 'scripts/splits/translation_*',
              'scripts/splits/worker*', 'scripts/splits/x86_decoder*', 'scripts/splits/control_*', 'scripts/splits/elf_loader*',
              'scripts/probe-lkl-quartet*', 'tests/supervisor_control_mapping_host.py',
              'tests/supervisor_vm_alloc_host.c', 'tests/descriptor_capacity_host.py',
              'tests/link_slot_census_host.py', 'tests/fw_index_diff.*',
              'tests/lkl_compaction_native_host.py', 'tests/lkl_oom_ghost_host.py'],
}
# Directories never searched for symbol/reference violations.
EXCLUDE_DIRS = {'.git', 'artifacts', 'node_modules', '__pycache__'}
ADMISSION_FILES = {'tests/kmod_no_translator.py', 'tests/kmod_no_translator_host.py'}

# ---- 2. kernel-side / mechanism symbols: (group, regex) searched in text files of SYMBOL_ROOTS ------------------------------
SYMBOLS = [
    ('fibers', r'lkl_ext_task_mailbox|EXT_MAILBOX_|ext_mailbox'),
    ('fibers', r'lkl_ext_task_direct'),
    ('fibers', r'external_fibers\.inc|ext_task_fibers\.h|lkl_ext_task_fibers\.h'),
    ('fibers', r'\blkl_(?:kthread|ext_task)_fibers\b|\blkl_configure_kthread_fibers\b|'
               r'\blkl_(?:ext_task_)?fiber_\w+\b|\bfiber_(?:configure|dispatch|alloc|free|enter|yield|current)\b'),
    ('fetch', r'lkl_ext_user_fetch_instruction'),
    ('mm_code', r'mm_code\.inc|\bmm_code\b'),
    ('stack_window', r'stack_window'),
    ('mm_blocks', r'mm_blocks\.inc'),
    ('quartet', r'lkl_quartet|LKL_QUARTET|quartet'),
    ('alias', r'alias_sync|lkl_shk_|lkl_alias_sync'),
    ('defer', r'LKL_EXT_USER_DEFER_|DEFER_REHOME|DEFER_PROJECTION|DEFER_FLUSH_LOCK'),
    ('projection', r'flush_ready|translation_invalidate|translation_overlap|translation_grant'),
    ('projection', r'lkl_ext_user_(?:reserve_native|release_native|reserve_foreign_arena|set_foreign_arena_layout)|'
                   r'lkl_ext_user_(?:reserve|release|claim)_translation|'
                   r'\b(?:GUEST_PROJECT_PARK|LKL_EXT_TASK_PROJECTION_PARK|LKL_EXT_USER_PROJECTION_PARK)\b'),
    ('translation', r'\b(?:freebsd_)?translation_(?!units?\b)\w+\b|\brunner_translator_\w+\b|\btranslator_\w+\b'),
    ('granule', r'LKL_STRICT_GRANULE|LKL_FORCE_GRANULE'),
    ('mechanism', r'PS5_SUPERVISOR_PRIO|sigbase_repair|control_page|control_channel'),
]
SYMBOL_ROOTS = ['kernel', 'core', 'kmod', 'tools', 'include', 'src', 'host', 'config', 'fixtures', 'ps5', 'probes']
TEXT_SUFFIXES = {'.c', '.h', '.inc', '.S', '.s', '.py', '.sh', '.mk', '.json', '.md', '.txt', '.cfg', '.config', '.lds', ''}

# ---- 3. build files that must not reference the discarded names ------------------------------------------------------------
REF_FILES = ['Makefile', 'README.md', 'IMPLEMENTATION_PLAN.md', 'core/build/core.mk']
REF_GLOBS = ['**/Makefile', '**/*.mk', '**/CMakeLists.txt', '**/*.cmake',
             '**/meson.build', '**/sources*.json', 'scripts/**/*.py', 'scripts/**/*.sh',
             'ps5/**/*.py', 'ps5/**/*.sh', 'tests/**/*.py', 'tests/**/*.sh']
REF_PATTERN = re.compile(
    r'(host/freebsd/(runner|translation|x86_decoder|worker|zygote|control_|shared_kernel|elf_loader|handoff|'
    r'projection_model|projection_registry|mapping_registry|block_array|native_kill_guard|supervisor_spin|'
    r'supervisor_vm_alloc|process_events|supervisor_profile|lifecycle_trace|display_runtime|lkl_image_file|socket_passthrough)'
    r'|src/lkl/(worker_process|task_reactor|service\.c)|vendor/(zydis|capstone)'
    r'|QUARTET_MM_DESIGN|NATIVE_OWNERSHIP_DESIGN|TRANSLATOR_PER_THREAD|mn-invariants|SHARED_KERNEL\.md'
    r'|probe-lkl-quartet|lkl_quartet_host|projection_model_test|stack_window_host'
    r'|\b(?:LKL_PROCESS_(?:SOURCES|OBJECTS|NATIVE\w*)|TRANSLATION_OBJECTS|EMBEDDED_RUNNER_OBJECTS|'
    r'NATIVE_WORKER_[A-Z_]+|EXT_USER_[A-Z_]*RUNNER[A-Z_]*|SUPERVISOR_IMAGE_BASE|SUPERVISOR_LDFLAGS)\b'
    r'|\b(?:build/)?lkl-(?:ubuntu-runtime|translated-runner|m18-native-retire|desktop-devices)\b'
    r'|build/(?:process-runtime|shk)/|\b(?:ZYDIS_\w+|Zydis|zydis|ZYCORE_\w+|Zycore|zycore|capstone)\b'
    r'|build-(?:mn|console-stages|lkl-runtime|lkl)\.sh)')


def discarded_paths():
    return sorted({(group, hit) for group, globs in PATH_GLOBS.items()
                   for pattern in globs for hit in ROOT.glob(pattern)})


def excluded(path):
    parts = path.relative_to(ROOT).parts
    if any(part in EXCLUDE_DIRS for part in parts):
        return True
    # core/build is SOURCE, not generated output. Nested test/build and the
    # top-level build tree are generated and never admission inputs.
    return 'build' in parts and not (parts[:2] == ('core', 'build') and 'build' not in parts[2:])


def iter_files(roots, include_history=False):
    for name in roots:
        base = ROOT / name
        if not base.exists():
            continue
        for dirpath, dirnames, filenames in os.walk(base):
            dirnames[:] = [d for d in dirnames
                          if not excluded(Path(dirpath) / d) and (include_history or d != 'history')]
            for filename in filenames:
                path = Path(dirpath) / filename
                if str(path.relative_to(ROOT)) in ADMISSION_FILES or excluded(path):
                    continue
                if include_history or path.suffix in TEXT_SUFFIXES:
                    yield path


def symbol_violations(gone):
    gone_set = {p.resolve() for _, p in gone}
    compiled = [(g, re.compile(rx)) for g, rx in SYMBOLS]
    found = {}
    for path in iter_files(SYMBOL_ROOTS):
        resolved = path.resolve()
        if any(resolved == g or g in resolved.parents for g in gone_set):
            continue                                    # inside something that is deleted anyway
        try:
            text = path.read_text(errors='replace')
        except OSError:
            continue
        # Immutable facts-check receipts are observations, not runtime/build
        # inputs. Keep scanning executable/source files there and active policy
        # JSON elsewhere; do not exempt the PS5 tree.
        relative = path.relative_to(ROOT)
        if (relative.parts[:3] == ('ps5', 'live', 'evidence') and
                path.suffix in ('.json', '.txt') and not path.stat().st_mode & 0o111):
            try:
                if path.suffix == '.json':
                    json.loads(text)
            except ValueError:
                pass
            else:
                continue
        for group, rx in compiled:
            hits = [n for n, line in enumerate(text.splitlines(), 1) if rx.search(line)]
            if hits:
                found.setdefault((group, str(path.relative_to(ROOT))), []).extend(hits)
    return found


def reference_violations(gone):
    gone_set = {p.resolve() for _, p in gone}
    files = {ROOT / f for f in REF_FILES}
    for pattern in REF_GLOBS:
        files.update(ROOT.glob(pattern))
    found = {}
    for path in sorted(files):
        if (not path.is_file() or excluded(path) or 'history' in path.relative_to(ROOT).parts or
                str(path.relative_to(ROOT)) in ADMISSION_FILES):
            continue
        resolved = path.resolve()
        if any(resolved == g or g in resolved.parents for g in gone_set):
            continue
        for n, line in enumerate(path.read_text(errors='replace').splitlines(), 1):
            if REF_PATTERN.search(line):
                found.setdefault(str(path.relative_to(ROOT)), []).append(n)
    return found


def historical_executables():
    code = {'.c', '.h', '.inc', '.S', '.s', '.py', '.sh', '.mk', '.cmake'}
    return sorted(str(path.relative_to(ROOT)) for path in iter_files(['.'], include_history=True)
                  if 'history' in path.relative_to(ROOT).parts and
                  (path.suffix in code or path.name in {'Makefile', 'CMakeLists.txt', 'meson.build'} or
                   path.stat().st_mode & 0o111))


def main():
    args = [a for a in sys.argv[1:]]
    list_only = '--list' in args
    no_build = '--no-build' in args
    args = [a for a in args if not a.startswith('--')]
    out = Path(args[0]) if args else ROOT / 'artifacts/kmod-no-translator.json'
    gone = discarded_paths()
    symbols = symbol_violations(gone)
    refs = reference_violations(gone)
    history = historical_executables()
    record = {
        'test': 'kmod_no_translator',
        'timestamp': time.time(),
        'existing_discarded_paths': sorted({str(p.relative_to(ROOT)) for _, p in gone}),
        'path_groups': {g: sum(1 for gg, _ in gone if gg == g) for g in PATH_GLOBS},
        'symbol_violations': {f'{g}:{f}': v[:20] for (g, f), v in sorted(symbols.items())},
        'symbol_violation_files': len(symbols),
        'reference_violations': {f: v[:20] for f, v in sorted(refs.items())},
        'build': None,
        'historical_executables': history,
        'inventory_only': list_only or no_build,
    }
    clean = not gone and not symbols and not refs and not history
    record['clean'] = clean
    if not list_only and not no_build:
        started = time.time()
        build = subprocess.run(['make', 'core-blobs'], cwd=ROOT, capture_output=True, text=True)
        record['build'] = {'command': 'make core-blobs', 'exit': build.returncode, 'seconds': round(time.time() - started, 1),
                           'tail': (build.stdout + build.stderr)[-2000:]}
    record['qualified'] = clean and record['build'] is not None and record['build']['exit'] == 0
    exit_status = 0 if record['qualified'] else 1
    record['exit_status'] = exit_status
    if not list_only:
        out.parent.mkdir(parents=True, exist_ok=True)
        out.write_text(json.dumps(record, indent=2) + '\n')
    print(f"kmod_no_translator: {len(record['existing_discarded_paths'])} discarded paths exist, "
          f"{len(symbols)} group/file symbol violations, {len(refs)} build/doc files referencing them, "
          f"{len(history)} executable files under history, "
          f"build={'skipped' if record['build'] is None else record['build']['exit']}")
    if list_only:
        for p in record['existing_discarded_paths']:
            print('PATH', p)
        for key, hits in record['symbol_violations'].items():
            print('SYMBOL', key, hits[:5])
        for key, hits in record['reference_violations'].items():
            print('REF', key, hits[:5])
        for path in history:
            print('HISTORY_CODE', path)
    return exit_status


if __name__ == '__main__':
    sys.exit(main())
