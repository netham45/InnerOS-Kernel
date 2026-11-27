#!/usr/bin/env python3
"""Nested gamescope (Wayland backend) on ps5wl, FreeBSD tier, Arch guest (current gamescope, Mesa >= 26): the B17 'nested gamescope' row.

    core-gamescope-nested.py --slot N --tier 14 --blob BLOB [--output F]

The nested backend REQUIRES wp_presentation, zwp_relative_pointer_manager_v1 and zwp_pointer_constraints_v1 on the outer compositor (gamescope src/Backends/WaylandBackend.cpp Init());
ps5wl gained them for this row (compositor/tests/gamescope-protocols.sh pins their behaviour on the host).  Rows: ps5wl up with its globals, gamescope starts under ps5wl with a Vulkan
client (vkcube) on the Venus adapter, the outer screen shows the cube (distinct colours), the S1 dma-buf counters moved, nothing leaked after.  GS_PROTON=1 adds the Proton row: Valley 1.0 under Proton-GE (not Steam Proton) run INSIDE the nested gamescope (the game on gamescope's Xwayland, gamescope's WSI layer), benchmark started and read through the
outer screen (fixtures/wineapps/heaven-wayland.sh with GAMESCOPE=1).  Hold: WINEV_HOLD_FILE (core-wine-venus.hold).
"""
import importlib.util
import os
import re
import sys
import tarfile
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
os.environ.setdefault('WINEV_OUTER', '1')


def load(name, filename):
    spec = importlib.util.spec_from_file_location(name, HERE / filename)
    module = importlib.util.module_from_spec(spec)
    sys.modules[name] = module
    spec.loader.exec_module(module)
    return module


wa = load('core_wine_arch_for_gs', 'core-wine-arch.py')
cw, kw, cs, cb, k5 = wa.cw, wa.kw, wa.cs, wa.cb, wa.k5
GS_SH = cw.ROOT / 'fixtures/wineapps/gamescope-nested.sh'
PROTON = os.environ.get('GS_PROTON') == '1'
LIB32 = ' lib32-glibc lib32-vulkan-virtio lib32-vulkan-icd-loader lib32-libx11 lib32-libxext lib32-wayland lib32-libxkbcommon lib32-freetype2 lib32-gnutls lib32-alsa-lib lib32-fontconfig lib32-libxcursor lib32-libxrandr lib32-libxi lib32-libxcomposite lib32-libxfixes lib32-mesa lib32-gcc-libs lib32-libpulse lib32-libusb lib32-libunwind'
PACKAGES = 'wayland-utils gamescope vulkan-virtio vulkan-tools mesa-utils imagemagick wayland wayland-protocols gcc libxkbcommon strace curl'


def verdict(q, name, condition, details=None):
    return q.gate(name, lambda: q.check(name, condition, details))


def gpu_stats(q, step):
    rows = q.control(step, 'gpu', 'stats')
    return next((r for r in rows if r.get('operation') == 'gpu'), {})


