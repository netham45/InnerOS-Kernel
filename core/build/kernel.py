#!/usr/bin/env python3
"""Materialize the pinned Linux tree plus the tracked kernel overlay; build lkl.o."""
import argparse
import io
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import tarfile
from kernel_cache import KernelCache, content_key, digest, file_digest, identity

ROOT = Path(__file__).resolve().parents[2]


def run(*args, **kwargs):
    subprocess.run(args, check=True, **kwargs)


def toolchain_identity(cc):
    tools = {}
    for name, command in (('cc', cc), ('hostcc', os.environ.get('HOSTCC', 'gcc')),
                          *((name, os.environ.get(name.upper(), name))
                            for name in ('ld', 'as', 'ar', 'nm', 'objcopy', 'objdump')),
                          *((name, name) for name in ('make', 'flex', 'bison', 'm4', 'bc', 'perl', 'depmod'))):
        executable = shutil.which(command)
        if executable is None:
            raise ValueError('missing kernel toolchain command: ' + command)
        tools[name] = dict(command=command, sha256=file_digest(Path(executable)),
                           version=subprocess.check_output([command, '--version'], text=True,
                                                           env=dict(os.environ, LC_ALL='C')).strip())
    return dict(tools=tools, target=subprocess.check_output([cc, '-dumpmachine'], text=True).strip(),
                container_image_id=os.environ.get('CORE_BUILD_IMAGE_ID'))


def build_environment():
    names = {'CROSS_COMPILE', 'HOSTCC', 'HOSTCXX', 'HOSTCFLAGS', 'HOSTCXXFLAGS',
             'HOSTCPPFLAGS', 'HOSTLDFLAGS', 'CFLAGS_KERNEL', 'AFLAGS_KERNEL',
             'LDFLAGS_vmlinux', 'KCPPFLAGS', 'KAFLAGS', 'KRUSTFLAGS', 'LOCALVERSION',
             'SOURCE_DATE_EPOCH', 'LLVM', 'LLVM_IAS', 'RUSTC', 'RUSTFLAGS_KERNEL'}
    return {name: value for name, value in sorted(os.environ.items())
            if name in names or name.startswith(('KBUILD_', 'KCONFIG_'))}


def required_values(required):
    """Bare names require '=y'; explicit CONFIG_X=value pins that literal value."""
    wanted = {}
    for line in required.splitlines():
        line = line.strip()
        if not line or line.startswith('#'):
            continue
        name, separator, value = line.partition('=')
        wanted[name] = value if separator else 'y'
    return wanted


def missing_required(effective, required):
    values = {}
    for line in effective.splitlines():
        line = line.strip()
        name, separator, value = line.partition('=')
        if separator and name.startswith('CONFIG_'):
            values[name] = value
        else:
            unset = re.fullmatch(r'# (CONFIG_\w+) is not set', line)
            if unset:
                values[unset[1]] = 'n'
    return [name for name, value in required_values(required).items()
            if values.get(name, 'n') != value]      # an option that nothing offers is not in the file at all


def upstream_config(source, pin):
    data = subprocess.check_output(['git', '-C', str(source), 'archive', '--format=tar',
                                    pin, 'arch/lkl/configs/defconfig'])
    with tarfile.open(fileobj=io.BytesIO(data)) as archive:
        config = archive.extractfile('arch/lkl/configs/defconfig').read()
        commit = archive.pax_headers.get('comment', '')
    if re.fullmatch(r'[0-9a-f]{40}|[0-9a-f]{64}', commit) is None:
        raise ValueError('git archive did not identify the immutable upstream commit')
    return commit, config


