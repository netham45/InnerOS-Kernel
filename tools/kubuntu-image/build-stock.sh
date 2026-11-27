#!/bin/sh
set -eu

# Build only under build/, never the deployed root.img. The retained Podman
# image localhost/ps5-kubuntu-stock-userland:20260926 contains the complete
# installed stock package set (including /ps5-desktop-packages.txt); the
# benchmark builder can use its apt metadata without changing this root.
root=$(CDPATH= cd -- "$(dirname -- "$0")/../.." && pwd -P)
install_recipe=$root/tools/kubuntu-image/stock-install.sh
surgery_recipe=$root/tools/kubuntu-image/stock-surgery.py
lock=$root/sources.lock.json
build=$root/build
out=$build/kubuntu-image/stock
size_mib=12288
base_tar=

usage() {
    echo 'usage: tools/kubuntu-image/build-stock.sh [--size-mib N] [--out DIR] [--base-tar FILE]' >&2
    exit 2
}
while [ "$#" -gt 0 ]; do
    case $1 in
        --size-mib) [ "$#" -ge 2 ] || usage; size_mib=$2; shift 2 ;;
        --out) [ "$#" -ge 2 ] || usage; out=$2; shift 2 ;;
        --base-tar) [ "$#" -ge 2 ] || usage; base_tar=$2; shift 2 ;;
        *) usage ;;
    esac
done
case $size_mib in
    ''|*[!0-9]*) usage ;;
