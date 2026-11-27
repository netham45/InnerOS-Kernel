#!/usr/bin/env python3
"""Build pinned FreeBSD CIDATA or derive a per-run seed from a pinned image."""

import argparse
import hashlib
import json
import os
from pathlib import Path
import platform
import shutil
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
IMAGE_SIZE = 2 * 1024 * 1024
VOLUME_ID = 1280003121
SYSCALL_ARCHIVE = ROOT / "build/ps5-syscall-sweep/syscalls.tar.xz"
LMBENCH_ARCHIVE = ROOT / "build/ps5-lmbench/lmbench.tar.xz"
SYSCALL_FILENAME = "sysbench"
LMBENCH_FILENAME = "lmbench.txz"



def fail(message):
    raise SystemExit(f"ubuntu-image-seed: {message}")


def sha256(path):
    digest = hashlib.sha256()
    with path.open("rb") as source:
        for block in iter(lambda: source.read(1024 * 1024), b""):
            digest.update(block)
    return digest.hexdigest()


def normalize_public_key(value):
    lines = value.splitlines()
    if len(lines) != 1 or not lines[0].startswith("ssh-ed25519 "):
        fail("public key must contain exactly one OpenSSH ED25519 key")
    fields = lines[0].split()
    if len(fields) < 2:
        fail("public key is incomplete")
    return " ".join(fields)


