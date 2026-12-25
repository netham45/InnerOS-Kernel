#!/usr/bin/env python3
"""GCC host test of the actual hostshm pin/drain and ext-user PTE walk,
with modeled page tables, window slots, and pthread waitqueue. Does not run
LKL, bridge object mapping, vmf_insert_pfn, or native VM projection.
"""
import json
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
HOST = (ROOT / 'kernel/arch/lkl/kernel/hostshm.c').read_text()
VRAM = (ROOT / 'kernel/drivers/gpu/drm/virtio/virtgpu_vram.c').read_text()
UA = (ROOT / 'kernel/arch/lkl/kernel/ext_user/uaccess.c').read_text()
PROC = (ROOT / 'kernel/arch/lkl/include/asm/processor.h').read_text()


def function(source, signature, start=0):
    begin = source.index(signature, start)
    # Kernel function bodies have unindented delimiters. Counting braces
    # would also count both branches of unpreprocessed #if statements.
    open_brace = source.index('\n{\n', begin)
    end = source.find('\n}\n', open_brace)
    if end >= 0:
        return source[begin:end + 2]
    raise ValueError('unclosed function: ' + signature)


def main():
    names = ('int lkl_hostshm_user_pin(', 'void lkl_hostshm_user_unpin(',
             'void lkl_hostshm_user_wait(', 'static void hostshm_pin_stop(',
             'static void hostshm_pin_resume(')
    truncate = function(HOST, 'int lkl_hostshm_memfd_truncate(')
    evict = function(HOST, 'void lkl_hostshm_memfd_free(')
    fallocate = function(HOST, 'long lkl_hostshm_memfd_fallocate(')
    assert truncate.index('hostshm_pin_stop(hs)') < truncate.index('truncate_setsize(inode, new)') < truncate.index('hostshm_zero_tail(hs, new, old)') < truncate.index('hostshm_pin_resume(hs)')
    assert evict.index('hostshm_pin_stop(hs)') < evict.index('LKL_BRIDGE_OP_WIN_RELEASE')
    assert 'mode & ~FALLOC_FL_KEEP_SIZE' in fallocate, 'hole punch remains unsupported'
    sources = [function(HOST, name) for name in names]
    # the virtio-gpu blob window path: the predicate, the bridge call and the post-PTL resolve are the real code
    pin_define = [l for l in UA.splitlines() if l.startswith('#define LKL_WINDOW_PIN ')]
    assert len(pin_define) == 1
    sources.insert(0, pin_define[0])
    sources.append(function(VRAM, 'bool lkl_virtgpu_blob_vma('))
    sources.append(function(HOST, 'static int hostshm_call('))
    sources.append(function(HOST, 'int lkl_hostshm_window_kaddr('))
    for name in ('static void lkl_ext_user_window_cache_store(', 'static void *lkl_ext_user_window_cache_load(',
                 'static bool lkl_ext_user_window_resolve('):
        sources.append(function(UA, name))
    sources.append(function(UA, 'static struct page *lkl_ext_user_ram_page('))
    walk_src = function(UA, 'static struct page *lkl_ext_user_walk_page(')
    sources.append(walk_src)
    map_page = function(UA, 'static int __lkl_ext_user_map_page(')
    cache_name = 'static void *lkl_ext_user_cached_address('
    smp_cache = function(UA, cache_name)
    up_cache = function(UA, cache_name, UA.index(cache_name) + len(smp_cache))
    unmap = function(UA, 'static void lkl_ext_user_unmap_page(')
    # These wiring assertions supplement the extracted executable test: the
    # full kernel map/fault path cannot be linked against host pthread stubs.
    assert 'handle_mm_fault(vma' in map_page
    assert 'lkl_hostshm_user_wait(vma)' in map_page
    assert 'mapped->pin.owner' in map_page and 'mapped->pin.owner' in unmap
    for cache in (smp_cache, up_cache):
        assert 'if (mapped->pin.owner)' in cache and 'return (char *)mapped->address' in cache
    assert 'false, mapped))' in UA, 'futex must continue refusing PFNMAP'
    resolve = 'lkl_ext_user_window_resolve(mm, address, mapped, write, atomic)'
    assert map_page.count(resolve) == 2, 'resolve after both PTE walks'
    assert map_page.index(resolve) < map_page.index('handle_mm_fault(vma'), 'resolve before any fault-in'
    assert 'LKL_WINDOW_PIN' in unmap and 'lkl_hostshm_user_unpin(&mapped->pin)' in unmap
    assert walk_src.index('lkl_virtgpu_blob_vma(vma)') > walk_src.index('lkl_hostshm_user_pin(') and 'copy && !execute' in walk_src[walk_src.index('lkl_hostshm_user_pin('):]
    with tempfile.TemporaryDirectory() as temp:
        tmp = Path(temp)
        (tmp / 'kernel_extract.h').write_text('\n\n'.join(sources) + '\n')
        # the real per-task window table of thread_struct, for the test's `current`
        begin = PROC.index('#define LKL_WINDOW_KADDR_SLOTS')
        end = PROC.index('ext_user_window_next;', begin) + len('ext_user_window_next;')
        (tmp / 'thread_window.h').write_text(PROC[begin:end] + '\n')
        exe = tmp / 'hostshm_uaccess_host'
        build = subprocess.run(['nice', '-n', '19', 'gcc', '-O1', '-std=gnu11',
                                '-Wall', '-Wno-unused-parameter', '-pthread',
                                '-I', temp, str(ROOT / 'tests/hostshm_uaccess_host.c'),
                                '-o', str(exe)], capture_output=True, text=True)
        if build.returncode:
            print(json.dumps({'test': 'hostshm_uaccess_host', 'ok': False,
                              'build_stderr': build.stderr[-3000:]}))
            return build.returncode
        run = subprocess.run(['nice', '-n', '19', str(exe)],
                             capture_output=True, text=True, timeout=30)
        print(run.stdout.strip() or json.dumps({'ok': False, 'stderr': run.stderr[-3000:]}))
        if run.stderr:
            print(run.stderr, file=sys.stderr)
        return run.returncode


if __name__ == '__main__':
    sys.exit(main())
