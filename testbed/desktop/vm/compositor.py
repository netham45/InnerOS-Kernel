#!/usr/bin/env python3
"""FreeBSD slot VM: the PS5 build of the compositor with gpud inside it, as a FreeBSD program (pieces.sh frontend runs this).

    compositor.py FRONTEND_TREE MESA_PREFIX LKL_HEADERS OUT [profiled|release]

The sources are the tree's own, compiled as for the console (PS5WL_PS5, PS5WL_SESSION, HOST3D as CI builds it): wlroots with its patch set,
gpud with virglrenderer, the VideoOut backend, zero-copy and direct scanout, the renderer on Vulkan. testbed/desktop/bed/ supplies what the
console's system libraries and the guest's boot would. The compositor's list of sources is read from its meson.build, so a new file is
compiled here too, or stops the build."""
import os
import re
import shlex
import shutil
import subprocess
import sys
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

TREE, MESA, HEADERS, OUT = (Path(a).resolve() for a in sys.argv[1:5])
PROFILING = int(sys.argv[5:6] != ['release'])       # the frontend's env/profile.sh; its capture and its heap census need the console in either profile
BED = Path(__file__).resolve().parent.parent / 'bed'
WORK = OUT / 'bed-build'
PREFIX = WORK / 'prefix'
JOBS = os.cpu_count()
sys.path.insert(0, str(TREE / 'deps'))
# Console-only by nature, or replaced by testbed/desktop/bed: the core's loader and BOOT, sound, the hang capture of a real GPU.
LEFT_OUT = {'src/session_ps5.c', 'src/session_ps5_sys.c', 'src/session_ps5_rammap.c', 'src/session_ps5_dumb.c', 'src/session_none.c', 'src/session_cmd.c',
            'src/kernel_copy_sync.c', 'src/fd_census.c', 'src/audio/audio.c', 'src/backend/ps5/thread_register.c',
            'src/backend/ps5/fault.c', 'src/backend/ps5/power.c', 'src/backend/ps5/display_pipe.c', 'src/backend/ps5/mouse-stub.c',
            'src/backend/ps5/mbus-stub.c', 'src/mmap_census.c', 'src/backend/ps5/keymap-gen.c', 'src/loop_errlog.c', '../common/ps5log/pf.c', '../common/ps5log/gasp.c',
            '../common/census/ps5wl_heap_account.c'}
# Up to v0.1.368 the heap's census was always compiled in, and with it its count of mappings: bed/session.c has empty ones.
OLD_CENSUS = '#if PS5WL_ALLOC_CENSUS' not in (TREE / 'compositor/src/backend/ps5/alloc_site.c').read_text()


def run(argv, cwd=None, env=None, quiet=False):
    argv = [str(a) for a in argv]
    print('+', shlex.join(argv)[:400], flush=True)
    r = subprocess.run(argv, cwd=cwd, env={**os.environ, **(env or {})}, capture_output=quiet, text=True)
    if r.returncode:
        sys.exit(f'{argv[0]} failed: {r.returncode}\n{(r.stdout or "") + (r.stderr or "") if quiet else ""}')
    return r.stdout


def pkg_config(*argv):
    return shlex.split(run(['pkg-config', *argv], quiet=True))


def meson(name, source, options, library=None, cross=True):
    build = WORK / name
    run(['meson', 'setup', build, source, *(['--cross-file', WORK / 'bed.ini'] if cross else []), f'--prefix={PREFIX}', '--libdir=lib', '--buildtype=release', '-Doptimization=2',
         '--default-library=static', '--wrap-mode=nodownload', *options])
    run(['meson', 'compile', '-C', build, '-j', JOBS, *([library] if library else [])])
    if library:
        shutil.copy(build / f'lib{library}.a', PREFIX / 'lib')
    else:
        run(['meson', 'install', '-C', build, '--no-rebuild'], quiet=True)


