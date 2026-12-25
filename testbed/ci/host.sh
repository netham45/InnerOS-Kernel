#!/bin/sh
# Turns a fresh Ubuntu 24.04 machine with /dev/kvm (the CI runner) into the "kvmhost" that testbed/run.py drives: root over ssh to itself, a FreeBSD 14
# slot VM image provisioned from the pinned public images (scripts/kvm-kmod/prepare.py), the pinned LKL tree, and the guest's root image and seed made
# from the pinned public Ubuntu image.  Nothing is taken from our own machines.
#   testbed/ci/host.sh LKL_TREE        then: KVM_KMOD_KEY=~/.ssh/tb TB_INPUTS=$RUNNER_TEMP/tb-inputs testbed/run.py new
set -eu
lkl=$1
root=$(cd "$(dirname "$0")/../.." && pwd)
sudo rm -rf /usr/local/lib/android /usr/share/dotnet /opt/ghc /usr/local/.ghcup
sudo apt-get update
sudo apt-get install -y --no-install-recommends qemu-system-x86 qemu-utils rsync openssh-server ccache bc bison flex libelf-dev libssl-dev dosfstools mtools xz-utils

mkdir -p ~/.ssh
ssh-keygen -q -t ed25519 -N '' -f ~/.ssh/tb
printf 'Host kvmhost\n HostName 127.0.0.1\n User root\n IdentityFile %s/.ssh/tb\n StrictHostKeyChecking no\n UserKnownHostsFile /dev/null\n LogLevel ERROR\n' "$HOME" >> ~/.ssh/config
sudo mkdir -p /root/.ssh /root/klkl /root/testbed /root/lkl-freebsd/vm /run/sshd
# the large disk of the runner, where it has one
if mountpoint -q /mnt; then
    for d in klkl testbed; do sudo mkdir -p "/mnt/$d"; sudo mount --bind "/mnt/$d" "/root/$d"; done
fi
sudo tee -a /root/.ssh/authorized_keys < ~/.ssh/tb.pub >/dev/null
sudo systemctl start ssh
sudo install -m 600 ~/.ssh/tb /root/klkl/id_ed25519
sudo install -m 644 ~/.ssh/tb.pub /root/klkl/id_ed25519.pub
sudo install -m 755 "$root/scripts/kvm-kmod/prepare.py" "$root/scripts/kvm-kmod/provision.sh" /root/klkl/
sudo mkdir -p /root/klkl/images /root/klkl/slot1 /root/testbed/src
sudo git config --global --add safe.directory '*'
sudo git clone -q --bare "$lkl" /root/testbed/src/lkl.git

# the FreeBSD slot image
sudo python3 - "$root/scripts/kvm-kmod/image-checksums.json" <<'PY'
import hashlib, json, lzma, shutil, sys, urllib.request
pin = json.load(open(sys.argv[1]))['14']
def fetch(url, path, sha):
    urllib.request.urlretrieve(url, path)
    with open(path, 'rb') as f:
        actual = hashlib.file_digest(f, 'sha256').hexdigest()
    if actual != sha:
        raise SystemExit(f'{url}: sha256 {actual}, pinned {sha}')
fetch(pin['url'], '/root/klkl/images/freebsd-14.qcow2.xz', pin['sha256'])
with lzma.open('/root/klkl/images/freebsd-14.qcow2.xz') as src, open('/root/lkl-freebsd/vm/freebsd-base.qcow2', 'wb') as dst:
    shutil.copyfileobj(src, dst, 1 << 20)
fetch(pin['src_url'], '/root/klkl/images/14-src.txz', pin['src_sha256'])
json.dump({'14': {}}, open('/root/klkl/images/SHA256.json', 'w'))
PY
sudo python3 /root/klkl/prepare.py 14

# the guest's root image and cloud-init seed
inputs=$RUNNER_TEMP/tb-inputs
work=$RUNNER_TEMP/tb-rootfs
mkdir -p "$inputs" "$work/tree"
python3 - "$root/sources.lock.json" "$work/root.tar.xz" <<'PY'
import hashlib, json, sys, urllib.request
pin = json.load(open(sys.argv[1]))['ubuntu']
urllib.request.urlretrieve(pin['url'], sys.argv[2])
with open(sys.argv[2], 'rb') as f:
    if hashlib.file_digest(f, 'sha256').hexdigest() != pin['sha256']:
        raise SystemExit('the Ubuntu root archive is not the pinned one')
PY
sudo tar -xJf "$work/root.tar.xz" -C "$work/tree" --numeric-owner --xattrs --xattrs-include='*'
sudo mke2fs -q -t ext4 -L cloudimg-rootfs -d "$work/tree" "$inputs/rootfs.base.ext4" 4G
sudo rm -rf "$work"
printf 'instance-id: lkl-stock-first-boot\nlocal-hostname: lkl-ubuntu\n' > "$RUNNER_TEMP/meta-data"
cat > "$RUNNER_TEMP/user-data" <<EOF
#cloud-config
hostname: lkl-ubuntu
users:
  - default
ssh_authorized_keys:
  - $(cat ~/.ssh/tb.pub)
bootcmd:
  - [mkdir, -p, /etc/systemd/resolved.conf.d]
  - [sh, -c, 'printf "[Resolve]\\nDNS=1.1.1.1\\n" > /etc/systemd/resolved.conf.d/host-socket-passthrough.conf']
  - [systemctl, restart, systemd-resolved.service]
EOF
cat > "$RUNNER_TEMP/network-config" <<'EOF'
version: 2
ethernets:
  eth0:
    match:
      name: eth0
    dhcp4: false
    dhcp6: false
    addresses: [10.0.2.15/24]
    routes:
      - to: default
        via: 10.0.2.2
    nameservers:
      addresses: [1.1.1.1]
    link-local: []
EOF
mkfs.vfat -C -n CIDATA "$inputs/cidata.img" 2048
mcopy -i "$inputs/cidata.img" "$RUNNER_TEMP/meta-data" "$RUNNER_TEMP/user-data" "$RUNNER_TEMP/network-config" ::
