#!/bin/sh
set -eu
export DEBIAN_FRONTEND=noninteractive

# No services may start while packages are being installed in a container.
printf '#!/bin/sh\nexit 101\n' > /usr/sbin/policy-rc.d
chmod 755 /usr/sbin/policy-rc.d
# Keep the base's installed-package set to catch kernel/GRUB additions from
# either the desktop or accessories meta-package.
dpkg-query -W -f='${Package}\n' | sort > /ps5-packages-before.txt
apt-get -o APT::Update::Error-Mode=any update
apt-get -o APT::Install-Recommends=true install -y kubuntu-desktop
apt-get install -y vulkan-tools mesa-utils firefox libdrm-tests

# The installed-system Kubuntu manifest includes this real Ubuntu meta-package.
# Its dependencies/recommendations provide the missing BPF/developer userland.
# LKL supplies the kernel; Kubuntu's grub-common and theme are userland, not
# bootloaders, so reject only new bootloader packages and kernel payloads.
apt-get -o APT::Install-Recommends=true install -y ubuntu-kernel-accessories
dpkg-query -W -f='${Package}\n' | sort > /ps5-packages-after.txt
if comm -13 /ps5-packages-before.txt /ps5-packages-after.txt |
    grep -E '^(linux-(image|modules|headers|generic|firmware)(-|$)|grub-(pc|efi|coreboot|xen|ieee1275)(-|$)|grub2-common$|intel-microcode$|amd64-microcode$)'; then
    echo 'Refusing a stock image with newly installed kernel, firmware, microcode or GRUB bootloader' >&2
    exit 1
fi
rm /ps5-packages-before.txt /ps5-packages-after.txt
rm -f /usr/sbin/policy-rc.d
apt-get clean

getent passwd ubuntu >/dev/null || useradd -m -u 1000 -s /bin/bash -G adm,sudo,video,audio,render ubuntu
echo ubuntu:lkl-g-k1 | chpasswd
mkdir -p /var/lib/cloud/seed/nocloud /etc/cloud/cloud.cfg.d
printf 'instance-id: ps5-lkl-desktop\nlocal-hostname: ps5-lkl\n' > /var/lib/cloud/seed/nocloud/meta-data
cat > /var/lib/cloud/seed/nocloud/user-data <<'EOF'
#cloud-config
hostname: ps5-lkl
users:
  - default
ssh_pwauth: false
EOF
cat > /etc/cloud/cloud.cfg.d/99-ps5-nocloud.cfg <<'EOF'
datasource_list: [ NoCloud ]
datasource:
  NoCloud:
    seedfrom: /var/lib/cloud/seed/nocloud/
network:
  config: disabled
EOF
dpkg-query -W -f='${Package} ${Version}\n' > /ps5-desktop-packages.txt
