#!/bin/sh
# FreeBSD slot VM, as root: builds one piece of the desktop check from the sources staged under /home/builder/tb/src; what the check needs
# of it goes to /home/builder/tb/NAME (check.py keeps those directories on kvmhost, so each version is built once).
#   pieces.sh mesa NAME              Zink and lavapipe with the tree's own patches (testbed/vm/mesa.sh), and RADV's functions for the layer
#   pieces.sh core NAME              loader module and lklctl for the blob in src/NAME/build/dgate
#   pieces.sh frontend NAME MESA CORE PROFILE   the compositor with gpud inside it, the Vulkan layer
set -eu
kind=$1 name=$2
tb=/home/builder/tb
src=$tb/src/$name
out=$tb/$name
mkdir -p "$out"
case $kind in
mesa)
    # the libraries carry their install path: they are built where they stay
    ln -sfn "$src" "$out/ps5_wayland"
    # Zink's scanout export and shader cache are compiled in as on the console.
    cc -c -O2 -fPIC -Wall "$tb/testbed/desktop/vm/mesa_heap.c" -o "$out/heap.o" && ar rcs "$out/heap.a" "$out/heap.o"          # an archive: it is on the command line twice
    heap="'$out/heap.a'$(printf ",'-Wl,--wrap=%s'" malloc calloc realloc reallocarray free posix_memalign aligned_alloc malloc_usable_size)"
    TB_MESA_ARGS="-Dshader-cache=enabled -Dc_args=-DPS5WL_PS5_SCANOUT=1 -Dcpp_args=-DPS5WL_PS5_SCANOUT=1 -Dc_link_args=[$heap] -Dcpp_link_args=[$heap]" sh "$tb/testbed/vm/mesa.sh" "$out" ||
        { tail -25 "$out/mesa/build/meson-logs/meson-log.txt"; exit 1; }
    cp "$out/mesa/src/src/vulkan/registry/vk.xml" "$out/mesa/install/vk.xml"
    cp "$out/mesa/src/include/GL/mesa_glinterop.h" "$out/mesa/install/include/GL/"
    mkdir -p "$out/layer-src"
    python3 "$tb/testbed/desktop/layer/radv_retire.py" "$out/mesa/src" "$out/layer-src/radv_retire.inc"
    rm -rf "$out/mesa/src" "$out/mesa/build" "$out/mesa/recipe" "$out/ps5_wayland"
    ;;
core)
    blob=$src/build/dgate
    cp -R "$blob/bundle/." "$src/"
    make -C "$src/kmod/lkl_loader" clean >/dev/null
    make -C "$src/kmod/lkl_loader" LKL_CORE_TEST=1
    make -C "$src/tools/lklctl" clean all
    cp "$blob/lkl-core.bin" "$src/kmod/lkl_loader/lkl_loader.ko" "$src/tools/lklctl/lklctl" "$out/"
    cp -R "$src/core/include" "$out/"
    ;;
frontend)
    mesa=$tb/$3
    ln -sfn "$mesa/mesa/install" "$out/mesa"
    mkdir -p "$out/layer"
    cc -O2 -g -Wall -Wextra -Werror -shared -fPIC -I/usr/local/include -I"$mesa/layer-src" -o "$out/layer/libtb_pool_layer.so" \
        "$tb/testbed/desktop/layer/tb_pool_layer.c" -L/usr/local/lib -Wl,--no-as-needed -lvulkan -lpthread
    sed "s|@LIBRARY@|$out/layer/libtb_pool_layer.so|" "$tb/testbed/desktop/layer/VK_LAYER_TESTBED_pool.json.in" > "$out/layer/VK_LAYER_TESTBED_pool.json"
    python3 "$tb/testbed/desktop/vm/compositor.py" "$src" "$mesa/mesa/install" "$tb/$4/include" "$out" "${5:-profiled}"
    rm -rf "$out/bed-build"
    ;;
*) echo "unknown piece $kind" >&2; exit 2 ;;
esac
echo "PIECE_OK $kind $name"
