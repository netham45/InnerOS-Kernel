#!/bin/bash
# runs inside ubuntu:24.04 (podman), /w = this directory
set -x
set -e
export DEBIAN_FRONTEND=noninteractive
apt-get update -qq
for p in libffi-dev libexpat1-dev libxml2-dev git ca-certificates build-essential meson ninja-build pkg-config cmake glslang-tools python3 libx11-dev libxdamage-dev libxcomposite-dev libxrender-dev libxext-dev libxfixes-dev libxxf86vm-dev libxtst-dev libxres-dev libxmu-dev libxcursor-dev libxi-dev libxkbcommon-dev libx11-xcb-dev libdrm-dev libvulkan-dev libwayland-dev wayland-protocols libcap-dev libsdl2-dev libinput-dev libpipewire-0.3-dev libavif-dev libdisplay-info-dev libliftoff-dev libeis-dev libdecor-0-dev libseat-dev libgbm-dev libpixman-1-dev libudev-dev hwdata libxcb-ewmh-dev libxcb-icccm4-dev libxcb-composite0-dev libxcb-res0-dev libxcb-xfixes0-dev libxcb-render-util0-dev libxcb-present-dev libxcb-dri3-dev libxcb-shm0-dev libxcb-errors-dev libxcb-xinput-dev libglm-dev libstb-dev libluajit-5.1-dev libbenchmark-dev libegl-dev libgles-dev spirv-headers libsystemd-dev libwlroots-dev glslang-dev libtomlplusplus-dev; do apt-get install -y -qq $p >/dev/null 2>&1 || echo "MISSING $p"; done
[ -d /w/vkh ] || git clone --depth 1 https://github.com/KhronosGroup/Vulkan-Headers /w/vkh
cmake -S /w/vkh -B /w/vkh/b -DCMAKE_INSTALL_PREFIX=/usr/local >/dev/null && cmake --install /w/vkh/b >/dev/null
grep -m1 "VK_HEADER_VERSION " /usr/local/include/vulkan/vulkan_core.h
if [ ! -f /usr/local/lib/x86_64-linux-gnu/pkgconfig/wayland-server.pc ]; then
  [ -d /w/wayland ] || git clone --depth 1 -b 1.24.0 https://gitlab.freedesktop.org/wayland/wayland.git /w/wayland
  meson setup /w/wayland/b /w/wayland --prefix=/usr/local -Ddocumentation=false -Dtests=false -Ddtd_validation=false >/dev/null && ninja -C /w/wayland/b install >/dev/null
  [ -d /w/wp ] || git clone --depth 1 -b 1.45 https://gitlab.freedesktop.org/wayland/wayland-protocols.git /w/wp
  meson setup /w/wp/b /w/wp --prefix=/usr/local -Dtests=false >/dev/null && ninja -C /w/wp/b install >/dev/null
fi
if [ ! -f /usr/local/lib/x86_64-linux-gnu/pkgconfig/libdrm.pc ]; then
  [ -d /w/drm ] || git clone --depth 1 -b libdrm-2.4.130 https://gitlab.freedesktop.org/mesa/drm.git /w/drm
  meson setup /w/drm/b /w/drm --prefix=/usr/local -Dintel=disabled -Dradeon=disabled -Damdgpu=disabled -Dnouveau=disabled -Dvmwgfx=disabled -Dfreedreno=disabled -Dvc4=disabled -Detnaviv=disabled -Dtests=false -Dman-pages=disabled 2>&1 | tail -3 && ninja -C /w/drm/b install >/dev/null
fi
export PKG_CONFIG_PATH=/usr/local/lib/x86_64-linux-gnu/pkgconfig:/usr/local/share/pkgconfig:/usr/local/lib/pkgconfig
export LD_LIBRARY_PATH=/usr/local/lib/x86_64-linux-gnu
if [ ! -f /usr/local/lib/x86_64-linux-gnu/pkgconfig/xkbcommon.pc ]; then
  [ -d /w/xkb ] || git clone --depth 1 -b xkbcommon-1.8.1 https://github.com/xkbcommon/libxkbcommon.git /w/xkb
  apt-get install -y -qq bison flex libxml2-dev xkb-data >/dev/null 2>&1 || true
  meson setup /w/xkb/b /w/xkb --prefix=/usr/local -Denable-docs=false -Denable-tools=false -Denable-x11=true -Denable-wayland=true >/dev/null && ninja -C /w/xkb/b install >/dev/null
fi
