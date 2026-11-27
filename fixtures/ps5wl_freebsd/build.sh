#!/bin/sh
# Builds ps5-wayland's compositor (compositor/src/ps5wl.c + the pinned wlroots 0.20.2 with its patch set) natively on FreeBSD 14.x for the VM gates: the OUTER compositor of the
# nested-desktop gates is the console's own compositor, which offers zwp_linux_dmabuf_v1 over host memory (patch 0008/0009), not sway.
# Usage: build.sh SRCDIR   (SRCDIR holds wlroots-0.20.2.tar.gz, patches/*.patch, ps5wl.c, keyroute/session/session_cmd/quitprompt .[ch], audio/audio.[ch], audio_stub.c); installs /opt/ps5wl/{bin/ps5wl,lib,...}
set -eux
SRC=${1:-$PWD}
PREFIX=/opt/ps5wl
export ASSUME_ALWAYS_YES=yes
env pkg install -y meson ninja pkgconf wayland wayland-protocols libxkbcommon pixman libdrm libffi expat xkeyboard-config python3 curl evdev-proto
export PKG_CONFIG_PATH="$PREFIX/lib/pkgconfig:$PREFIX/libdata/pkgconfig:${PKG_CONFIG_PATH:-}"
WORK=/tmp/ps5wl-build
rm -rf "$WORK" && mkdir -p "$WORK" && cd "$WORK"
if ! pkg-config --atleast-version=1.24.0 wayland-server; then
    fetch -o wayland.tar.xz https://gitlab.freedesktop.org/wayland/wayland/-/releases/1.24.0/downloads/wayland-1.24.0.tar.xz
    tar xf wayland.tar.xz && cd wayland-1.24.0
    meson setup b --prefix="$PREFIX" -Ddocumentation=false -Dtests=false -Ddtd_validation=false -Dlibraries=true
    ninja -C b install
    cd "$WORK"
fi
tar xf "$SRC/wlroots-0.20.2.tar.gz" && cd wlroots-0.20.2
for f in "$SRC"/patches/*.patch; do patch -p1 -s -i "$f"; done
meson setup b --prefix="$PREFIX" --buildtype=release -Dbackends=[] -Drenderers=[] -Dallocators=[] -Dsession=disabled -Dxwayland=disabled -Dexamples=false \
    -Dcolor-management=disabled -Dlibliftoff=disabled -Dxcb-errors=disabled
ninja -C b install
cd "$WORK"
cc -O2 -g -std=gnu11 -DWLR_USE_UNSTABLE -D_POSIX_C_SOURCE=200809L -D__BSD_VISIBLE=1 -I"$SRC" -I"$SRC/src" $(pkg-config --cflags wlroots-0.20 wayland-server xkbcommon pixman-1 libdrm) \
    "$SRC/ps5wl.c" "$SRC/keyroute.c" "$SRC/session.c" "$SRC/session_cmd.c" "$SRC/quitprompt.c" "$SRC/audio/audio.c" "$SRC/audio_stub.c" -o ps5wl $(pkg-config --libs wlroots-0.20 wayland-server xkbcommon pixman-1) -Wl,-rpath,"$PREFIX/lib" -lm -lpthread
mkdir -p "$PREFIX/bin" && cp ps5wl "$PREFIX/bin/ps5wl"
echo PS5WL_BUILT "$PREFIX/bin/ps5wl"
