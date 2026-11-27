#!/bin/bash
set -x
apt-get update -qq >/dev/null; apt-get install -y -qq catch2 libbenchmark-dev >/dev/null 2>&1 || true
export PKG_CONFIG_PATH=/w/prefix/lib/x86_64-linux-gnu/pkgconfig:/w/prefix/lib/pkgconfig:/w/prefix/share/pkgconfig:/usr/local/lib/x86_64-linux-gnu/pkgconfig:/usr/local/share/pkgconfig
export LD_LIBRARY_PATH=/w/prefix/lib/x86_64-linux-gnu:/usr/local/lib/x86_64-linux-gnu
if [ ! -f /w/prefix/lib/x86_64-linux-gnu/pkgconfig/xkbcommon.pc ]; then
  rm -rf /w/xkb/b; meson setup /w/xkb/b /w/xkb --prefix=/w/prefix -Denable-docs=false -Denable-tools=false -Denable-x11=false -Denable-wayland=true 2>&1 | tail -5 && ninja -C /w/xkb/b install 2>&1 | tail -2
fi
if ! pkg-config --atleast-version=0.46.0 pixman-1; then
  [ -d /w/pixman ] || git clone --depth 1 -b pixman-0.46.4 https://gitlab.freedesktop.org/pixman/pixman.git /w/pixman
  rm -rf /w/pixman/b; meson setup /w/pixman/b /w/pixman --prefix=/w/prefix -Dtests=disabled -Ddemos=disabled 2>&1 | tail -3 && ninja -C /w/pixman/b install 2>&1 | tail -2
fi
if ! pkg-config --atleast-version=1.47 wayland-protocols; then
  [ -d /w/wp ] || git clone --depth 1 -b 1.47 https://gitlab.freedesktop.org/wayland/wayland-protocols.git /w/wp
  rm -rf /w/wp/b; meson setup /w/wp/b /w/wp --prefix=/w/prefix -Dtests=false 2>&1 | tail -3 && ninja -C /w/wp/b install 2>&1 | tail -2
fi
cd /w/gamescope
git cat-file -e 0be04e4e968e && git checkout -q 0be04e4e968e; git rev-parse HEAD
rm -rf /w/b
meson setup /w/b --prefix=/opt/gamescope --buildtype=release -Dpipewire=disabled -Davif_screenshots=disabled -Dinput_emulation=disabled -Denable_openvr_support=false -Dbenchmark=disabled 2>&1 | tail -25
ninja -C /w/b -j2 2>&1 | tail -30
DESTDIR=/w/inst ninja -C /w/b install 2>&1 | tail -3
