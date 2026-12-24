#!/bin/sh
# FreeBSD slot VM, as root: start gpud under the pool layer and boot the Ubuntu guest on this side's core.
#   boot.sh SIDE RUN RAM_MIB CAP_MIB REGION_MIB ROOT_IMAGE [GROW_BYTES]
# TB_CMDLINE_EXTRA (environment): core options for the guest command line, e.g. blk_bfs=1 (the console's disk model).
# TB_SCANOUT (environment): WIDTHxHEIGHT of a display for the guest (KMS on virtio-gpu); none without it.
# TB_HOLD_BYTES (environment): the layer never lets go of the first freed import of this size.
# TB_GPUD_KTRACE=1 (environment): trace gpud's system calls, their I/O and path lookups into RUN/gpud.ktrace (ktrace -t cin).
# REGION_MIB: the guest's host-visible blob window. lavapipe has only host-visible memory, so every Venus allocation
# is mapped there; it is as large as the whole pool so that the pool, not the window, is what runs out.
# RUN collects gpud.log, the core ring (core-ring.log), host-samples.jsonl and boot.log. The root image is copied
# into RUN (disposable); GROW_BYTES extends that copy and grows its ext4 at BOOT. Prints BOOT_STATUS=N.
set -u
side=$1 run=$2 ram=$3 cap=$4 region=$5 image=$6 grow=${7:-}
tb=/home/builder/tb
base=$tb/$side
tree=$base/lkl-freebsd
ctl=$tree/tools/lklctl/lklctl
blob=$tree/build/tb-$side/lkl-core.bin
server=/var/run/tb
inputs=/home/builder/lkl-inputs
mkdir -p "$run"
kldstat -q -m lkl_loader && { echo BOOT_STATUS=busy-module; exit 2; }
pkill -f gpud-host; pkill -f testbed/vm/sampler.py
sleep 1
rm -rf "$server"
mkdir -p "$server"

vk_icd=/usr/local/share/vulkan/icd.d/lvp_icd.x86_64.json
mesa_env=
if [ "$side" = new ]; then
    vk_icd=$base/mesa/install/share/vulkan/icd.d/lvp_icd.x86_64.json
    mesa_env="LD_LIBRARY_PATH=$base/mesa/install/lib"
fi
# Zink and Venus both reach lavapipe through the loader, and so through the pool layer.
daemon -f -p "$server/gpud.pid" -o "$run/gpud.log" env $mesa_env \
    PS5WL_GPUD_TEST_VIRGL=1 EGL_PLATFORM=surfaceless MESA_LOADER_DRIVER_OVERRIDE=zink GALLIUM_DRIVER=zink LIBGL_ALWAYS_SOFTWARE=true \
    VK_DRIVER_FILES="$vk_icd" VK_ADD_LAYER_PATH="$base/layer" VK_INSTANCE_LAYERS=VK_LAYER_TESTBED_pool \
    PS5WL_VULKAN_LIBRARY="$base/layer/libtb_pool_layer.so" \
    TB_POOL_CAP_MIB="$cap" TB_POOL_STAT="$server/pool.stat" TB_HOLD_BYTES="${TB_HOLD_BYTES:-}" \
    "$base/ps5_wayland/build/gpud/host/gpud-host" "$server/gpu-0" "$server/render"
for n in $(seq 1 20); do test -S "$server/gpu-0" && break; sleep 0.5; done
test -S "$server/gpu-0" || { tail -40 "$run/gpud.log"; echo BOOT_STATUS=no-gpud; exit 2; }
python3 "$tb/testbed/vm/preflight.py" "$server/gpu-0" >> "$run/boot.log" 2>&1 || { tail -40 "$run/gpud.log"; echo BOOT_STATUS=preflight; exit 2; }
test -s "$server/pool.stat" || { tail -40 "$run/gpud.log"; echo BOOT_STATUS=no-pool-layer; exit 2; }
[ -n "${TB_GPUD_KTRACE:-}" ] && ktrace -i -t cin -f "$run/gpud.ktrace" -p "$(cat "$server/gpud.pid")"
daemon -f -p "$server/sampler.pid" python3 "$tb/testbed/vm/sampler.py" "$server/pool.stat" "$server/gpud.pid" "$run/host-samples.jsonl"

cp "$image" "$run/root.ext4" || exit 2
disk_grow=
if [ -n "$grow" ]; then truncate -s "$grow" "$run/root.ext4" || exit 2; disk_grow=--disk-grow; fi
cp "$inputs/cidata.img" "$run/cidata.img" || exit 2
(umask 077; truncate -s 4G "$run/swap.img") || exit 2
install -m 600 "$blob" /boot/modules/lkl-core.bin || exit 2
kldload "$tree/kmod/lkl_loader/lkl_loader.ko" || exit 2
"$ctl" init || exit 2
daemon -f -p "$server/follower.pid" "$ctl" logs --follow --output "$run/core-ring.log"
echo "$side ram_mib=$ram cap_mib=$cap region_mib=$region image=$image blob_sha256=$(sha256 -q "$blob")" >> "$run/boot.log"
"$ctl" boot --ram-mib "$ram" --cmdline "loglevel=7 ds=nocloud;s=file:///var/lib/cloud/seed/nocloud/${TB_CMDLINE_EXTRA:+ $TB_CMDLINE_EXTRA}" \
    --disk-rw "$run/root.ext4" $disk_grow --disk-ro "$run/cidata.img" --disk-rw "$run/swap.img" --disk-swap \
    --mount-root --root-disk 0 --root-fstype ext4 --mount '1:vfat:/var/lib/cloud/seed/nocloud:ro,nosuid,nodev,noexec,mkdir' \
    --init /sbin/init --init-arg /sbin/init --init-env PATH=/usr/sbin:/usr/bin:/sbin:/bin \
    --init-env SYSTEMD_LOG_LEVEL=info --init-env SYSTEMD_LOG_TARGET=kmsg \
    --netdev --net-address 10.0.2.15 --lease-watchdog-ms 1500 \
    --no-oracle --gpu "$server" gpu-0 --gpu-virgl --gpu-require-server --gpu-region-mib "$region" ${TB_SCANOUT:+--gpu-scanout "$TB_SCANOUT"} >> "$run/boot.log" 2>&1
status=$?
"$ctl" state >> "$run/boot.log" 2>&1
echo "BOOT_STATUS=$status"
