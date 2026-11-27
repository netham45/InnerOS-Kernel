#!/bin/bash
# build-rootfs.sh BASE.ext4 OUT(.ext4 file | block device) SIZE [PACKAGES.txt]   (SIZE is ignored for a block device: it is as large as the device)
# Runs as root INSIDE the native Linux control VM (scripts/gfx/natvm.sh): copies the canonical LKL root file system image (rootfs.base.ext4, a bare ext4), grows it to SIZE, chroots into it
# and installs the graphics packages, so the LKL guest and the native control run the byte-identical Ubuntu userland.  Also creates the unprivileged user `gfx` the workloads run as.
set -eu
base=$1; out=$2; size=$3; pk=${4:-$(dirname "$0")/packages.txt}
mnt=/mnt/gfxroot
if [ "$base" = - ]; then :                                                           # OUT already holds the grown canonical image (natvm.sh up prepared it)
elif [ -b "$out" ]; then dd if="$base" of="$out" bs=4M conv=sparse status=none; e2fsck -fy "$out" || [ $? -le 1 ]; resize2fs "$out"
else cp --sparse=always "$base" "$out"; truncate -s "$size" "$out"; e2fsck -fy "$out" || [ $? -le 1 ]; resize2fs "$out"; fi
mkdir -p "$mnt"
mount -o loop "$out" "$mnt"
trap 'for m in dev/pts dev proc sys; do umount "$mnt/$m" 2>/dev/null || true; done; umount "$mnt" 2>/dev/null || true' EXIT
for m in dev dev/pts proc sys; do mount --bind "/$m" "$mnt/$m"; done
rm -f "$mnt/etc/resolv.conf"; cp /etc/resolv.conf "$mnt/etc/resolv.conf"          # the image's resolv.conf is a systemd-resolved symlink
printf '#!/bin/sh\nexit 101\n' > "$mnt/usr/sbin/policy-rc.d"; chmod +x "$mnt/usr/sbin/policy-rc.d"     # no service starts inside the chroot
chroot "$mnt" env DEBIAN_FRONTEND=noninteractive apt-get update
chroot "$mnt" env DEBIAN_FRONTEND=noninteractive apt-get install -y --no-install-recommends $(grep -v '^#' "$pk" | tr '\n' ' ')
chroot "$mnt" id gfx >/dev/null 2>&1 || chroot "$mnt" useradd -m -s /bin/bash -G video,render gfx
chroot "$mnt" env DEBIAN_FRONTEND=noninteractive apt-get clean
rm -f "$mnt/usr/sbin/policy-rc.d" "$mnt/etc/resolv.conf"
ln -s ../run/systemd/resolve/stub-resolv.conf "$mnt/etc/resolv.conf"
rm -rf "$mnt/var/lib/apt/lists"/* "$mnt/tmp"/* 2>/dev/null || true
df -h "$mnt" | tail -1
sync
for m in dev/pts dev proc sys; do umount "$mnt/$m"; done; umount "$mnt"
e2label "$out" cloudimg-rootfs      # the label the image's fstab and the LKL guest expect
