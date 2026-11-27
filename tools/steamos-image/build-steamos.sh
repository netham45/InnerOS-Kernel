#!/bin/sh
set -eu

# Build the stock-SteamOS PS5 guest root image (whole-disk ext4, no partition table) from Valve's official recovery image.
# Everything lives under build/; nothing touches the console, the host kernel or any mount (rootless: podman unshare, e2fsprogs).
#   tools/steamos-image/build-steamos.sh [--size-mib N] [--out DIR] [--pubkey FILE] [--no-ubuntu-alias] [--session gaming|desktop] [--keep-work]
root=$(CDPATH= cd -- "$(dirname -- "$0")/../.." && pwd -P)
here=$root/tools/steamos-image
build=$root/build
work=$build/steamos-image
dl=$work/dl                       # immutable official download (read-only file)
out=$work/out
size_mib=12288
pubkey=$build/test-image-keys/id_ed25519_gputest.pub
alias_flag=
session=gaming
keep=0

# Valve publishes no checksum or signature; the pin is the sha256 of the HTTPS download (first recorded 2026-11-19, fetched again and matched 2026-11-24).
url=https://steamdeck-images.steamos.cloud/recovery/steamdeck-oobe-repair-20260707.10-3.8.14.img.bz2
bz2_name=steamdeck-oobe-repair-20260707.10-3.8.14.img.bz2
bz2_sha256=4254ee02ec34ae8add9aceef1881a2ce675a9d0176171df92e0eaa1bf014c594
bz2_bytes=3357999306
img_bytes=8120172544
steamos_version=3.8.14
password=lkl-g-k1                  # the Kubuntu test-image password; deck (and its alias ubuntu) get this

usage() { echo 'usage: build-steamos.sh [--size-mib N] [--out DIR] [--pubkey FILE] [--no-ubuntu-alias] [--session gaming|desktop] [--keep-work]' >&2; exit 2; }
while [ "$#" -gt 0 ]; do
    case $1 in
        --size-mib) [ "$#" -ge 2 ] || usage; size_mib=$2; shift 2 ;;
        --out) [ "$#" -ge 2 ] || usage; out=$2; shift 2 ;;
        --pubkey) [ "$#" -ge 2 ] || usage; pubkey=$2; shift 2 ;;
        --no-ubuntu-alias) alias_flag=--no-ubuntu-alias; shift ;;
        --session) [ "$#" -ge 2 ] || usage; session=$2; shift 2 ;;
        --keep-work) keep=1; shift ;;
        *) usage ;;
    esac
