#!/usr/bin/env python3
"""WoW64 on Venus with a Mesa that has VK_EXT_map_memory_placed (Mesa >= 26.0 venus): the 32-bit D3D11 test under the distribution's own (new-WoW64) wine on Arch Linux.

    core-wine-arch.py --slot N --tier 14 --blob BLOB [--output F]       (the Arch image of scripts/distro, K5_DISTRO=arch)

Why: Wine 11 (dlls/win32u/vulkan.c) maps Vulkan memory for a WoW64 (32-bit) process with VK_EXT_map_memory_placed (+ VK_KHR_map_memory2) or VK_EXT_external_memory_host; Venus of Mesa 25.0.7 / 25.3.6
exposes neither (measured: `Failed to map Vulkan memory: VK_ERROR_OUT_OF_HOST_MEMORY` for every 32-bit program on Venus), Venus of Mesa >= 26.0 has the former (vn_physical_device.c).  Rows: the guest's Mesa
and the Venus device with the extension, the distribution's wine, the 64-bit and the 32-bit D3D11 smoke test through DXVK on the Venus adapter (no environment variable).
"""
import importlib.util
import os
import re
import shlex
import sys
import time
from pathlib import Path

HERE = Path(__file__).resolve().parent
ROOT = HERE.parent
os.environ.setdefault('SESSION_ROOT_GB', '14')
os.environ['K5_DISTRO'] = 'arch'
sys.path.insert(0, str(HERE / 'distro'))
import guest_image
os.environ.setdefault('LKL_SSH_USER', guest_image.manifest('arch')['ssh_user'])
os.environ.setdefault('SESSION_USER', os.environ['LKL_SSH_USER'])
os.environ.setdefault('WINEV_OUTER', '0')
PROTON = os.environ.get('WINEA_PROTON') == '1'        # Proton-GE row: ps5wl as the outer, Valley through `proton run`, presented on the outer


def load(name, filename):
    spec = importlib.util.spec_from_file_location(name, HERE / filename)
    module = importlib.util.module_from_spec(spec)
    sys.modules[name] = module
    spec.loader.exec_module(module)
    return module


cw = load('core_wine_venus_for_arch', 'core-wine-venus.py')
kw, cs, cb, k5, common = cw.kw, cw.cs, cw.cb, cw.k5, cw.common
PACMAN = 'sudo -n pacman -S --noconfirm --needed'
PACKAGES = 'wine vulkan-virtio vulkan-tools mingw-w64-gcc xorg-server-xvfb xorg-xauth curl zstd strace' + (' tesseract tesseract-data-eng imagemagick wayland wayland-protocols gcc libxkbcommon xdotool lib32-glibc lib32-vulkan-virtio lib32-vulkan-icd-loader lib32-libx11 lib32-libxext lib32-wayland lib32-libxkbcommon lib32-freetype2 lib32-gnutls lib32-alsa-lib lib32-fontconfig lib32-libxcursor lib32-libxrandr lib32-libxi lib32-libxcomposite lib32-libxfixes lib32-mesa lib32-gcc-libs lib32-libpulse lib32-libusb lib32-libunwind' if PROTON else '')


def verdict(q, name, condition, details=None):
    return q.gate(name, lambda: q.check(name, condition, details))


