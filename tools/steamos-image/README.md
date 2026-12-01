# Stock SteamOS guest image for the PS5 (LKL core)

A whole-disk ext4 root filesystem (no partition table, no kernel, no initramfs, no bootloader: the core boots its own Linux 6.12 with `root=/dev/vda`),
built from **Valve's official SteamOS 3.8.14 recovery image**, same contract as the Kubuntu image (12 GiB file, expanded on the console, guest grows itself).
Nothing in this directory ran on the console; no console, FTP, Payload Manager or guest was touched.

## Artifact (built 2026-11-24)

| Artifact | Bytes | Allocated | SHA256 |
| --- | ---: | ---: | --- |
| `build/steamos-image/out/root-steamos-3.8.14-12288m.img` (upload this) | 12,884,901,888 | 7,071,760,384 (sparse) | `d6a5b88ec7182ed1815ec5bf5bcd2ef1ee7d6ab25e8fc97ac4eed99b677216bc` |

ext4 label `ps5-steamos`, UUID `7b1c9e3a-5d1e-5c43-9a77-3e0b5a1f6d20`, 4 KiB blocks, 3,145,728 blocks, 786,432 inodes of 256 B, features
`has_journal ext_attr resize_inode dir_index filetype extent 64bit flex_bg casefold sparse_super large_file huge_file dir_nlink extra_isize metadata_csum`
(the Kubuntu feature set plus `casefold`: SteamOS's `/home` is casefold ext4 for Proton; the core kernel has `CONFIG_UNICODE=y`, B14 mounted a casefold ext4 home).
149,355 inodes used, 1,409,910 blocks (5.4 GiB) free before the first boot. `e2fsck -fn`: clean (`artifacts/images/steamos-ps5/e2fsck.txt`).

Checksum record (also `artifacts/images/steamos-ps5/SHA256SUMS`): image above; `changes.txt` `77036e2f…a274`; `verify-report.txt` `a4eba73b…1876`; the official download below.

## Official source

| | |
| --- | --- |
| Distribution | SteamOS 3.8.14 (`VERSION_ID=3.8.14`, `BUILD_ID=20260707.10`, `VARIANT_ID=steamdeck-oobe`, codename holo, Arch-based, Valve's own repair/recovery image) |
| URL | `https://steamdeck-images.steamos.cloud/recovery/steamdeck-oobe-repair-20260707.10-3.8.14.img.bz2` (listing: `https://steamdeck-images.steamos.cloud/steamos-holo/recovery/`; this is the newest Steam Deck image there; Valve publishes no PC image, the `steamframe-*` images are for the Steam Frame) |
| bytes / sha256 | 3,357,999,306 / `4254ee02ec34ae8add9aceef1881a2ce675a9d0176171df92e0eaa1bf014c594` |
| Vendor checksum | **none exists**: `.sha256`, `.sha256sum`, `.md5`, `.sig` next to the image return 404 (artifacts/images/distro-steamos.json). The pin is the hash of the HTTPS download: first recorded 2026-11-19 by the B14 work, fetched again from this machine 2026-11-24 and identical. |
| Decompressed | 8,120,172,544 bytes GPT disk: esp, efi-A, **rootfs-A (btrfs, label `rootfs`, 5 GiB, 3,557,335,040 bytes used)**, var-A, home |
| Immutable copy | `build/steamos-image/dl/` (read-only). The build works on decompressed copies under `out/tmp`, deleted afterwards. |

The root is the official rootfs-A, not a rebuild. SteamOS here is not ostree/composefs: rootfs-A is a plain btrfs; only `/etc` is overlaid on the Deck and `/var`, `/home` are separate partitions.

## Reproduce

```
tools/steamos-image/build-steamos.sh [--size-mib 12288] [--out build/steamos-image/out] [--pubkey FILE] [--session gaming|desktop] [--no-ubuntu-alias] [--keep-work]
```

Rootless (`podman unshare`, e2fsprogs, the Ubuntu `btrfs-progs` package unpacked under `build/steamos-image/tools` when the host has no `btrfs`; no mount, no sudo).
About 5 minutes, ~27 GB peak under `build/`. Steps: download+sha256 check → bunzip2 → cut rootfs-A → `btrfs restore -x -m -S` → **re-apply the modes from the btrfs metadata** → manifest → surgery → `mke2fs -d` → `e2fsck` → verification. Files: `build-steamos.sh`, `steamos-surgery.py` (the changes), `btrfs_truth.py`, `verify-steamos-image.py`, `smoke-qemu.sh`. Fixed UUID, hash seed and fake time make the mke2fs step deterministic; byte-identical rebuilds were **not** tested.

## Conversion facts (not rootfs edits)

- `btrfs restore -m` chmods and then chowns, and chown clears setuid/setgid: the first build lost the setuid bit of `sudo`, `su`, `mount`, `passwd`, `pkexec`, `fusermount3` and 31 more files (found by the smoke boot: `sudo: /usr/bin/sudo must be owned by uid 0 and have the setuid bit set`). `btrfs_truth.py` now parses `btrfs inspect-internal dump-tree -t 5`, re-applies all 37 modes with a special bit and requires every one of the 149,294 paths to equal the btrfs metadata (mode, uid, gid, xattr names): `btrfs-truth.txt` = 0 mismatches.
- File capabilities survive as plain v2 `security.capability` (`01 00 00 02 …`, VFS_CAP_REVISION_2): `mke2fs -d` runs inside the same user namespace that restored them, so the user-namespace v3 rootid form is never written, and the build fails if a v3 value appears. This is the `--xattrs-include='*'` lesson of the Kubuntu tar import applied to btrfs. `btrfs.compression` (btrfs-internal) is the only xattr dropped; all other `btrfs restore` messages fail the build.
- No ACL xattrs exist in the stock rootfs (the 9 xattr-carrying paths are the 9 capability files).
- btrfs hard links come out as separate files (restore does not link them); the tree is 6.5 GB, 149,294 paths.

## Changes to the stock rootfs (every change; `artifacts/images/steamos-ps5/changes.txt`)

No package is removed or edited; stock units are only masked (`/etc/systemd/system/X -> /dev/null`).

1. `/etc/fstab`: the three Deck lines `/dev/disk/by-partsets/{self/efi,shared/esp,shared/home}` are commented with `#ps5: `; added `/dev/vda / ext4 defaults,x-systemd.growfs 0 1`, `/home /home none bind 0 0`, `/etc /etc none bind 0 0`.
   - `x-systemd.growfs` on `/` makes the stock `systemd-growfs-root.service` grow the ext4 to the disk size on every boot (this is what makes the 12 → 32 GiB expansion automatic; `sudo resize2fs /dev/vda` does the same by hand).
   - The `/home` and `/etc` self binds give the stock `home.mount`/`etc.mount` (which need `/dev/disk/by-partsets/shared/home` and an overlay on the Deck's var partition) a mount that succeeds, so `RequiresMountsFor=` units and the offload binds work. The `/etc` overlay is replaced because overlayfs refuses a casefold ext4 (`overlay: case-insensitive capable filesystem on /etc not supported`, seen on the first smoke boot, which left `etc.mount` and six gpg sockets failed). `/etc` is therefore plain and writable.
2. Masked (Deck hardware, boot chain, update path): `jupiter-biosupdate`, `jupiter-controller-update`, `jupiter-fan-control`, `cec-sysconf`, `pipewire-sysconf`, `wireplumber-sysconf` (Deck DMI profiles), `steamos-install-steamcl` (installs the EFI loader to `/esp`), `steamos-boot` (A/B boot bookkeeping on `/efi`), `kdumpst-init` (kexec crash dumps), `atomupd` (the SteamOS atomic auto-update daemon; an A/B update cannot apply to this single image). `steamos-install-grub` was already masked by Valve. B14 saw the DMI/steamcl/kdumpst units fail under the core; they no longer start.
3. Layout of the Deck's home partition as directories of the one filesystem: `/home/.steamos/offload/{nix,opt,root,srv/{ftp,http},var/{cache/pacman,lib/{docker,flatpak,steamos-log-submitter,systemd/coredump},log,tmp}}` (sources of the stock `steamos-offload` bind mounts; `var/tmp` is 1777, `srv/ftp` is 0555 root:ftp).
4. Accounts. `deck` (uid/gid 1000, the stock account and stock autologin user) gets the password `lkl-g-k1` (the Kubuntu test password; the stock hash is empty). **Alias login `ubuntu`** = the same uid/gid 1000, home `/home/deck`, same password, listed after `deck` so `getpwuid(1000)` stays `deck`: it exists only so the Kubuntu test contract `ssh ubuntu@…` works; `--no-ubuntu-alias` omits it. Stock sudoers (`%wheel ALL=(ALL) ALL`, password required) are unchanged.
5. `/home/deck` is created with the stock `/usr/lib/steamos/steamos-create-homedir 1000` (what `steamos-create-homedir.service` does on first boot; the unit then exits at once).
6. SSH: `build/test-image-keys/id_ed25519_gputest.pub` is the only key in `/home/deck/.ssh/authorized_keys` and `/root/.ssh/authorized_keys` (0700/0600; `/root` is bind-mounted from `/home/.steamos/offload/root`, so that copy carries the key too). `sshd.service` is enabled (`multi-user.target.wants`); stock `sshd_config` (key login, `PermitRootLogin prohibit-password`). Host keys are generated by the stock `sshdgenkeys.service` on first boot.
7. NetworkManager: verified enabled in the stock tree (`NetworkManager.service`, `NetworkManager-wait-online.service`); not changed. Stock config: DHCP on any ethernet device (auto-created "Wired connection 1"), `dns=systemd-resolved`, iwd for Wi-Fi. No NetworkManager profile, netplan or networkd file is added.
8. Autologin: unchanged stock `/etc/sddm.conf.d/steamos.conf` (`User=deck`, `Session=gamescope-wayland.desktop`, `Relogin=true`) = the Gaming session. `--session desktop` adds `/etc/sddm.conf.d/zz-ps5-autologin.conf` (`Session=plasma.desktop`, Plasma Wayland) and is **not** what was built.
9. `/.ROOTFS_RW`: the token `steamos-readonly disable` leaves. The Deck's read-only protection is a btrfs property toggled by `steamos-readonly`; this root is a plain rw ext4 mounted rw, so `/usr` is writable (`touch /usr/bin/x` as root succeeds). `steamos-readonly` itself is btrfs-only and prints `Unrecognized root filesystem type ext4`, exit 1 (so Settings → developer-mode toggles that call it fail; the root is writable regardless).

First boot (stock, not changed): `/etc/machine-id` is generated, `/home/swapfile` (1 GiB, `mkswap --file`) is created by `swapfile.service`, zram swap starts, host keys are generated.

## Verification record

Ran (host, `build/steamos-image/out/verify-report.txt`, `artifacts/images/steamos-ps5/`):
- sha256 of the download (matches the pin) and of the finished image, recomputed after the smoke boot (unchanged).
- `e2fsck -fn` clean; `dumpe2fs -h`: whole disk, no partition table (`sfdisk -d` empty, no MBR/GPT signature).
- `btrfs_truth.py`: tree vs btrfs metadata: 149,294 paths, 0 mismatches (mode incl. setuid/setgid/sticky, uid, gid, xattr names).
- `verify-steamos-image.py` (all read-only on the image): 1. every dentry of the image via `debugfs ls -p` equals the tree in file type+mode, uid, gid: 149,344 tree paths, 0 mismatches; 2. the 9 xattr paths via `debugfs ea_list`: names and bytes equal, all VFS_CAP_REVISION_2: `newuidmap cap_setuid=ep`, `newgidmap cap_setgid=ep`, `kwin_wayland cap_sys_nice=ep`, `gamescope cap_sys_nice=eip`, `nethogs`, `btop`, `ksystemstats_intel_helper`, `ksgrd_network_helper`, `gst-ptp-helper` (`ping` carries no capability in SteamOS and no setuid bit; ping as `deck` worked in the smoke boot [INFERENCE: through `net.ipv4.ping_group_range`]); 3. no stock path removed, no stock metadata or xattr changed, only the 50 added paths of the changes list exist; 4. `debugfs rdump /` of the whole image vs the tree with `diff -rq --no-dereference`: 0 differences (file data and symlink targets); 5. the surgery expectations (fstab lines, owners/modes of `/home/deck`, `.ssh`, `/root/.ssh`, offload dirs, shadow hash, sshd link). RESULT: PASS.
- Smoke boot with a real systemd (`smoke-qemu.sh`, qemu/TCG without KVM because this account cannot open `/dev/kvm`): the image's own kernel and initramfs (Valve `6.16.12-valve24.4-1-neptune`, taken out of `/boot` of the image, `disablehooks=steamos root=/dev/vda`), a qcow2 overlay on the image (the image is never written) grown to 16 GiB, virtio-blk `/dev/vda`, user-mode NAT with ssh forward. Outcome (`smoke-qemu-ssh-evidence.txt`, `smoke-qemu-serial.log`): `graphical.target` reached in 32 s userspace; `systemctl is-system-running` = `running`, `systemctl --failed` empty; `/` ext4 rw on `/dev/vda`, `/home`, `/etc`, `/root`, `/opt`, `/srv`, `/nix`, `/var/log`, `/var/tmp`, … mounted as binds of the one filesystem; `systemd-growfs-root.service` "Successfully resized "/" to 16G"; NetworkManager enabled and active, `enp0s2` DHCP `10.0.2.15/24` via `10.0.2.2`, DNS resolves; ssh key login works as `deck`, `ubuntu` (uid 1000 = deck) and `root`; `deck` password `lkl-g-k1` works with `sudo` (setuid intact); ping as `deck` works; `getcap` shows the 9 capabilities; swap file and zram active; sddm autologin started `start-gamescope-session` as `deck` (the Gaming session); all masked units report `masked`; `systemctl poweroff` ended with `reboot: Power down`. `systemd-analyze verify` of `home.mount etc.mount root.mount var-log.mount systemd-growfs-root.service sshd.service NetworkManager.service sddm.service` in that boot: no error except the missing man pages. The first image (before the two fixes above) failed this boot with `etc.mount` failed and `sudo` without setuid; its evidence is kept as `smoke-qemu-1-etc-overlay-failure-ssh-evidence.txt`.
- Prior core evidence for the same userland: B14 booted SteamOS 3.8.14 under the core (`artifacts/images/b14-steamos-core-boot.txt`, `distro-steamos.json`) to graphical.target with sddm/sshd/NetworkManager, using the Deck partition layout through harness `xmounts`.

Did **not** run:
- No boot on the LKL core, in a VM-tier slot or on the console. A slot boot needs the stock-distro harness (`scripts/distro/lkl-up.py`, GPT-disk manifests, sealed blob, image push to kvmhost); a bare whole-disk ext4 manifest for it does not exist and building one means touching harness files owned by others. The qemu boot above uses Valve's 6.16 kernel, not our 6.12 LKL kernel, no virtio-gpu/Venus and no GPU: the gamescope session started and then aborted there (no DRM/Vulkan device) — that is not a finding about the PS5 path.
- No upload, no console expansion, no check of the casefold root on the core (only B14's casefold home).
- Steam client first-run (OOBE downloads), Proton, audio, gamepad input were not exercised.
- Byte-identical rebuild not tested.

## Mesa / Vulkan: what the PS5 path needs versus what SteamOS ships

PS5 requirement (docs/PS5_WAYLAND_VENUS_PULSE_PLAN.md §3.9, §3.10, §3.13): upstream Mesa >= 25.2 with the Venus ICD (25.2 is the first whose Venus picks CPU-copy presentation when the renderer has no dma-buf, `vn_wsi.c:81-92`; 25.0/25.1 hard-code `sw_device = false`); Mesa >= 25.3 does not crash on virtio-mmio (Ubuntu 24.04's 25.2.8 ships `libvulkan_asahi.so` and needed a workaround).

SteamOS 3.8.14 (read from `usr/lib/holo/pacmandb` and the extracted files):

| Package | Version |
| --- | --- |
| mesa (Valve "radeonsi" branch) | `25.3.0.213835.radeonsi_25.3.0-4.1` (`libgallium-25.3.0.so`; `dri/`: `virtio_gpu_dri.so` (virgl), `zink_dri.so`, `swrast_dri.so`/`kms_swrast_dri.so` (llvmpipe), `radeonsi_dri.so`, `iris_dri.so`) |
| vulkan-virtio (Venus) | `25.3.0.213835.radeonsi_25.3.0-4.1`, `/usr/share/vulkan/icd.d/virtio_icd.x86_64.json` → `/usr/lib/libvulkan_virtio.so`, api_version 1.4.328; the 32-bit pair `lib32-vulkan-virtio` is there too |
| vulkan-radeon / vulkan-intel | `26.0.0_devel.214836.steamos_25.11.14-1` / `25.3.0.213835.radeonsi_25.3.0-4.1` (ICDs present, find no device on the PS5 guest) |
| vulkan-icd-loader | `1.4.321.0-1`; layers `MESA_device_select`, `MESA_anti_lag`, `FROG_gamescope_wsi`, MangoHud |
| libdrm / libglvnd / llvm-libs | `2.4.129-1.1` / `1.7.0-3` / `20.1.8-1` |
| gamescope / kwin / plasma-desktop / qt6-base / xwayland | `3.16.23.2-1` / `6.4.3-1.12` / `6.4.3-1` / `6.9.1-5` / `24.1.10-1.2` |
| systemd / NetworkManager / openssh | `257.7-2.5` / `1.52.1-1.2` / `10.0p1-4` |

Assessment:
- **Venus: compatible.** Mesa 25.3.0 >= 25.2, `vulkan-virtio` installed, no Asahi ICD in the package set (`icd.d` has intel, radeon, virtio only), so the Ubuntu-24.04 Asahi problem does not arise. Same stack the plan assumes for "stock distributions".
- **OpenGL: llvmpipe/zink without the dma-buf work.** As on every stock distribution (§3.10) GL reaches the GPU only after S1+S2 (gpud dma-buf emulation, ps5wl `zwp_linux_dmabuf_v1`); until then GL is llvmpipe, KWin composites on the CPU. SteamOS adds nothing here.
- **Gaming mode (the stock autologin) is the one flagged incompatibility.** gamescope 3.16.23.2 needs `VK_KHR_external_memory_fd` and `VK_EXT_external_memory_dma_buf` unconditionally (§3.13: starts only with S1, presents nested only with S2) and the embedded session needs KMS (B18, §3.20). If the core build you run lacks them, the autologin session loops/aborts (as it did in the qemu smoke boot, for lack of any GPU); ssh and NetworkManager still work. Switch to the Desktop session (Plasma 6.4.3 Wayland, "works like any distribution", §3.13) with the root command below, or rebuild with `--session desktop`.
- Kernel dependencies of this userland: systemd 257 (cgroup v2, autofs, FUSE, user namespaces, overlayfs, BPF — all in `config/lkl-systemd.config`), `CONFIG_UNICODE` for casefold ext4 (in the config), nftables for `firewalld` (`config/lkl-containers.fragment`; B14 saw `firewalld.service` fail under the core, cause not recorded, so expect `systemctl is-system-running` = `degraded` with that one unit failed; it started fine under Valve's kernel in the smoke boot).
- Deck-only services that still start but find no hardware and are harmless: `steamos-manager`, `steamos-powerbuttond`, `gpu-trace`, `vpower` (conditional), `steamos-cfs-debugfs-tunings`.

## Upload and expand (the Kubuntu procedure; you run these, nothing here does)

1. Upload `build/steamos-image/out/root-steamos-3.8.14-12288m.img` (12,884,901,888 bytes) to a **new** name, e.g. `/data/lkl/steamos-root.img`; never over `/data/lkl/root.img` or an existing test image. Compare the SHA256 of all 12,884,901,888 logical bytes on the console against `d6a5b88ec7182ed1815ec5bf5bcd2ef1ee7d6ab25e8fc97ac4eed99b677216bc` before the rename (the console owner's `verify-image-sha.elf <image> <sha>` as for the Kubuntu images).
2. Expand to 32 GiB (34,359,738,368 bytes), between sessions, with the established tool (one zero byte at offset 32 GiB − 1 over FTP port 2121; it refuses unless the current size is `--from-bytes`):
   `build/winevenus-gputest-20261121/expand-image-ftp.py --host <ps5> --port 2121 --path /data/lkl/steamos-root.img --from-bytes 12884901888 --to-bytes 34359738368 --extend`
   Optional read-only proof on the console: `image-extent-check.elf /data/lkl/steamos-root.img 12884901888 d6a5b88ec7182ed1815ec5bf5bcd2ef1ee7d6ab25e8fc97ac4eed99b677216bc 34359738368` (the Kubuntu README's step 3).
3. Boot with the usual core arguments (root disk 0, `root=/dev/vda`, no partition, ext4). On the first boot `systemd-growfs-root.service` grows the filesystem to 32 GiB (`df -h /` ≈ 31 GiB); if it did not: `sudo resize2fs /dev/vda` (online resize works on our kernel, `resize_inode` is present).
4. Login: `ssh -i /home/netham45/lkl-kernel/build/test-image-keys/id_ed25519_gputest -p 22 deck@<ps5-host>` (or `ubuntu@`, or `root@`); sudo password `lkl-g-k1`. The PS5's TCP port 22 must be free for guest sshd to bind. Network: virtio-net NAT, NetworkManager DHCP should give `10.0.2.15/24` via `10.0.2.2` on the ethernet device (the Kubuntu contract; under qemu the device was `enp0s2` and got exactly that; its name under the core was not observed).
5. To get the Desktop session without rebuilding: `ssh root@… "printf '[Autologin]\nUser=deck\nSession=plasma.desktop\nRelogin=true\n' > /etc/sddm.conf.d/zz-ps5-autologin.conf"` and restart sddm (or reboot); delete the file to return to the stock Gaming session.