def gate(q):
    q.wait_ssh()
    q.grow_root()
    q.native_server_dir_setup()
    cw.setup_outer(q)
    if PROTON:        # Proton-GE's Wine is the old-style 32-bit-capable build: it needs a 32-bit userland ([multilib])
        q.gssh('enable-multilib', "sudo -n sed -i '/^#\\[multilib\\]/{s/^#//;n;s/^#//}' /etc/pacman.conf && grep -A1 '^\\[multilib\\]' /etc/pacman.conf", 60)
    q.gssh('pkg-update', 'sudo -n pacman -Sy --noconfirm', 900)
    q.gssh('pkg-install', f'{wa.PACMAN} {PACKAGES}' + (LIB32 + ' tesseract tesseract-data-eng' if PROTON else ''), 3600)
    versions = q.gssh('versions', 'pacman -Q gamescope mesa vulkan-virtio vulkan-tools 2>&1', 120, required=False)
    q.emit(dict(kind='diagnostic', step='versions', output=versions))
    vk = q.gssh('vulkaninfo', 'vulkaninfo 2>/dev/null | grep -E "^GPU|deviceName|driverName|deviceType|VK_KHR_external_memory_fd|VK_EXT_external_memory_dma_buf|VK_EXT_image_drm_format_modifier" | head -20', 120, required=False)
    q.emit(dict(kind='diagnostic', step='vulkaninfo', output=vk))
    verdict(q, 'gs-venus-dmabuf-extensions', 'venus' in vk.lower() and 'VK_EXT_external_memory_dma_buf' in vk and 'VK_KHR_external_memory_fd' in vk, vk)
    q.gscp_text('gs-guest-script', cw.GUEST_SH.read_text(), '/tmp/wine-venus-guest.sh')
    q.gscp_text('gs-run-script', GS_SH.read_text(), '/tmp/gamescope-nested.sh')
    q.gscp_text('gs-click-src', cw.CLICK_C.read_text(), '/tmp/wl_click.c')
    q.gscp_text('gs-capture-src', kw.CAPTURE_C.read_text(), '/tmp/wlc-src.c')
    protos = tarfile.open(kw.PS5WAYLAND / '.cache/deps/wlroots-0.20.2.tar.gz')
    for xml in (kw.WLR_XML, 'wlr-virtual-pointer-unstable-v1.xml'):
        q.gscp_text('gs-proto-' + xml[:12], protos.extractfile('wlroots-0.20.2/protocol/' + xml).read().decode(), '/tmp/' + xml)
    out = q.gssh('tools-build', 'sh /tmp/wine-venus-guest.sh tools', 300, required=False)
    verdict(q, 'gs-tools-built', 'tools-built' in out, out[-400:])
    reg = q.gssh('outer-registry', f'XDG_RUNTIME_DIR=/tmp/wvrt WAYLAND_DISPLAY={kw.OUTER_GUEST} timeout 20 wayland-info 2>/dev/null | grep -E "interface: .(wp_presentation|zwp_relative_pointer_manager_v1|zwp_pointer_constraints_v1|zwp_linux_dmabuf_v1|wp_viewporter)" | sed "s/,.*//" || true', 60, required=False)
    q.emit(dict(kind='diagnostic', step='outer-registry', output=reg))
    before = gpu_stats(q, 'gpu-stats-before')
    out = q.gssh('gamescope-run', f'OUTER={kw.OUTER_GUEST} OUT=/tmp/gs-out CLIENT=vkcube bash /tmp/gamescope-nested.sh 60 2>&1 | grep -a GAMESCOPE_RESULT', 600, required=False)
    q.emit(dict(kind='diagnostic', step='gamescope-output', output=out[-3000:]))
    verdict(q, 'gs-nested-started', 'alive=none' not in out and 'alive=' in out and "Couldn't create Wayland objects" not in out, out[-1500:])
    verdict(q, 'gs-nested-cube-on-outer', re.search(r'up=1', out) is not None, out[-1500:])
    after = gpu_stats(q, 'gpu-stats-after')
    q.emit(dict(kind='diagnostic', step='gpu-stats-delta', before=before, after=after))
    verdict(q, 'gs-dmabuf-imports-moved', after.get('imports', 0) > before.get('imports', 0) or after.get('blobs_created', 0) > before.get('blobs_created', 0), {k: (before.get(k), after.get(k)) for k in ('imports', 'import_errors', 'blobs_created', 'resp_err')})
    if PROTON:
        q.gscp_text('gs-heaven-script', cw.HEAVEN_SH.read_text(), '/tmp/heaven-wayland.sh')
        out = q.gssh('proton-install', 'sh /tmp/wine-venus-guest.sh proton-install', 1800, required=False)
        verdict(q, 'gs-proton-ge-installed', 'proton-installed' in out, out[-500:])
        out = q.gssh('proton-valley-install', f'OUTER={kw.OUTER_GUEST} sh /tmp/wine-venus-guest.sh proton-valley-install', 3000, required=False)
        verdict(q, 'gs-proton-valley-installed', 'valley-installed' in out, out[-600:])
        before = gpu_stats(q, 'gpu-stats-before-valley')
        out = q.gssh('proton-valley-gamescope-run', f'OUTER={kw.OUTER_GUEST} GAMESCOPE=1 PROTON_DIR=/opt/proton-ge PROJECT=Valley OUT=/tmp/valley-gs-out bash /tmp/heaven-wayland.sh 1 direct3d11 2>&1 | grep -aE "VALLEY_|exited|crashed"', 4 * 3600, required=False)
        q.emit(dict(kind='diagnostic', step='proton-valley-gamescope-output', output=out[-3000:]))
        verdict(q, 'gs-proton-valley-under-gamescope', 'VALLEY_RESULT' in out and 'FAIL' not in out and 'score=' in out, out[-1200:])
        after = gpu_stats(q, 'gpu-stats-after-valley')
        q.emit(dict(kind='diagnostic', step='gpu-stats-delta-valley', before=before, after=after))
    dm = q.gssh('gs-dmesg', "sudo -n dmesg | grep -E 'response 0x|virtio_gpu|\\*ERROR\\*' | head -60", 60, required=False)
    q.emit(dict(kind='diagnostic', step='gs-guest-drm-errors', output=dm))      # virtio_gpu_dequeue_ctrl_func logs 'response 0x12xx (command 0x...)' for every error response (the resp_err counter)
    q.gssh('gs-down', 'pkill -x gamescope; sleep 3; true', 60, required=False)
    shots = q.gssh('gs-shots', 'ls -la /tmp/gs-out | head -20', 60, required=False)
    q.emit(dict(kind='diagnostic', step='gs-files', output=shots))
    cw.hold(120)


def main():
    gate_args = sys.argv[1:]
    slot = k5.slot_of(gate_args)

    def default(flag, value):
        if flag not in gate_args and not any(item.startswith(flag + '=') for item in gate_args):
            sys.argv.extend([flag, str(value)])
    default('--output', cb.ROOT / 'artifacts/core-gamescope-nested.jsonl')
    default('--ram-mib', 2048)
    default('--cmdline', k5.KERNEL_CMDLINE)
    q = cs.SessionGate('bridge')
    q.planned = ['session-root-grown', 'gs-venus-dmabuf-extensions', 'gs-tools-built', 'gs-nested-started', 'gs-nested-cube-on-outer', 'gs-dmabuf-imports-moved'] + (['gs-proton-ge-installed', 'gs-proton-valley-installed', 'gs-proton-valley-under-gamescope'] if PROTON else [])
    q.up_args = k5.up_args_for(slot)
    q.extra = dict(ssh_port=k5.ssh_port_for(slot), ready_timeout=int(os.environ.get('K5_READY_TIMEOUT', 900)))
    return q.execute(gate)


if __name__ == '__main__':
    sys.exit(main())
