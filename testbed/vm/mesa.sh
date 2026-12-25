#!/bin/sh
# FreeBSD slot VM, as root: the new side's Mesa for gpud: Zink (OpenGL on Vulkan) + lavapipe, from the pinned
# (GLX is built too: gpud's libepoxy asks libGL for glXGetCurrentContext before it settles on EGL.)
# Mesa archive with the pacbrew recipe and the deps/mesa patch series applied in deps/mesa/build.py's order, then mesa-patches/: upstream's fixes for
# lavapipe alone (11c038d6400f, 62ff591f62f4, 4b77e30964fa, 663762346ce8: it crashed when several programs started at once), which the PS5 has no use for.
#   mesa.sh BASE      (BASE = /home/builder/tb/new; installs into BASE/mesa/install)
# TB_MESA_ARGS (environment): more meson options.
set -eu
base=$1
pw=$base/ps5_wayland
m=$base/mesa
mkdir -p "$m"
env ASSUME_ALWAYS_YES=yes pkg install -y llvm19 py312-mako py312-packaging glslang bison libdrm libelf libX11 libxcb libXext \
    libXfixes libXxf86vm libxshmfence libXrandr libXdamage xorgproto >/dev/null
for try in 1 2 3 4 5; do            # a download that hangs is not a result
archives=$(cd "$pw" && python3 -c "
import sys; sys.path.insert(0, 'deps')
from sources import PINS, fetch
print(fetch(PINS['mesa']), fetch(PINS['pacbrew-mesa']), PINS['mesa']['source_dir'], PINS['pacbrew-mesa']['source_dir'])") && break
sleep 20
done
set -- $archives
mesa_tar=$1 recipe_tar=$2 mesa_dir=$3 recipe_dir=$4
own=$(cd "$(dirname "$0")" && pwd)/mesa-patches
digest=$(cat "$mesa_tar" "$recipe_tar" "$pw"/deps/mesa/patches/*.patch "$own"/*.patch | sha256 -q)
if [ ! -f "$m/src/.tb-digest" ] || [ "$(cat "$m/src/.tb-digest")" != "$digest" ]; then
    rm -rf "$m/src" "$m/recipe" "$m/build" "$m/install"
    mkdir -p "$m/unpack" "$m/recipe"
    tar -xf "$mesa_tar" -C "$m/unpack"
    mv "$m/unpack/$mesa_dir" "$m/src"
    rmdir "$m/unpack"
    tar -xf "$recipe_tar" -C "$m/recipe"
    for patch in "$m/recipe/$recipe_dir"/mesa/*.patch "$pw"/deps/mesa/patches/*.patch "$own"/*.patch; do
        patch -d "$m/src" --batch -p1 -i "$patch" >/dev/null
    done
    echo "$digest" > "$m/src/.tb-digest"
fi
cat > "$m/native.ini" <<EOF
[binaries]
llvm-config = '/usr/local/bin/llvm-config19'
EOF
options_digest=$( { sed -n '/^    meson setup/,/^fi/p' "$0"; echo "${TB_MESA_ARGS:-}"; } | sha256 -q)
if [ ! -f "$m/build/.tb-options" ] || [ "$(cat "$m/build/.tb-options")" != "$options_digest" ]; then rm -rf "$m/build" "$m/install"; fi
if [ ! -f "$m/build/build.ninja" ]; then
    meson setup "$m/build" "$m/src" --native-file "$m/native.ini" --prefix="$m/install" --libdir=lib \
        --buildtype=release --wrap-mode=nofallback -Dauto_features=disabled \
        -Dgallium-drivers=zink -Dvulkan-drivers=swrast -Dplatforms=x11 -Degl-native-platform=surfaceless \
        -Degl=enabled -Dgbm=disabled -Dglx=dri -Dopengl=true -Dgles1=disabled -Dgles2=enabled \
        -Dllvm=enabled -Dshared-llvm=enabled -Dzlib=enabled -Dshader-cache=disabled -Dexpat=disabled \
        -Dxmlconfig=disabled -Dbuild-tests=false -Dvulkan-layers= -Dvideo-codecs= -Dlibunwind=disabled \
        -Dzstd=disabled -Dvalgrind=disabled ${TB_MESA_ARGS:-}
fi
echo "$options_digest" > "$m/build/.tb-options"
meson compile -C "$m/build" -j "$(sysctl -n hw.ncpu)"
meson install -C "$m/build" --no-rebuild >/dev/null
test -f "$m/install/share/vulkan/icd.d/lvp_icd.x86_64.json"
echo "MESA_OK $(cat "$m/src/.tb-digest")"