def materialize(entry, source, commit, overlay, inputs):
    src = entry / 'kernel-src'
    src.mkdir()
    archive = subprocess.Popen(['git', '-C', str(source), 'archive', commit], stdout=subprocess.PIPE)
    try:
        with tarfile.open(fileobj=archive.stdout, mode='r|') as tar:
            tar.extractall(src, filter='data')
    finally:
        archive.stdout.close()
        status = archive.wait()
    if status != 0:
        raise ValueError('git archive failed with exit status ' + str(status))

    def captured(name):
        path = overlay / name
        data = path.read_bytes()
        recorded = inputs['overlay'][name]
        if digest(data) != recorded['sha256'] or path.stat().st_mode & 0o777 != recorded['mode']:
            raise ValueError('kernel overlay changed while snapshotting: ' + name)
        return data

    for line in captured('.delete').decode().splitlines():
        if not line or line.startswith('#'):
            continue
        target = src / line
        if target.is_dir():
            shutil.rmtree(target)
        elif target.exists():
            target.unlink()
    for name, recorded in inputs['overlay'].items():
        if name in ('.upstream', '.delete'):
            continue
        destination = src / name
        destination.parent.mkdir(parents=True, exist_ok=True)
        destination.write_bytes(captured(name))
        destination.chmod(recorded['mode'])
    for name, expected in inputs.get('pf_headers', {}).items():
        data = (ROOT / 'core/include' / name).read_bytes()
        if digest(data) != expected:
            raise ValueError('PF header changed while snapshotting: ' + name)
        (src / 'arch/lkl/include' / name).write_bytes(data)
    return src

def export_builtin_metadata(entry, obj):
    """Ship this exact kernel's built-ins as kmod metadata for its guest root."""
    match = re.fullmatch(r'#define UTS_RELEASE "([A-Za-z0-9._+-]+)"\s*',
                         (obj / 'include/generated/utsrelease.h').read_text())
    if not match:
        raise ValueError('kernel did not produce a valid UTS_RELEASE')
    release = match[1]
    module_dir = entry / 'lib/modules' / release
    module_dir.mkdir(parents=True)
    for name in ('modules.builtin', 'modules.builtin.modinfo', 'modules.order'):
        if (obj / name).exists():
            shutil.copyfile(obj / name, module_dir / name)
    if not (module_dir / 'modules.builtin').is_file():
        raise ValueError('kernel did not produce modules.builtin')
    run('depmod', '-b', str(entry), release)
    shutil.copyfile(module_dir / 'modules.builtin.bin', obj / 'modules.builtin.bin')

    def literal(data):
        return '\n'.join('    "' + ''.join(f'\\x{byte:02x}' for byte in data[i:i + 32]) + '"'
                         for i in range(0, len(data), 32))

    text = (module_dir / 'modules.builtin').read_bytes()
    binary = (module_dir / 'modules.builtin.bin').read_bytes()
    (obj / 'modules_builtin.h').write_text(
        '/* Generated from this kernel build; never select distro module metadata. */\n'
        f'#define LKL_BUILTIN_RELEASE "{release}"\n'
        'static const unsigned char lkl_builtin_text[] =\n' + literal(text) + ';\n'
        'static const unsigned char lkl_builtin_bin[] =\n' + literal(binary) + ';\n')