done
case $size_mib in ''|*[!0-9]*) usage ;; esac
out=$(realpath -m -- "$out")
case $out in "$work"/*|"$build"/*) ;; *) echo "Output must be inside $build: $out" >&2; exit 1 ;; esac
[ -f "$pubkey" ] || { echo "Missing public key $pubkey" >&2; exit 1; }
if [ -e "$out" ]; then
    [ -d "$out" ] && [ -z "$(find "$out" -mindepth 1 -print -quit)" ] || { echo "Refusing to reuse non-empty output: $out" >&2; exit 1; }
fi
mkdir -p "$dl" "$out"
tmp=$out/tmp
mkdir "$tmp"
cleanup() { [ "$keep" -eq 1 ] || { podman unshare rm -rf "$tmp" 2>/dev/null || true; }; }
trap cleanup EXIT

# 1. Official download: immutable, verified by size and sha256.
bz2=$dl/$bz2_name
if [ ! -f "$bz2" ]; then
    curl --fail --location --show-error --silent --continue-at - --output "$bz2.part" "$url"
    mv -- "$bz2.part" "$bz2"
    chmod a-w "$bz2"
fi
[ "$(stat -c %s "$bz2")" -eq "$bz2_bytes" ] || { echo "size mismatch: $bz2" >&2; exit 1; }
echo "$bz2_sha256  $bz2" | sha256sum -c - >&2

# 2. Work on copies: decompress (the recovery image is a GPT disk), cut the rootfs-A partition out.
bzip2 -dc -- "$bz2" > "$tmp/recovery.img"
[ "$(stat -c %s "$tmp/recovery.img")" -eq "$img_bytes" ] || { echo 'decompressed size mismatch' >&2; exit 1; }
python3 - "$tmp/recovery.img" "$tmp/rootfs.btrfs" <<'PY'
import json, subprocess, sys
img, dst = sys.argv[1:]
parts = json.loads(subprocess.check_output(["sfdisk", "-J", img]))["partitiontable"]["partitions"]
root = [p for p in parts if p["type"].upper() == "4F68BCE3-E8CD-4DB1-96E7-FBCAF984B709"]
assert len(root) == 1 and root[0]["name"] == "rootfs-A", root
p = root[0]
subprocess.check_call(["dd", f"if={img}", f"of={dst}", "bs=1M", "iflag=skip_bytes,count_bytes", "oflag=seek_bytes",
                       f"skip={p['start'] * 512}", f"count={p['size'] * 512}", "conv=sparse", "status=none"])
PY
rm -f "$tmp/recovery.img"

# 3. btrfs reader without root: host btrfs-progs, else the Ubuntu package unpacked under build/.
btrfs=$(command -v btrfs || true)
if [ -z "$btrfs" ]; then
    tools=$work/tools
    if [ ! -x "$tools/root/bin/btrfs" ]; then
        mkdir -p "$tools"
        (cd "$tools" && apt-get download btrfs-progs && dpkg -x btrfs-progs_*.deb root)
    fi
    btrfs=$tools/root/bin/btrfs
fi
"$btrfs" --version >&2
"$btrfs" inspect-internal dump-super "$tmp/rootfs.btrfs" | grep -E '^(label|generation|bytes_used)' >&2

# 4. Extract the official rootfs with owners, modes, symlinks and xattrs (file capabilities, ACLs).  podman unshare: uid 0..65535 of the
#    tree are real ids inside the user namespace.  btrfs.compression is the btrfs-internal property that ext4 cannot hold; every other
#    message of restore (except the 'offset is' notes) is an error.
tree=$tmp/tree
mkdir "$tree"
podman unshare "$btrfs" restore -x -m -S -i "$tmp/rootfs.btrfs" "$tree" > "$out/restore.log" 2>&1 || true
if grep -v -e '^offset is ' -e 'setting extended attribute btrfs.compression on file ' "$out/restore.log" | grep -q .; then
    echo "btrfs restore reported unexpected messages, see $out/restore.log" >&2
    grep -v -e '^offset is ' -e 'setting extended attribute btrfs.compression on file ' "$out/restore.log" | head >&2
    exit 1
fi
# restore chowns after it chmods, and chown clears setuid/setgid (sudo, su, mount ... lose their bit): take mode/uid/gid/xattr names from the
# btrfs metadata itself, re-apply the modes, then require the whole tree to equal the metadata.
"$btrfs" inspect-internal dump-tree -t 5 "$tmp/rootfs.btrfs" > "$tmp/fs-tree.txt"
podman unshare python3 "$here/btrfs_truth.py" "$tree" "$tmp/fs-tree.txt" > "$out/btrfs-truth.txt" || { cat "$out/btrfs-truth.txt" >&2; exit 1; }
cat "$out/btrfs-truth.txt"
rm -f "$tmp/rootfs.btrfs" "$tmp/fs-tree.txt"
[ -f "$tree/usr/lib/os-release" ] || [ -f "$tree/etc/os-release" ]
grep -q "^VERSION_ID=$steamos_version\$" "$tree/etc/os-release"
podman unshare python3 "$here/verify-steamos-image.py" --capture-tree "$tree" --manifest "$out/stock-manifest.json"

# 5. Surgery (changes list -> $out/changes.txt).
hash=$(openssl passwd -6 -salt "$(printf %s "$bz2_sha256" | cut -c1-16)" "$password")
podman unshare python3 "$here/steamos-surgery.py" "$tree" --pubkey "$pubkey" --password-hash "$hash" --changes-out "$out/changes.txt" --session "$session" $alias_flag

# 6. Whole-disk ext4 (no partition table), same feature set as the Kubuntu image plus casefold (SteamOS /home is casefold ext4 for Proton).
used_mib=$(podman unshare du -sm "$tree" | cut -f1)
[ "$size_mib" -ge "$((used_mib + 2048))" ] || { echo "Requested $size_mib MiB is below used tree $used_mib MiB + 2048 MiB" >&2; exit 1; }
image=$out/root-steamos-${steamos_version}-${size_mib}m.img
partial=$image.partial
printf 'SteamOS root: used=%s MiB size=%s MiB (sparse)\n' "$used_mib" "$size_mib"
E2FSPROGS_FAKE_TIME=1783443600 podman unshare mke2fs -q -F -t ext4 -b 4096 -I 256 -m 0 \
    -L ps5-steamos -U 7b1c9e3a-5d1e-5c43-9a77-3e0b5a1f6d20 \
    -O has_journal,ext_attr,resize_inode,dir_index,filetype,extent,64bit,flex_bg,sparse_super,large_file,huge_file,dir_nlink,extra_isize,metadata_csum,casefold \
    -E lazy_itable_init=0,lazy_journal_init=0,root_owner=0:0,encoding=utf8,hash_seed=1f0b6a4e-2c7d-4e55-8b39-6d2f9a0c4e11 \
    -d "$tree" "$partial" "$((size_mib * 256))"
e2fsck -fn "$partial"
mv -- "$partial" "$image"

# 7. Verify the image against the extracted tree and the surgery's expectations.
podman unshare python3 "$here/verify-steamos-image.py" --tree "$tree" --image "$image" --manifest "$out/stock-manifest.json" --report "$out/verify-report.txt"

podman unshare rm -rf "$tree"
stat -c '%n %s bytes (allocated %b blocks of %B)' "$image"
sha256sum "$image" | tee "$out/SHA256SUMS"
sha256sum "$out/changes.txt" "$out/verify-report.txt" >> "$out/SHA256SUMS"
echo "$bz2_sha256  $bz2_name (official download, $url)" >> "$out/SHA256SUMS"
