#!/usr/bin/env python3
"""Apply the PS5/LKL root-filesystem changes to an extracted stock SteamOS tree.

Run it inside `podman unshare` (build-steamos.sh does) so the tree's numeric
owners are the ones the final ext4 image gets.  Every change is mechanical and
is appended to CHANGES (the changes list the README records); no package file
is edited or removed.  Stock units are only masked (symlink to /dev/null).
"""

import argparse
import os
import subprocess
import sys
from pathlib import Path

CHANGES = []


def log(text):
    CHANGES.append(text)
    print("surgery:", text, flush=True)


def chroot(tree, *argv):
    """run argv chrooted in the tree with /proc and /dev (the stock scripts use process substitution), in private pid+mount namespaces"""
    inner = f"mount --rbind /dev {tree}/dev && exec chroot {tree} " + " ".join(argv)
    subprocess.run(["unshare", "-m", "-p", "-f", f"--mount-proc={tree}/proc", "sh", "-c", inner], check=True)


def write(path, data, mode, uid=0, gid=0):
    path.write_text(data) if isinstance(data, str) else path.write_bytes(data)
    os.chown(path, uid, gid)
    os.chmod(path, mode)


def mkdir(path, mode, uid=0, gid=0):
    path.mkdir(parents=True, exist_ok=True)
    os.chown(path, uid, gid)
    os.chmod(path, mode)