def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--output', type=Path, required=True)
    p.add_argument('--identity', action='store_true', help='print the exact internal cache key without building')
    p.add_argument('--source', type=Path, default=ROOT / 'vendor/lkl')
    p.add_argument('--jobs', default=os.environ.get('LKL_JOBS', '2'))
    p.add_argument('--cc', default='gcc')
    p.add_argument('--host-mode', choices=('kernel', 'userspace'), default='kernel')
    p.add_argument('--kcflags', default=os.environ.get('KCFLAGS', ''))
    p.add_argument('--containers', action='store_true', help='append config/lkl-containers.fragment (veth/bridge/netfilter/nftables/more cgroup controllers)')
    p.add_argument('--ps5-kernel', action='store_true', help='append config/lkl-ps5.config: PS5 vmalloc window, counters, scanout contiguity (LKL_TARGET=ps5)')
    p.add_argument('--thp', action='store_true', help='opt-in: also append config/lkl-ps5-thp.config (guest THP; needs --ps5-kernel; the core must be built with LKL_PS5_MAP2M, make CORE_THP=1)')
    p.add_argument('--smp', action='store_true', help='append config/lkl-smp.fragment (make CORE_SMP=1)')
    p.add_argument('--diag', action='store_true', help='append PS5 hung-task diagnostic config (make CORE_DIAG=1)')
    p.add_argument('--usb', action='store_true', help='append config/lkl-usb.fragment: USB/IP vhci and class drivers (make CORE_USBIP=1)')
    p.add_argument('--release', action='store_true', help='append config/lkl-release.fragment: no tracepoints or counters (make INNEROS_PROFILE=release)')
    p.add_argument('--cache', type=Path, default=Path.home() / '.cache/lkl-core/kernel-v1')
    p.add_argument('--cache-gb', type=float, default=12)
    args = p.parse_args()
    if args.thp and not args.ps5_kernel:
        p.error('--thp needs --ps5-kernel')
    pin = (ROOT / 'kernel/.upstream').read_text().strip()
    commit, baseline = upstream_config(args.source, pin)
    toolchain, environment = toolchain_identity(args.cc), build_environment()
    variant = (args.containers, args.ps5_kernel, args.thp, args.smp, args.diag, args.usb, args.release)
    inputs = identity(ROOT, commit, baseline, args.host_mode, args.kcflags, toolchain, environment, *variant)
    if args.identity:
        print(content_key(inputs))
        return
    fragment = (ROOT / 'config/lkl-systemd.config').read_bytes()
    if digest(fragment) != inputs['config_fragment_sha256']:
        raise ValueError('kernel configuration changed while snapshotting')
    containers = b''
    if args.containers:
        containers = (ROOT / 'config/lkl-containers.fragment').read_bytes()
        if digest(containers) != inputs['containers_fragment_sha256']:
            raise ValueError('container kernel configuration changed while snapshotting')
        fragment += b'\n' + containers
    if args.ps5_kernel:
        ps5 = (ROOT / 'config/lkl-ps5.config').read_bytes()
        if digest(ps5) != inputs['ps5_fragment_sha256']:
            raise ValueError('PS5 kernel configuration changed while snapshotting')
        fragment += b'\n' + ps5
    if args.thp:
        thp = (ROOT / 'config/lkl-ps5-thp.config').read_bytes()
        if digest(thp) != inputs['thp_fragment_sha256']:
            raise ValueError('THP kernel configuration changed while snapshotting')
        fragment += b'\n' + thp
    if args.smp:
        smp = (ROOT / 'config/lkl-smp.fragment').read_bytes()
        if digest(smp) != inputs['smp_fragment_sha256']:
            raise ValueError('SMP kernel configuration changed while snapshotting')
        fragment += b'\n' + smp
    if args.diag:
        diag = (ROOT / 'config/lkl-ps5-hung-task.fragment').read_bytes()
        if digest(diag) != inputs['ps5_hung_task_fragment_sha256']:
            raise ValueError('PS5 hung-task diagnostic config changed while snapshotting')
        fragment += b'\n' + diag
    usb = b''
    if args.usb:
        usb = (ROOT / 'config/lkl-usb.fragment').read_bytes()
        if digest(usb) != inputs['usb_fragment_sha256']:
            raise ValueError('USB kernel configuration changed while snapshotting')
        fragment += b'\n' + usb
    if args.release:
        release = (ROOT / 'config/lkl-release.fragment').read_bytes()
        if digest(release) != inputs['release_fragment_sha256']:
            raise ValueError('release kernel configuration changed while snapshotting')
        fragment += b'\n' + release

    def build(entry):
        src = materialize(entry, args.source, commit, ROOT / 'kernel', inputs)
        obj = entry / 'kernel'
        obj.mkdir()
        config = (src / 'arch/lkl/configs/defconfig').read_bytes() + b'\n' + fragment
        config += (b'\nCONFIG_LKL_HOST_FREEBSD_KERNEL=y\n' if args.host_mode == 'kernel'
                   else b'\n# CONFIG_LKL_HOST_FREEBSD_KERNEL is not set\n')
        (obj / '.config').write_bytes(config)
        command = ['make', '-C', str(src), 'O=' + str(obj), 'ARCH=lkl', 'CC=' + args.cc,
                   'KCFLAGS=' + args.kcflags]
        if compiler_cache := os.environ.get('CORE_COMPILER_CACHE'):
            command[-2] = 'CC=' + compiler_cache + ' ' + args.cc
            command.extend((f"HOSTCC={compiler_cache} {os.environ.get('HOSTCC', 'gcc')}",
                            f"HOSTCXX={compiler_cache} {os.environ.get('HOSTCXX', 'g++')}"))
        run(*command, 'olddefconfig')
        required = (ROOT / 'config/required-kernel-options.txt').read_text()
        if args.host_mode == 'kernel':
            required += '\nCONFIG_STACKTRACE=y\nCONFIG_ARCH_STACKWALK=y\n'
            required += 'CONFIG_TRACEPOINTS=n\nCONFIG_LKL_PROFILING=n\n' if args.release else 'CONFIG_FTRACE_SYSCALLS=y\n'
        if args.ps5_kernel:
            required += '\nCONFIG_LKL_EXT_USER_STATS=' + ('n' if args.release else 'y')
            required += '\nCONFIG_LKL_VMALLOC_WINDOW_MB=576\nCONFIG_LKL_PS5_SCANOUT_CONTIG=y\nCONFIG_INPUT_JOYDEV=y\n'      # the PS5 guest's gamepad needs a /dev/input/js* node (Chromium/CEF, Firefox, GLFW enumerate joydev)
        if args.thp:
            required += '\nCONFIG_LKL_EXT_USER_THP=y\nCONFIG_TRANSPARENT_HUGEPAGE=y\n'
        if args.smp:
            required += '\nCONFIG_LKL_SMP=y\nCONFIG_SMP=y\nCONFIG_NR_CPUS=16\n'
        if args.diag:
            required += '\nCONFIG_DETECT_HUNG_TASK=y\nCONFIG_DEFAULT_HUNG_TASK_TIMEOUT=5\n'
            required += 'CONFIG_SCHED_DEBUG=y\nCONFIG_SLUB_DEBUG=y\nCONFIG_DEBUG_INFO_DWARF4=y\n'
        else:
            required += '\nCONFIG_SCHED_DEBUG=n\nCONFIG_SLUB_DEBUG=n\nCONFIG_DEBUG_INFO_NONE=y\nCONFIG_DETECT_HUNG_TASK=y\nCONFIG_DEFAULT_HUNG_TASK_TIMEOUT=5\n'      # SLUB_DEBUG=y (/proc/slabinfo, D2) only in the --diag branch above
        required += '\n' + containers.decode() + '\n' + usb.decode()      # every option these fragments ask for must take effect
        missing = missing_required((obj / '.config').read_text(), required)
        if missing:
            raise ValueError('effective kernel config lacks required options (unmet dependency or removed from the fragment): ' + ' '.join(missing))
        run(*command, '-j' + args.jobs, 'all')
        export_builtin_metadata(entry, obj)
        (obj / '.lkl-kcflags').write_text(args.kcflags)
        if inputs != identity(ROOT, commit, baseline, args.host_mode, args.kcflags, toolchain, environment, *variant):
            raise ValueError('kernel inputs changed during build; cache entry not published')

    cache = KernelCache(args.cache, int(args.cache_gb * 1024 ** 3))
    print(json.dumps(cache.use(inputs, args.output.resolve(), build), sort_keys=True), flush=True)

if __name__ == '__main__':
    main()
