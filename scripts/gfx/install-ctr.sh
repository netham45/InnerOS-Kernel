#!/bin/bash
# install-ctr.sh MNT   (root, in the native VM; MNT = the mounted gfx image): stage 3 for the container / heavy-build goal.  Packages (podman, nspawn, nftables, QEMU, kernel + Rust toolchains)
# and OFFLINE data under /opt/ctr so the guest needs no network: an Alpine and a Debian root file system tarball (podman import), the Linux 6.6 source tarball, ripgrep 14.1.0 with its
# vendored crates, and the Ubuntu kernel + a tiny busybox initramfs for the QEMU TCG boot.
set -eu
mnt=$1
for m in dev dev/pts proc sys; do mountpoint -q "$mnt/$m" || mount --bind "/$m" "$mnt/$m"; done
rm -f "$mnt/etc/resolv.conf"; cp /etc/resolv.conf "$mnt/etc/resolv.conf"
printf '#!/bin/sh\nexit 101\n' > "$mnt/usr/sbin/policy-rc.d"; chmod +x "$mnt/usr/sbin/policy-rc.d"
chroot "$mnt" env DEBIAN_FRONTEND=noninteractive apt-get update -qq
chroot "$mnt" env DEBIAN_FRONTEND=noninteractive apt-get install -y --no-install-recommends \
  podman uidmap slirp4netns passt netavark aardvark-dns crun fuse-overlayfs nftables iptables iproute2 iputils-ping netcat-openbsd bridge-utils conmon containernetworking-plugins \
  systemd-container debootstrap qemu-system-x86 qemu-utils busybox-static cpio xz-utils \
  build-essential flex bison bc libelf-dev libssl-dev libncurses-dev rustc cargo git curl ca-certificates
d="$mnt/opt/ctr"; mkdir -p "$d"
AV=$(curl -fsSL https://dl-cdn.alpinelinux.org/alpine/latest-stable/releases/x86_64/ | grep -o 'alpine-minirootfs-[0-9.]*-x86_64.tar.gz' | sort -u | tail -1)
curl -fsSL -o "$d/alpine.tar.gz" "https://dl-cdn.alpinelinux.org/alpine/latest-stable/releases/x86_64/$AV"
if [ ! -s "$d/debian.tar" ]; then
  apt-get install -y --no-install-recommends debootstrap >/dev/null
  debootstrap --variant=minbase --include=systemd,systemd-sysv,dbus,iproute2,procps bookworm /tmp/debroot http://deb.debian.org/debian >/tmp/debootstrap.log 2>&1
  tar -C /tmp/debroot -cf "$d/debian.tar" .
  rm -rf /tmp/debroot
fi
if [ ! -s "$d/linux.tar.xz" ]; then curl -fsSL -o "$d/linux.tar.xz" https://cdn.kernel.org/pub/linux/kernel/v6.x/linux-6.6.60.tar.xz; fi
rm -rf "$d/ripgrep"; chroot "$mnt" git clone -q --depth 1 --branch 14.1.0 https://github.com/BurntSushi/ripgrep /opt/ctr/ripgrep
chroot "$mnt" sh -c 'cd /opt/ctr/ripgrep && mkdir -p .cargo && cargo vendor --locked vendor > .cargo/config.toml && rm -rf .git'
# QEMU TCG guest: the Ubuntu kernel + an initramfs holding busybox and an init that prints a marker and powers off
cp "/boot/vmlinuz-$(uname -r)" "$d/vmlinuz"; chmod 644 "$d/vmlinuz"      # the native VM's own kernel
rm -rf /tmp/initrd; mkdir -p /tmp/initrd/bin /tmp/initrd/proc /tmp/initrd/sys /tmp/initrd/dev
cp "$mnt/usr/bin/busybox" /tmp/initrd/bin/busybox
printf '#!/bin/busybox sh\n/bin/busybox --install -s /bin\nmount -t proc proc /proc\nmount -t sysfs sys /sys\necho QEMU_GUEST_BOOTED $(uname -r) $(grep -c ^processor /proc/cpuinfo)cpu\nsleep 1\npoweroff -f\n' > /tmp/initrd/init; chmod +x /tmp/initrd/init
( cd /tmp/initrd && find . | cpio -o -H newc 2>/dev/null | gzip -9 ) > "$d/initrd.gz"; rm -rf /tmp/initrd
rm -f "$mnt/usr/sbin/policy-rc.d" "$mnt/etc/resolv.conf"; ln -s ../run/systemd/resolve/stub-resolv.conf "$mnt/etc/resolv.conf"
chroot "$mnt" env DEBIAN_FRONTEND=noninteractive apt-get clean; rm -rf "$mnt/var/lib/apt/lists"/*
du -sh "$d"; df -h "$mnt" | tail -1