MASK = (
    # Steam Deck hardware / firmware / boot-chain units that cannot work (or only fail) on a PS5 guest
    ("jupiter-biosupdate.service", "Steam Deck BIOS updater"),
    ("jupiter-controller-update.service", "Steam Deck controller firmware updater"),
    ("jupiter-fan-control.service", "Steam Deck fan control"),
    ("cec-sysconf.service", "Deck-DMI hardware profile (cec)"),
    ("pipewire-sysconf.service", "Deck-DMI hardware profile (pipewire)"),
    ("wireplumber-sysconf.service", "Deck-DMI hardware profile (wireplumber)"),
    ("steamos-install-steamcl.service", "installs the steamcl EFI bootloader to /esp"),
    ("steamos-boot.service", "A/B boot-success bookkeeping on /efi"),
    ("kdumpst-init.service", "kexec crash-dump loader"),
    # OS update path (A/B atomic updates cannot apply to this single-filesystem image)
    ("atomupd.service", "steamos-atomupd daemon (SteamOS auto update)"),
)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("tree", type=Path)
    ap.add_argument("--pubkey", type=Path, required=True)
    ap.add_argument("--password-hash", required=True)
    ap.add_argument("--changes-out", type=Path, required=True)
    ap.add_argument("--no-ubuntu-alias", action="store_true")
    ap.add_argument("--session", choices=("gaming", "desktop"), default="gaming", help="autologin session; gaming = stock (gamescope-wayland.desktop), desktop = Plasma (plasma.desktop)")
    a = ap.parse_args()
    t = a.tree
    if not (t / "usr/lib/os-release").exists() and not (t / "etc/os-release").exists():
        sys.exit(f"not a SteamOS tree: {t}")
    pub = a.pubkey.read_text()
    assert pub.startswith("ssh-ed25519 ") and pub.count("\n") == 1

    # 1. fstab: root on /dev/vda (kernel already mounted it; this only wires x-systemd.growfs), /home on the same filesystem
    fstab = t / "etc/fstab"
    out = []
    for line in fstab.read_text().splitlines():
        if line.startswith("/dev/disk/by-partsets/"):
            out.append("#ps5: " + line)          # Deck partition-set devices that do not exist here
        else:
            out.append(line)
    out += [
        "# PS5/LKL guest: whole-disk ext4 root on virtio-blk; x-systemd.growfs makes systemd-growfs-root.service grow it online to the disk size on every boot",
        "/dev/vda\t/\text4\tdefaults,x-systemd.growfs\t0\t1",
        "# /home is a directory of the root filesystem; the self bind is a real mount point for home.mount and the offload bind mounts (stock unit needs /dev/disk/by-partsets/shared/home)",
        "/home\t/home\tnone\tbind\t0\t0",
        "# the stock etc.mount overlays /etc (upper/work on the Deck's var partition); overlayfs refuses a casefold-capable ext4, so /etc is a plain directory of the root filesystem and this self bind only gives etc.mount (and every RequiresMountsFor=/etc/... unit) a mount that succeeds",
        "/etc\t/etc\tnone\tbind\t0\t0",
    ]
    fstab.write_text("\n".join(out) + "\n")
    log("/etc/fstab: the 3 /dev/disk/by-partsets/* lines (efi, esp, home) commented with '#ps5: '; added '/dev/vda / ext4 defaults,x-systemd.growfs 0 1', '/home /home none bind 0 0' and '/etc /etc none bind 0 0' (replaces the stock overlay etc.mount: overlayfs rejects a casefold ext4, 'case-insensitive capable filesystem on /etc not supported')")

    # 2. mask Deck-only units (symlink to /dev/null in /etc/systemd/system; packages untouched)
    for unit, why in MASK:
        link = t / "etc/systemd/system" / unit
        if link.is_symlink() or link.exists():
            log(f"{unit}: already {'masked' if link.is_symlink() and os.readlink(link) == '/dev/null' else 'present'} in stock, left as is")
            continue
        assert (t / "usr/lib/systemd/system" / unit).exists(), unit
        link.symlink_to("/dev/null")
        log(f"/etc/systemd/system/{unit} -> /dev/null (mask: {why})")

    # 3. layout the stock installer creates on the Deck's separate home partition, here plain directories of the one filesystem
    off = t / "home/.steamos/offload"
    mkdir(t / "home", 0o755)
    mkdir(t / "home/.steamos", 0o755)
    mkdir(off, 0o755)
    for d in ("nix", "opt", "srv", "var", "var/cache", "var/cache/pacman", "var/lib", "var/lib/docker", "var/lib/flatpak",
              "var/lib/steamos-log-submitter", "var/lib/systemd", "var/lib/systemd/coredump", "var/log"):
        mkdir(off / d, 0o755)
    mkdir(off / "var/tmp", 0o1777)
    mkdir(off / "srv/ftp", 0o555, 0, 11)
    mkdir(off / "srv/http", 0o755)
    log("created /home/.steamos/offload/{nix,opt,srv/{ftp,http},var/{cache/pacman,lib/{docker,flatpak,steamos-log-submitter,systemd/coredump},log,tmp}} "
        "(sources of the stock steamos-offload bind mounts; stock creates them on the home partition); /root's offload source is filled in step 6")

    # 4. accounts: stock deck user, password, test alias
    shadow = t / "etc/shadow"
    lines = shadow.read_text().splitlines()
    hit = [i for i, l in enumerate(lines) if l.startswith("deck:")]
    assert len(hit) == 1
    f = lines[hit[0]].split(":")
    assert f[1] == "", f"deck already has a password hash: {f[1]!r}"
    f[1] = a.password_hash
    f[2] = "20778"
    lines[hit[0]] = ":".join(f)
    if not a.no_ubuntu_alias:
        lines.insert(hit[0] + 1, ":".join(["ubuntu", a.password_hash, "20778"] + f[3:]))
    shadow.write_text("\n".join(lines) + "\n")
    os.chmod(shadow, 0o600)
    log("/etc/shadow: deck password hash set (password lkl-g-k1, SHA-512 crypt; stock had an empty password)")
    if not a.no_ubuntu_alias:
        passwd = t / "etc/passwd"
        pl = passwd.read_text().splitlines()
        i = [n for n, l in enumerate(pl) if l.startswith("deck:")][0]
        pl.insert(i + 1, "ubuntu:x:1000:1000:SteamOS User (test-contract alias of deck):/home/deck:/bin/bash")
        passwd.write_text("\n".join(pl) + "\n")
        os.chmod(passwd, 0o644)
        log("/etc/passwd,/etc/shadow: added alias login 'ubuntu' = uid/gid 1000 (same account, home /home/deck, same password) after 'deck', so the Kubuntu test contract user name works; getpwuid(1000) stays 'deck'")

    # 5. the stock home directory, created with the stock script (what steamos-create-homedir.service would do on first boot)
    chroot(t, "/usr/lib/steamos/steamos-create-homedir", "1000")
    log("/home/deck created by the stock /usr/lib/steamos/steamos-create-homedir 1000 (the first-boot step; idempotent: it exits when the directory exists)")

    # 6. SSH key access (test key) for deck and root
    for home, uid, gid in ((t / "home/deck", 1000, 1000), (t / "root", 0, 0)):
        mkdir(home / ".ssh", 0o700, uid, gid)
        write(home / ".ssh/authorized_keys", pub, 0o600, uid, gid)
    log("authorized_keys (build/test-image-keys/id_ed25519_gputest.pub) in /home/deck/.ssh and /root/.ssh (0700/0600)")
    # /root is bind-mounted from the offload source by stock root.mount: copy so the key survives the bind
    subprocess.run(["cp", "-a", str(t / "root") + "/.", str(off / "root")], check=True)
    os.chown(off / "root", 0, 0)
    os.chmod(off / "root", 0o750)
    log("/home/.steamos/offload/root = copy of /root (carries /root/.ssh/authorized_keys through the stock /root offload bind mount)")

    # 7. sshd on boot (stock unit, stock sshd_config; 'systemctl enable sshd')
    wants = t / "etc/systemd/system/multi-user.target.wants"
    link = wants / "sshd.service"
    if not link.is_symlink():
        link.symlink_to("/usr/lib/systemd/system/sshd.service")
    log("/etc/systemd/system/multi-user.target.wants/sshd.service -> /usr/lib/systemd/system/sshd.service (systemctl enable sshd)")
    nm = wants / "NetworkManager.service"
    assert nm.is_symlink() and os.readlink(nm) == "/usr/lib/systemd/system/NetworkManager.service", "NetworkManager is not enabled in the stock tree"
    assert (t / "etc/systemd/system/network-online.target.wants/NetworkManager-wait-online.service").is_symlink()
    log("NetworkManager.service and NetworkManager-wait-online.service: verified enabled in the stock tree (no change); stock config = DHCP on any ethernet device, DNS via systemd-resolved")

    # 7b. autologin: stock /etc/sddm.conf.d/steamos.conf logs deck into the gamescope Gaming session; only a desktop build adds an override
    if a.session == "desktop":
        d = t / "etc/sddm.conf.d"
        write(d / "zz-ps5-autologin.conf", "[Autologin]\nUser=deck\nSession=plasma.desktop\nRelogin=true\n", 0o644)
        log("/etc/sddm.conf.d/zz-ps5-autologin.conf: autologin deck into plasma.desktop (Plasma Wayland) instead of the stock gamescope-wayland.desktop")
    else:
        sddm = (t / "etc/sddm.conf.d/steamos.conf").read_text()
        assert "User=deck" in sddm and "Session=gamescope-wayland.desktop" in sddm, sddm
        log("autologin: stock /etc/sddm.conf.d/steamos.conf verified (User=deck, Session=gamescope-wayland.desktop, Relogin=true); no change")

    # 8. rootfs write protection: Deck's is a btrfs property that `steamos-readonly` toggles; this root is plain rw ext4
    write(t / ".ROOTFS_RW", "build-steamos.sh: root filesystem is a writable ext4 image (end state of 'steamos-readonly disable')\n", 0o644)
    log("/.ROOTFS_RW token created (what 'steamos-readonly disable' leaves); the root is mounted rw by the core; steamos-readonly itself is btrfs-only and reports 'Unrecognized root filesystem type ext4'")

    a.changes_out.write_text("\n".join(f"- {c}" for c in CHANGES) + "\n")


if __name__ == "__main__":
    main()
