#!/bin/bash
# kvmhost, as root: the Bazzite disk of the desktop check, installed as the console's is, by the InnerOS installer, from Bazzite's own image.
#   image.sh install IMAGES_REPO_TREE PROVISIONER.squashfs    # about 20 minutes, 4.5 GiB VM
#   image.sh first-boot                                        # the user's first login, Steam's first download; 3 GiB VM
# `testbed/desktop/check.py image` runs both. Everything stays on kvmhost under /root/dgate/image; nothing of it goes into a repository.
#
# What is changed in the installed system, and nothing else: automatic login (the user's console has it), an SSH key for the check, and the
# timers that would download updates during a run are off.
set -euo pipefail
store=/root/dgate
image=$store/image
work=$store/install
disk=$image/bazzite.raw
mkdir -p "$image" "$work/tmp"
export TMPDIR=$work/tmp

machine() {     # machine MIB LOG KERNEL INITRD APPEND DRIVE... : one VM until it powers off
    local mib=$1 log=$2 kernel=$3 initrd=$4 append=$5
    shift 5
    systemd-run --unit=dgate-image --wait -q -p "MemoryMax=$((mib + 1024))M" qemu-system-x86_64 -name dgate-image -machine q35,accel=kvm -cpu host -m "$mib" -smp 6 \
        -display none -vga none -device virtio-gpu-pci,xres=1920,yres=1080 -monitor none -serial "file:$log" -no-reboot -device virtio-rng-pci \
        -kernel "$kernel" -initrd "$initrd" -append "$append" -netdev user,id=n0,hostfwd=tcp:127.0.0.1:2392-:22 -device virtio-net-pci,netdev=n0 "$@"
}

drive() {       # drive FILE SERIAL [OPTIONS]
    printf '%s\n' -drive "file=$1,format=raw,if=none,id=$2${3:-}" -device "virtio-blk-pci,drive=$2,serial=$2"
}

install_disk() {
    local tree=$1 provisioner=$2 container
    # The installer's boot kernel comes from the repository's own recipe.
    sed '/^FROM quay.io.* AS provisioner$/,$d' "$tree/build/Containerfile" > "$work/kernel.containerfile"
    # shellcheck source=/dev/null
    . "$tree/build/versions.env"
    systemd-run --scope -q -p MemoryMax=2G podman build --build-arg FEDORA_RELEASE="$FEDORA_RELEASE" -t localhost/dgate-kernel \
        -f "$work/kernel.containerfile" "$tree"
    rm -rf "$work/boot"; mkdir "$work/boot"
    container=$(podman create localhost/dgate-kernel /bin/true)
    podman cp "$container:/artifacts/." "$work/boot/"
    podman rm "$container" >/dev/null
    [ -f "$image/guest_key" ] || ssh-keygen -q -t ed25519 -N '' -C desktop-check -f "$image/guest_key"
    python3 - "$tree/examples/bazzite.json" "$(openssl passwd -6 bazzite)" "$image/guest_key.pub" > "$work/provision.json" <<'EOF'
import json, sys
config = json.load(open(sys.argv[1]))
config.update(hostname='bazzite', user={'name': 'bazzite', 'admin': True, 'password_hash': sys.argv[2],
                                        'ssh_authorized_keys': [open(sys.argv[3]).read().strip()]})
print(json.dumps(config))
EOF
    rm -f "$work/config.img" "$disk.new"
    python3 "$tree/scripts/make-config.py" "$work/provision.json" "$work/config.img"
    truncate -s 80G "$disk.new"
    mapfile -t drives < <(drive "$provisioner" INNEROS_PROVISIONER ,readonly=on; drive "$work/config.img" INNEROS_CONFIG ,readonly=on
                          drive "$disk.new" INNEROS_TARGET ,discard=unmap)
    # bootc keeps the layers it unpacks in memory: with 3 GiB the installation ends in "no space left on device"
    machine 4608 "$work/install.log" "$work/boot/vmlinuz" "$work/boot/initrd.img" \
        "root=/dev/vda rootfstype=squashfs ro console=ttyS0,115200n8 systemd.log_target=console panic=30 rd.shell=0 rd.emergency=poweroff" "${drives[@]}"
    grep -a 'INNEROS_PROVISION_SUCCESS bazzite' "$work/install.log"
    mv "$disk.new" "$disk"
}

entry() {       # the current boot entry, read from the disk itself
    local newest
    newest=$(debugfs -R 'ls -p /boot/loader/entries' "$disk" 2>/dev/null | cut -d/ -f6 | grep '\.conf$' | sort -V | tail -1)
    debugfs -R "cat /boot/loader/entries/$newest" "$disk" 2>/dev/null
}