esac
[ "$size_mib" -gt 0 ] || usage
out=$(realpath -m -- "$out")
build=$(realpath -m -- "$build")
case $out in
    "$build"/*) ;;
    *) echo "Output must be inside $build: $out" >&2; exit 1 ;;
esac
[ "$out" != "$build/kubuntu-image" ] || {
    echo 'Output must not be the shared Kubuntu image cache directory' >&2
    exit 1
}
if [ -e "$out" ]; then
    [ -d "$out" ] && [ -z "$(find "$out" -mindepth 1 -print -quit)" ] || {
        echo "Refusing to reuse existing stock output: $out" >&2
        exit 1
    }
fi
stock_image=localhost/ps5-kubuntu-stock-userland:20260926
container=ps5-kubuntu-stock-userland-20260926
if podman image exists "$stock_image" || podman container exists "$container"; then
    echo "Refusing to reuse existing Podman stock image/container ($stock_image / $container)" >&2
    exit 1
fi

# Prefer the already-downloaded dated tar when present, but a clean checkout
# fetches the exact Canonical artifact pinned in sources.lock.json.
if [ -z "$base_tar" ]; then
    base_tar=$build/ps5core-desktop2/ubuntu-root.tar.xz
    [ -f "$base_tar" ] || base_tar=$build/kubuntu-image/ubuntu-root.tar.xz
fi
base_tar=$(realpath -m -- "$base_tar")
case $base_tar in
    "$out"/*|"$out") echo "Base tar must be outside stock output: $base_tar" >&2; exit 1 ;;
esac
if [ ! -f "$base_tar" ]; then
    case $base_tar in
        "$build"/*) ;;
        *) echo "Missing base tar outside build/: $base_tar" >&2; exit 1 ;;
    esac
    mkdir -p "$(dirname -- "$base_tar")"
    download=$base_tar.download
    [ ! -e "$download" ] || { echo "Refusing stale partial download: $download" >&2; exit 1; }
    url=$(python3 -c 'import json,sys; print(json.load(open(sys.argv[1]))["ubuntu"]["url"])' "$lock")
    curl --fail --location --show-error --silent --output "$download" "$url"
    candidate=$download
else
    candidate=$base_tar
fi
python3 - "$lock" "$candidate" <<'PY'
import hashlib
import json
import os
import sys

pin = json.load(open(sys.argv[1]))["ubuntu"]
if pin["build"] != "20260926":
    raise SystemExit("Ubuntu build date differs from the retained stock image tag")
path = sys.argv[2]
expected_size = pin["artifact_size_bytes"]
actual_size = os.path.getsize(path)
if actual_size != expected_size:
    raise SystemExit(f"Ubuntu tar size mismatch: {path}: {actual_size} != {expected_size}")
digest = hashlib.sha256()
with open(path, "rb") as source:
    for block in iter(lambda: source.read(1024 * 1024), b""):
        digest.update(block)
if digest.hexdigest() != pin["sha256"]:
    raise SystemExit(f"Ubuntu tar SHA256 mismatch: {path}")
PY
if [ "$candidate" != "$base_tar" ]; then
    mv -- "$candidate" "$base_tar"
fi

mkdir -p "$out"
# Import every time; do not reuse a previous image or filesystem export whose
# package contents might predate the lock or the installer recipe.
base_image=$(podman import "$base_tar")
podman run --name "$container" --network host \
    -v "$install_recipe:/ps5-install.sh:ro" "$base_image" /bin/bash /ps5-install.sh
[ "$(podman inspect --format '{{.State.ExitCode}}' "$container")" -eq 0 ]
podman commit "$container" "$stock_image"

seed=$out/seed-target
mkdir "$seed"
podman run --rm --network host -v "$seed:/seed-target" "$stock_image" \
    /usr/bin/snap prepare-image --classic --arch=amd64 \
    --snap=snapd --snap=core --snap=bare --snap=core26 \
    --snap=gnome-core26 --snap=mesa-2604 --snap=gtk-common-themes \
    --snap=firefox '' /seed-target
[ -f "$seed/var/lib/snapd/seed/seed.yaml" ] || {
    echo 'Canonical snap seed missing seed.yaml' >&2
    exit 1
}

export_tar=$out/export.tar
[ ! -e "$export_tar" ] || { echo "Refusing stale export: $export_tar" >&2; exit 1; }
podman export -o "$export_tar" "$container"
tree=$out/tree
mkdir "$tree"
podman unshare tar --numeric-owner --xattrs --same-owner -xpf "$export_tar" -C "$tree"
podman unshare cp "$tree/ps5-desktop-packages.txt" "$out/installed-packages.txt"
podman unshare rm "$tree/ps5-desktop-packages.txt"
podman unshare rm -f "$tree/etc/resolv.conf" "$tree/etc/hosts" \
    "$tree/etc/hostname" "$tree/.containerenv" "$tree/run/.containerenv"
podman unshare tar --numeric-owner --xattrs --same-owner -xpf "$base_tar" \
    -C "$tree" etc/resolv.conf etc/hosts etc/hostname
podman unshare python3 "$surgery_recipe" "$tree"
podman unshare mkdir -p "$tree/var/lib/snapd/seed" "$tree/etc/netplan"
podman unshare cp -a "$seed/var/lib/snapd/seed/." "$tree/var/lib/snapd/seed/"
cat > "$tree/etc/netplan/01-network-manager-all.yaml" <<'EOF'
# Let NetworkManager manage all devices on this system
network:
  version: 2
  renderer: NetworkManager
EOF
podman unshare systemctl --root="$tree" disable \
    systemd-networkd.service systemd-networkd-wait-online.service
podman unshare systemctl --root="$tree" enable NetworkManager.service
rm "$export_tar"

used_mib=$(podman unshare du -sm "$tree" | cut -f1)
[ "$size_mib" -ge "$((used_mib + 2048))" ] || {
    echo "Requested $size_mib MiB is below used tree $used_mib MiB + 2048 MiB" >&2
    exit 1
}
out_image=$out/root-kubuntu-stock-essential-${size_mib}m.img
partial=$out_image.partial
[ ! -e "$out_image" ] && [ ! -e "$partial" ] || {
    echo "Refusing existing image or partial image: $out_image" >&2
    exit 1
}
printf 'stock Kubuntu root: used=%s MiB size=%s MiB (sparse)\n' "$used_mib" "$size_mib"
podman unshare mke2fs -q -F -t ext4 -b 4096 -I 256 -m 0 \
    -L ps5-kubuntu -U 5da25a4d-289a-5a0e-bd39-01266733b30b \
    -O has_journal,ext_attr,resize_inode,dir_index,filetype,extent,64bit,flex_bg,sparse_super,large_file,huge_file,dir_nlink,extra_isize,metadata_csum \
    -E lazy_itable_init=0,lazy_journal_init=0,root_owner=0:0 \
    -d "$tree" "$partial" "$((size_mib * 256))"
e2fsck -fn "$partial"
mv -- "$partial" "$out_image"
stat -c '%n %s bytes' "$out_image"
sha256sum "$out_image"
