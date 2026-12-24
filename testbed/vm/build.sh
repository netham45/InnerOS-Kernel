#!/bin/sh
# FreeBSD slot VM, as root: build one side's native pieces from the trees staged under /home/builder/tb/SIDE.
#   build.sh SIDE
# loader module (LKL_CORE_TEST=1, against the blob's frozen ABI bundle), lklctl, gpud host build (--virgl-gl),
# the pool layer; for `new` also Mesa (Zink + lavapipe) with the deps/mesa patch series (mesa.sh).
set -eu
side=$1
tb=/home/builder/tb
base=$tb/$side
tree=$base/lkl-freebsd
blob=$tree/build/tb-$side
[ -f "$blob/lkl-core.bin" ] && [ -f "$blob/bundle/manifest.json" ]
cp -R "$blob/bundle/." "$tree/"
make -C "$tree/kmod/lkl_loader" clean >/dev/null
make -C "$tree/kmod/lkl_loader" LKL_CORE_TEST=1
# lklctl's balloon e2e command compiles gpud's headers; the tree carries a stale copy, staged from the frontend tree the
# way scripts/balloon-gpu-e2e-headers.py does (HEAD cca775530's copy does not match its own balloon_gpu_e2e.c).
if [ -d "$tree/tools/lklctl/gpu_e2e" ]; then
    for header in ps5_balloon_gpud.h ps5_balloon_heap.h ps5_balloon_policy.h; do
        cp "$base/ps5_wayland/gpu-server/core/$header" "$tree/tools/lklctl/gpu_e2e/$header"
    done
fi
make -C "$tree/tools/lklctl" clean all
if [ "$side" = new ]; then
    sh "$tb/testbed/vm/mesa.sh" "$base"
fi
cd "$base/ps5_wayland"
if [ "$side" = new ]; then
    # gpud's virgl renderer finds EGL/GL through pkg-config: the patched Mesa, not the distro's.
    export PKG_CONFIG_PATH="$base/mesa/install/lib/pkgconfig:$base/mesa/install/libdata/pkgconfig"
fi
env PS5WL_BUILD_ENV=1 JOBS="$(sysctl -n hw.ncpu)" python3 gpu-server/build.py host --virgl-gl
test -x build/gpud/host/gpud-host
mkdir -p "$base/layer"
cc -O2 -g -Wall -Wextra -Werror -shared -fPIC -I/usr/local/include -o "$base/layer/libtb_pool_layer.so" \
    "$tb/testbed/layer/tb_pool_layer.c" -L/usr/local/lib -Wl,--no-as-needed -lvulkan -lpthread
sed "s|@LIBRARY@|$base/layer/libtb_pool_layer.so|" "$tb/testbed/layer/VK_LAYER_TESTBED_pool.json.in" > "$base/layer/VK_LAYER_TESTBED_pool.json"
cc -O2 -Wall -Wextra -Werror -o "$base/layer/tb-wire" "$tb/testbed/vm/tb-wire.c"
echo "BUILD_OK side=$side blob_sha256=$(sha256 -q "$blob/lkl-core.bin")"