def gate(q):
    q.wait_ssh()
    q.grow_root()
    q.native_server_dir_setup()
    if PROTON:
        cw.setup_outer(q)
    if PROTON:        # Proton-GE's Wine is the old-style 32-bit-capable build: it needs a 32-bit userland ([multilib])
        q.gssh('enable-multilib', "sudo -n sed -i '/^#\\[multilib\\]/{s/^#//;n;s/^#//}' /etc/pacman.conf && grep -A1 '^\\[multilib\\]' /etc/pacman.conf", 60)
    q.gssh('pkg-update', 'sudo -n pacman -Sy --noconfirm', 900)
    q.gssh('pkg-install', f'{PACMAN} {PACKAGES}', 3600)
    versions = q.gssh('arch-versions', 'pacman -Q mesa vulkan-virtio wine 2>&1; wine --version 2>&1 | head -1; ls /usr/lib/wine 2>&1 | tr "\\n" " "', 120, required=False)
    q.emit(dict(kind='diagnostic', step='arch-versions', output=versions))
    q.gscp_text('wine-guest-script', cw.GUEST_SH.read_text(), '/tmp/wine-venus-guest.sh')
    q.gscp_text('wine-d3d11-src', (cw.ROOT / 'fixtures/wineapps/d3d11_test.c').read_text(), '/tmp/d3d11_test.c')
    pin = cw.pins()
    out = q.gssh('wine-install', ' '.join(f'{k}={shlex.quote(v)}' for k, v in pin.items()) + ' WINE_FLAVOR=distro sh /tmp/wine-venus-guest.sh install', 3000, required=False)
    q.check('arch-dxvk-pin-fetched', 'wine-installed' in out, out[-500:])
    vk = q.gssh('vulkaninfo', 'vulkaninfo 2>/dev/null | grep -E "^GPU|deviceName|driverName|deviceType|VK_EXT_map_memory_placed|VK_EXT_external_memory_host|VK_KHR_map_memory2" | head -20', 120, required=False)
    q.emit(dict(kind='diagnostic', step='vulkaninfo-arch', output=vk))
    verdict(q, 'arch-venus-device-listed', 'Venus' in vk and 'venus' in vk.lower(), vk)
    mesa = re.search(r'mesa (?:\d+:)?(\d+)\.(\d+)', versions)
    verdict(q, 'arch-mesa-ge-26', bool(mesa) and int(mesa.group(1)) >= 26, versions)
    venus_block = vk.split('GPU1')[0] if 'GPU1' in vk else vk
    verdict(q, 'arch-venus-map-memory-placed', 'VK_EXT_map_memory_placed' in venus_block, venus_block)
    out = q.gssh('wine-d3d11-matrix', 'WINE_BIN=/usr/bin sh /tmp/wine-venus-guest.sh d3d11-matrix', 1800, required=False)
    q.emit(dict(kind='diagnostic', step='d3d11-matrix-output', output=out[-3000:]))
    verdict(q, 'arch-d3d11-64-venus', re.search(r'D3D11-64 rc=0 D3D11_RESULT PASS .*adapter=Virtio-GPU_Venus', out) is not None, out[-900:])
    verdict(q, 'arch-d3d11-32-wow64-venus', re.search(r'D3D11-32 rc=0 D3D11_RESULT PASS .*adapter=Virtio-GPU_Venus', out) is not None, out[-1200:])
    if PROTON:
        import tarfile
        q.gscp_text('wine-click-src', cw.CLICK_C.read_text(), '/tmp/wl_click.c')
        q.gscp_text('wine-capture-src', kw.CAPTURE_C.read_text(), '/tmp/wlc-src.c')
        protos = tarfile.open(kw.PS5WAYLAND / '.cache/deps/wlroots-0.20.2.tar.gz')
        for xml in (kw.WLR_XML, 'wlr-virtual-pointer-unstable-v1.xml'):
            q.gscp_text('wine-proto-' + xml[:12], protos.extractfile('wlroots-0.20.2/protocol/' + xml).read().decode(), '/tmp/' + xml)
        q.gscp_text('wine-heaven-wl-script', cw.HEAVEN_SH.read_text(), '/tmp/heaven-wayland.sh')
        out = q.gssh('wine-tools-build', 'sh /tmp/wine-venus-guest.sh tools', 300, required=False)
        verdict(q, 'arch-tools-built', 'tools-built' in out, out[-400:])
        out = q.gssh('proton-install', 'sh /tmp/wine-venus-guest.sh proton-install', 1800, required=False)
        verdict(q, 'arch-proton-ge-installed', 'proton-installed' in out, out[-500:])
        out = q.gssh('proton-valley-install', f'OUTER={kw.OUTER_GUEST} sh /tmp/wine-venus-guest.sh proton-valley-install', 3000, required=False)
        verdict(q, 'arch-proton-valley-installed', 'valley-installed' in out, out[-600:])
        out = q.gssh('proton-valley-run', f'OUTER={kw.OUTER_GUEST} PROTON_DIR=/opt/proton-ge PROJECT=Valley OUT=/tmp/valley-proton-out RUNS=2 bash /tmp/heaven-wayland.sh 2 direct3d11 2>&1 | grep -aE "VALLEY_|exited|crashed"', 4 * 3600, required=False)
        q.emit(dict(kind='diagnostic', step='proton-valley-output', output=out[-3000:]))
        verdict(q, 'arch-proton-valley-venus-presented', 'VALLEY_RESULT' in out and 'FAIL' not in out and 'score=' in out, out[-1200:])
    cw.hold(120)
    q.gssh('wine-down', 'WINEPREFIX=$HOME/.wine /usr/bin/wineserver -k; true', 60, required=False)


def main():
    gate_args = sys.argv[1:]
    slot = k5.slot_of(gate_args)

    def default(flag, value):
        if flag not in gate_args and not any(item.startswith(flag + '=') for item in gate_args):
            sys.argv.extend([flag, str(value)])
    default('--output', cb.ROOT / 'artifacts/core-wine-arch.jsonl')
    default('--ram-mib', 2048)
    default('--cmdline', k5.KERNEL_CMDLINE)
    q = cs.SessionGate('bridge')
    q.planned = ['session-root-grown', 'arch-dxvk-pin-fetched', 'arch-venus-device-listed', 'arch-mesa-ge-26', 'arch-venus-map-memory-placed', 'arch-d3d11-64-venus', 'arch-d3d11-32-wow64-venus'] + (['arch-tools-built', 'arch-proton-ge-installed', 'arch-proton-valley-installed', 'arch-proton-valley-venus-presented'] if PROTON else [])
    q.up_args = k5.up_args_for(slot)
    q.extra = dict(ssh_port=k5.ssh_port_for(slot), ready_timeout=int(os.environ.get('K5_READY_TIMEOUT', 900)))
    return q.execute(gate)


if __name__ == '__main__':
    sys.exit(main())