boot_disk() {   # boots the installed system with its own kernel, in the background
    local fields options
    fields=$(entry)
    options=$(sed -n 's/^options //p' <<< "$fields" | tr ' ' '\n' | grep -vE '^(root=|console=|quiet|rhgb|splash)' | tr '\n' ' ')
    for part in linux initrd; do
        local path
        path=$(sed -n "s/^$part //p" <<< "$fields")
        case $path in /boot/*) ;; *) path=/boot$path ;; esac
        debugfs -R "dump $path $work/$part" "$disk" 2>/dev/null
        [ -s "$work/$part" ]
    done
    mapfile -t drives < <(drive "$disk" INNEROS_TARGET ,discard=unmap)
    machine 3072 "$work/boot.log" "$work/linux" "$work/initrd" "$options root=/dev/vda rw console=ttyS0,115200n8" "${drives[@]}" &
}

guest() {
    ssh -i "$image/guest_key" -p 2392 -o BatchMode=yes -o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null -o LogLevel=ERROR \
        -o ConnectTimeout=10 -o ServerAliveInterval=10 -o ServerAliveCountMax=6 bazzite@127.0.0.1 "$@"
}

root() { guest "sudo -S -p '' bash -c $(printf %q "$1")" <<< bazzite; }

wait_guest() {  # until it answers; 1 when the VM has ended instead
    sleep 10
    for _ in $(seq 1 120); do
        guest true 2>/dev/null && return
        systemctl is-active -q dgate-image || return 1
        sleep 5
    done
    echo "the guest never answered" >&2
    exit 1
}

first_boot() {
    # Bazzite's own first boot adds kernel arguments and restarts itself (-no-reboot ends the VM there): boot until it stays up.
    for _ in 1 2 3 4; do
        boot_disk
        if ! wait_guest; then wait; continue; fi
        guest 'systemctl is-system-running --wait' || true
        root 'systemctl --failed --no-pager; rpm-ostree status | head -20'
        root 'mkdir -p /etc/plasmalogin.conf.d && printf "[Autologin]\nUser=bazzite\nSession=plasma\n" > /etc/plasmalogin.conf.d/10-desktop-check.conf
              for timer in uupd.timer rpm-ostreed-automatic.timer flatpak-system-update.timer brew-update.timer brew-upgrade.timer fwupd-refresh.timer; do
                  systemctl disable --now $timer 2>/dev/null; done; true'
        break
    done
    guest true
    # A login of its own, then Steam's first start: it downloads itself once, here. A check only installs what was downloaded.
    root 'systemctl restart display-manager'
    for _ in $(seq 1 60); do guest 'pgrep -u 1000 -x plasmashell' >/dev/null && break; sleep 5; done
    guest 'pgrep -u 1000 -x plasmashell' >/dev/null
    guest 'export XDG_RUNTIME_DIR=/run/user/1000 DBUS_SESSION_BUS_ADDRESS=unix:path=/run/user/1000/bus
           systemd-run --user --quiet --collect --unit=first-steam steam'
    for _ in $(seq 1 90); do guest 'pgrep -u 1000 -f [s]teamwebhelper' >/dev/null && break; sleep 10; done
    guest 'pgrep -u 1000 -f [s]teamwebhelper >/dev/null'
    sleep 60
    guest 'export XDG_RUNTIME_DIR=/run/user/1000 DBUS_SESSION_BUS_ADDRESS=unix:path=/run/user/1000/bus; timeout 30 steam -shutdown; sleep 15; true'
    guest 'rpm -q kwin plasma-workspace mesa-dri-drivers steam; cat /etc/os-release | grep -E "VERSION|BUILD"; free -m; ls ~/.config/autostart 2>/dev/null'
    # What the core needs to boot this deployment.
    guest 'set -e
           for word in $(cat /proc/cmdline); do case $word in ostree=*) ostree=$word ;; esac; done
           deployment=$(readlink -f "/sysroot${ostree#ostree=}")
           printf "{\"ostree\": \"%s\", \"root\": \"%s\"}\n" "$ostree" "${deployment#/sysroot}"' > "$work/deployment.json"
    root 'systemctl poweroff' || true
    wait
    e2fsck -fp "$disk" || [ $? -le 1 ]
    mv "$work/deployment.json" "$image/deployment.json"
    chmod 444 "$disk"
    echo IMAGE_OK
}

case ${1:-} in
install) install_disk "$2" "$3" ;;
first-boot) first_boot ;;
*) echo "usage: image.sh install IMAGES_REPO_TREE PROVISIONER.squashfs | first-boot" >&2; exit 2 ;;
esac