def main():
    from sources import PINS, fetch
    shutil.rmtree(WORK, ignore_errors=True)
    (PREFIX / 'lib/pkgconfig').mkdir(parents=True)
    (PREFIX / 'include').mkdir()
    generated = WORK / 'gen'
    generated.mkdir()
    # What the console build finds under these names in its SDK sysroot.
    os.symlink('/usr/local/include/libepoll-shim', PREFIX / 'include/libepoll-shim')
    packages = {'ps5compat': f'-L{PREFIX}/lib -lbed-sony -lpthread', 'epoll-shim': '-L/usr/local/lib -lepoll-shim'}
    for name, libs in packages.items():
        (PREFIX / f'lib/pkgconfig/{name}.pc').write_text(f'Name: {name}\nDescription: test bed\nVersion: 1\nLibs: {libs}\nCflags: -I/usr/local/include/libepoll-shim\n')
    (PREFIX / 'lib/pkgconfig/vulkan-headers.pc').write_text('Name: vulkan-headers\nDescription: test bed\nVersion: 1.4.0\nCflags: -I/usr/local/include\n')
    os.environ['PKG_CONFIG_PATH'] = ':'.join(map(str, (PREFIX / 'lib/pkgconfig', PREFIX / 'libdata/pkgconfig', MESA / 'lib/pkgconfig', MESA / 'libdata/pkgconfig')))
    (WORK / 'bed.ini').write_text('''[binaries]
c = 'cc'
cpp = 'c++'
ar = 'ar'
strip = 'strip'
pkg-config = 'pkg-config'
[host_machine]
system = 'freebsd'
cpu_family = 'x86_64'
cpu = 'x86_64'
endian = 'little'
[properties]
needs_exe_wrapper = false
''')

    includes = [f'-I{p}' for p in (generated, BED, TREE / 'compositor/src', TREE / 'compositor/src/backend/ps5', TREE / 'common/ps5log', TREE / 'common/census',
                                   TREE / 'common/bigheap', TREE / 'common', TREE / 'gpu-server/include', TREE / 'gpu-server/vtest', HEADERS,
                                   PREFIX / 'include/wlroots-0.20', PREFIX / 'include', '/usr/local/include/libepoll-shim', '/usr/local/include')]
    defines = ['PS5WL_PS5=1', 'PS5WL_SESSION=1', 'PS5WL_OWN_LOOP=1', 'PS5WL_VIDEOOUT_ONLY=0', 'PS5WL_POWER=0', 'PS5WL_POWER_TRACE=0', 'PS5WL_TEST_SECONDS=0',
               'PS5WL_LOG_PORT=9530', 'PS5WL_RENDERER_DEFAULT="vulkan"', 'PS5WL_RADV_DEBUG=""', f'PS5WL_DATA_ROOT="{OUT}/data"', 'PS5WL_BUILD_VERSION="test-bed"',
               'PS5WL_BUILD_COMMIT=""', 'PS5WL_CORE_TAG="test-bed"', 'PS5WL_CORE_BLOB_SHA=""', 'PS5WL_MESA_CACHE_STATS=0', 'PS5WL_INPUT_CORRELATION=0',
               'PS5WL_ALLOC_CENSUS=0', 'PS5WL_PROCESS_ALLOC=0', 'PS5WL_LOG_VERBOSE=0', 'PS5WL_FLIP_TIMING=0', 'PS5WL_ZC_TRACE=0', 'PS5WL_DISPLAY_PIPE=0', 'PS5WL_LINEAR_PICTURES=1',
               'PS5WL_PROFILE=0', f'BED_OLD_CENSUS={int(OLD_CENSUS)}', f'PS5WL_PROFILING={PROFILING}', 'PS5WL_DONATE_MIB=1024', 'PS5WL_DONATE_EXTENT_MIB=1024', 'PS5WL_BOOT_RESERVE_MIB=192', 'WLR_USE_UNSTABLE', '__BSD_VISIBLE=1']
    cc = ['cc', '-std=gnu11', '-O2', '-g', '-fPIC', '-w', *(f'-D{d}' for d in defines)]

    objects = WORK / 'o'
    objects.mkdir()
    sources = WORK / 'src'
    sources.mkdir()

    def patched(name, patches):
        run(['tar', '-xf', fetch(PINS[name]), '-C', sources])
        for patch in sorted((TREE / patches).glob('*.patch')):
            run(['patch', '--batch', '-p1', '-i', patch], cwd=sources / PINS[name]['source_dir'], quiet=True)
        return sources / PINS[name]['source_dir']

    # Linked in, as on the console, so that it has the process heap too: wlroots resizes libwayland's arrays with its own realloc, and libwayland goes on with that block.
    # A native build makes its own scanner; a cross build wants one of exactly its version.
    shutil.copy(TREE / 'deps/ps5/shim/include/ps5wl_log_buffer.h', generated)
    meson('wayland', patched('wayland', 'deps/ps5/patches/wayland'), ['-Dtests=false', '-Ddocumentation=false', '-Dlibraries=true', f'-Dc_args=-I{generated}'], cross=False)
    wayland = pkg_config('--cflags', 'wayland-server', 'pixman-1', 'libdrm', 'xkbcommon')
    wlroots = patched('wlroots', 'deps/ps5/patches/wlroots')
    run([*cc, *includes, f'-I{wlroots}/include', *wayland, '-c', BED / 'sony.c', '-o', objects / 'sony.o'])
    run(['ar', 'rcs', PREFIX / 'lib/libbed-sony.a', objects / 'sony.o'])
    meson('wlroots', wlroots, ['-Dbackends=[]', '-Drenderers=vulkan', '-Dallocators=[]', '-Dsession=disabled', '-Dxwayland=disabled', '-Dexamples=false'])

    renderer = patched('virglrenderer', 'gpu-server/core/patches')
    meson('gpud', TREE / 'gpu-server', [f'-Dvkr_source={renderer}', f'-Ddata_root={OUT}/data', '-Dvirgl_gl=true', '-Db_ndebug=true',
                                       '-Dc_args=-DPS5WL_GPUD_HOST3D=1 -DPS5WL_GPUD_VTEST_TRACE=0 -DPS5WL_GPUD_SUBMIT_PC_PROFILE=0 -DPS5WL_GPUD_PHASE_HIST=0 '
                                       '-DPS5WL_GPUD_DRAW_SECTIONS=0 -DPS5WL_GPUD_LOG_FWD=0 -DPS5WL_GPUD_CAPTURE_DEFAULT=0' +
                                       ('' if PROFILING else ' -DPS5WL_PROFILING=0 -DPS5WL_GPUD_SLOW_REQUEST=0')], library='ps5wl-gpud')

    protocol = TREE / 'compositor/src/backend/ps5/ps5-zc-scanout.xml'
    for kind, name in (('server-header', 'ps5-zc-scanout-server-protocol.h'), ('private-code', 'ps5-zc-scanout-protocol.c')):
        run(['wayland-scanner', kind, protocol, generated / name])
    run(['cc', '-o', WORK / 'keymap-gen', TREE / 'compositor/src/backend/ps5/keymap-gen.c', *pkg_config('--cflags', '--libs', 'xkbcommon')])
    run([WORK / 'keymap-gen', '/usr/local/share/X11/xkb', generated / 'ps5wl-keymap.h'])
    (generated / 'vulkan-trampolines.c').write_text(run([sys.executable, TREE / 'compositor/tools/vulkan-trampolines.py', MESA / 'vk.xml'], quiet=True))

    build_file = (TREE / 'compositor/meson.build').read_text().split("executable('ps5wl'")[0]
    listed = list(dict.fromkeys(re.findall(r"'((?:src|\.\./common)/[^']+\.c)'", build_file)))
    compiled = [TREE / 'compositor' / f for f in listed if f not in LEFT_OUT]
    compiled += [BED / 'session.c', generated / 'ps5-zc-scanout-protocol.c', generated / 'vulkan-trampolines.c']

    def build(source):
        out = objects / f'{source.parent.name}-{source.stem}.o'
        r = subprocess.run([*map(str, cc), *map(str, includes), *wayland, '-c', str(source), '-o', str(out)], capture_output=True, text=True)
        return source, out, r.returncode, r.stderr

    with ThreadPoolExecutor(JOBS) as pool:
        results = list(pool.map(build, compiled))
    failed = [f'{s}:\n{e[:3000]}' for s, _, rc, e in results if rc]
    if failed:
        sys.exit('these compositor sources do not compile for the test bed:\n' + '\n'.join(failed))
    exported = re.findall(r"--export-dynamic-symbol=(\w+)", (TREE / 'compositor/meson.build').read_text())
    # the process heap, as on the console; Mesa's share: pieces.sh
    wrapped = ['wl_display_terminate', 'ps5log_emergency_write', *re.findall(r"--wrap=(\w*alloc|free|\w*memalign|malloc_usable_size)'", build_file), *(('mmap', 'munmap') if OLD_CENSUS else ())]
    run(['c++', '-o', OUT / 'compositor', *(o for _, o, _, _ in results), PREFIX / 'lib/libwlroots-0.20.a', PREFIX / 'lib/libps5wl-gpud.a', PREFIX / 'lib/libbed-sony.a',
         PREFIX / 'lib/libwayland-server.a', PREFIX / 'lib/libwayland-client.a', *(f'-Wl,--wrap={s}' for s in dict.fromkeys(wrapped)), '-Wl,--error-limit=0', *(f'-Wl,--export-dynamic-symbol={s}' for s in dict.fromkeys(exported)), '-Wl,--defsym=__image_start=__executable_start', f'-L{MESA}/lib', '-lEGL', '-lGL', '-L/usr/local/lib', '-lepoll-shim', '-lffi',
         *pkg_config('--libs', 'xkbcommon', 'pixman-1', 'libdrm', 'epoxy', 'egl', 'gl'), f'-Wl,-rpath,{MESA}/lib', '-lpthread', '-lstdthreads', '-lm', '-lutil'])
    print('BED_COMPOSITOR_OK')


if __name__ == '__main__':
    main()
