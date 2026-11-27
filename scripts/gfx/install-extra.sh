#!/bin/bash
# install-extra.sh MNT   (root, in the native VM; MNT = the mounted gfx image): installs the stage-2 packages from packages.txt plus Google Chrome's stable .deb (the Ubuntu chromium is a
# snap: unusable; the .deb ships the setuid chrome-sandbox, so the sandbox runs ON with its seccomp-bpf filters) into the image.
set -eu
mnt=$1; pk=$(dirname "$0")/packages.txt
for m in dev dev/pts proc sys; do mountpoint -q "$mnt/$m" || mount --bind "/$m" "$mnt/$m"; done
rm -f "$mnt/etc/resolv.conf"; cp /etc/resolv.conf "$mnt/etc/resolv.conf"
printf '#!/bin/sh\nexit 101\n' > "$mnt/usr/sbin/policy-rc.d"; chmod +x "$mnt/usr/sbin/policy-rc.d"
chroot "$mnt" env DEBIAN_FRONTEND=noninteractive apt-get update -qq
chroot "$mnt" env DEBIAN_FRONTEND=noninteractive apt-get install -y --no-install-recommends $(grep -v '^#' "$pk" | tr '\n' ' ')
wget -q -O "$mnt/tmp/chrome.deb" https://dl.google.com/linux/direct/google-chrome-stable_current_amd64.deb
chroot "$mnt" env DEBIAN_FRONTEND=noninteractive apt-get install -y --no-install-recommends /tmp/chrome.deb
rm -f "$mnt/tmp/chrome.deb" "$mnt/usr/sbin/policy-rc.d" "$mnt/etc/resolv.conf"
ln -s ../run/systemd/resolve/stub-resolv.conf "$mnt/etc/resolv.conf"
chroot "$mnt" env DEBIAN_FRONTEND=noninteractive apt-get clean
rm -rf "$mnt/var/lib/apt/lists"/*
chroot "$mnt" ls -la /opt/google/chrome/chrome-sandbox
df -h "$mnt" | tail -1