def read_public_key(path):
    try:
        value = path.read_text(encoding="ascii")
    except (OSError, UnicodeError) as error:
        fail(f"cannot read public key {path}: {error}")
    return normalize_public_key(value)


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--public-key", type=Path, required=True)
    parser.add_argument("--record", type=Path)
    parser.add_argument("--additional-public-key", action="append", default=[])
    parser.add_argument("--hostname", default="lkl-ubuntu")
    parser.add_argument("--instance-id", default="lkl-stock-first-boot")
    parser.add_argument("--base-image", type=Path,
                        help="copy a pinned FreeBSD-built CIDATA image and replace meta-data")
    parser.add_argument("--base-record", type=Path,
                        help="provenance record paired with --base-image")
    args = parser.parse_args()

    if bool(args.base_image) != bool(args.base_record):
        parser.error("--base-image and --base-record must be provided together")
    if not args.instance_id or any(c.isspace() or c in ":#\r\n" for c in args.instance_id):
        parser.error("--instance-id must be a nonempty single YAML-safe token")
    lock = json.loads((ROOT / "sources.lock.json").read_text())[
        "seed_image_builder"
    ]
    tool = Path(lock["path"])
    if not args.base_image:
        if platform.system() != "FreeBSD":
            fail("seed images must be built by the pinned FreeBSD makefs")
        if not tool.is_file():
            fail(f"pinned tool is missing: {tool}")
        observed_tool_sha256 = sha256(tool)
        if observed_tool_sha256 != lock["sha256"]:
            fail(
                f"makefs checksum {observed_tool_sha256} does not match "
                f"lock {lock['sha256']}"
            )

    public_keys = [read_public_key(args.public_key)]
    public_keys.extend(
        normalize_public_key(value) for value in args.additional_public_key
    )
    output = args.output.resolve()
    output.parent.mkdir(parents=True, exist_ok=True)
    record = (args.record or output.with_suffix(output.suffix + ".json")).resolve()
    record.parent.mkdir(parents=True, exist_ok=True)
    if platform.system() == "Linux":
        subprocess.run([
            "make", "build/ps5-syscall-sweep/syscalls.tar.xz",
            "build/ps5-lmbench/lmbench.tar.xz",
        ], cwd=ROOT, check=True, stdout=subprocess.DEVNULL)
    archives = (
        (SYSCALL_ARCHIVE, SYSCALL_FILENAME),
        (LMBENCH_ARCHIVE, LMBENCH_FILENAME),
    )
    for archive, _ in archives:
        if not archive.is_file():
            fail(f"missing static guest benchmark archive: {archive}")
    if sum(archive.stat().st_size for archive, _ in archives) > 1800 * 1024:
        fail("guest benchmark archives exceed the CIDATA 1800 KiB allowance")


    with tempfile.TemporaryDirectory(prefix="lkl-cidata-", dir=output.parent) as name:
        staging = Path(name)
        source = staging / "source"
        source.mkdir(mode=0o700)
        (source / "meta-data").write_text(
            f"instance-id: {args.instance_id}\n"
            f"local-hostname: {args.hostname}\n"
        )
        for archive, filename in archives:
            shutil.copyfile(archive, source / filename)
        # CIDATA is mounted noexec.  Extract the static programs to executable
        # tmpfs before the existing early benchmark runs.
        install_bench = (
            f"tar -xJf /var/lib/cloud/seed/nocloud/{SYSCALL_FILENAME} -C /run"
            f" && mkdir -p /run/ps5-lmbench"
            f" && tar -xJf /var/lib/cloud/seed/nocloud/{LMBENCH_FILENAME}"
            " -C /run/ps5-lmbench"
        )
        # Keep the stock image's SSH settings: overriding them makes cloud-init
        # call systemctl during its boot stages. DNS must be ready in bootcmd;
        # this image runs bootcmd before write_files and runcmd.
        user_data = (
            "#cloud-config\n"
            f"hostname: {args.hostname}\n"
            "users:\n"
            "  - default\n"
            "ssh_authorized_keys:\n"
            + "".join(f"  - {key}\n" for key in public_keys)
            + "bootcmd:\n"
            + "  - " + json.dumps(["sh", "-c", install_bench]) + "\n"
            + "  - [mkdir, -p, /etc/systemd/resolved.conf.d]\n"
            + "  - [sh, -c, 'printf \"[Resolve]\\\\nDNS=1.1.1.1\\\\n\" > "
            "/etc/systemd/resolved.conf.d/host-socket-passthrough.conf']\n"
            + "  - [systemctl, restart, systemd-resolved.service]\n"
        )
        (source / "user-data").write_text(user_data)
        (source / "network-config").write_text(
            "version: 2\n"
            "ethernets:\n"
            "  eth0:\n"
            "    match:\n"
            "      name: eth0\n"
            "    dhcp4: false\n"
            "    dhcp6: false\n"
            "    addresses: [10.0.2.15/24]\n"
            "    routes:\n"
            "      - to: default\n"
            "        via: 10.0.2.2\n"
            "    nameservers:\n"
            "      addresses: [1.1.1.1]\n"
            "    link-local: []\n"
            # NOT optional: netplan only wires systemd-networkd-wait-online (network-online.target) for non-optional links, and the
            # stock-boot gates (scripts/probe-ubuntu-ssh-two-hop.sh, README) require wait-online active.  e8de060f (2026-10-30) added
            # `optional: true` while the in-kernel guest still had no eth0; the link exists now, so the real gate applies.
        )
        temporary_image = staging / "cidata.img"
        if args.base_image:
            base = json.loads(args.base_record.read_text(encoding="utf-8"))
            expected_key_sha256 = hashlib.sha256(
                (public_keys[0] + "\n").encode("ascii")
            ).hexdigest()
            if (base.get("sha256") != sha256(args.base_image)
                    or args.base_image.stat().st_size != IMAGE_SIZE
                    or base.get("builder") != {
                        key: lock[key] for key in
                        ("path", "sha256", "freebsd_release", "freebsd_version")
                    }
                    or base.get("case") != "ubuntu_nocloud_seed_image"
                    or base.get("filesystem") != "msdosfs"
                    or base.get("label") != "CIDATA"
                    or base.get("hostname") != args.hostname
                    or base.get("public_key_sha256") != expected_key_sha256):
                fail("base CIDATA image does not match its pinned record and SSH identity")
            if args.additional_public_key:
                fail("additional public keys require a new FreeBSD-built base image")
            shutil.copyfile(args.base_image, temporary_image)
            for filename in (
                "meta-data", "user-data", "network-config",
                SYSCALL_FILENAME, LMBENCH_FILENAME,
            ):
                subprocess.run(
                    ["mcopy", "-o", "-i", str(temporary_image),
                     str(source / filename), f"::{filename}"], check=True,
                )
        else:
            command = [
                str(tool), "-t", "msdos", "-s", str(IMAGE_SIZE), "-T", "1",
                "-o", f"F=12,L=CIDATA,I={VOLUME_ID}",
                str(temporary_image), str(source),
            ]
            subprocess.run(command, check=True)
        if temporary_image.stat().st_size != IMAGE_SIZE:
            fail("seed image has an unexpected size")
        if args.base_image:
            label = subprocess.run(
                ["mlabel", "-i", str(temporary_image), "-s", "::"],
                check=True, text=True, stdout=subprocess.PIPE,
            ).stdout
            if "CIDATA" not in label:
                fail(f"unexpected seed volume label: {label!r}")
        else:
            filesystem = subprocess.run(
                ["/usr/sbin/fstyp", "-l", str(temporary_image)],
                check=True, text=True, stdout=subprocess.PIPE,
            ).stdout.strip()
            if filesystem != "msdosfs CIDATA":
                fail(f"unexpected seed filesystem identity: {filesystem!r}")
        os.chmod(temporary_image, 0o600)
        temporary_image.replace(output)

    image_sha256 = sha256(output)
    public_key_sha256s = [
        hashlib.sha256((key + "\n").encode("ascii")).hexdigest()
        for key in public_keys
    ]
    details = {
        "case": "ubuntu_nocloud_seed_image",
        "output": str(output),
        "size_bytes": IMAGE_SIZE,
        "sha256": image_sha256,
        "filesystem": "msdosfs",
        "label": "CIDATA",
        "volume_id": VOLUME_ID,
        "hostname": args.hostname,
        "instance_id": args.instance_id,
        "default_user": "ubuntu",
        "ssh_key_type": "ssh-ed25519",
        "public_key_sha256": public_key_sha256s[0],
        "authorized_key_sha256s": public_key_sha256s,
        "guest_benchmarks": [
            {
                "filename": filename,
                "size_bytes": archive.stat().st_size,
                "sha256": sha256(archive),
                "stage": "bootcmd extraction only",
            }
            for archive, filename in archives
        ],
        "network_config": {
            "version": 2,
            "interface": "eth0",
            "method": "host-socket-passthrough",
            "dhcp4": False,
            "dhcp6": False,
            "optional": False,
            "expected_address": "10.0.2.15/24",
            "expected_gateway": "10.0.2.2",
            "global_nameserver": "1.1.1.1",
        },
        "package_installs": [],
        "builder": {
            "path": str(tool),
            "sha256": lock["sha256"],
            "freebsd_release": lock["freebsd_release"],
            "freebsd_version": lock["freebsd_version"],
        },
        "base_image_sha256": base["sha256"] if args.base_image else None,
    }
    record.write_text(json.dumps(details, indent=2, sort_keys=True) + "\n")
    print(json.dumps(details, sort_keys=True))


if __name__ == "__main__":
    main()
