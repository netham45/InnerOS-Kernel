#!/usr/bin/env python3
"""Fetch, authenticate, and provision the pinned Ubuntu root filesystem for LKL.

This creates a raw ext4 filesystem without mounting it or attaching a host block
 device. The verified Canonical tarball and ext4 base remain read-only; callers
 use the separate writable work image.
"""

import datetime
import errno
import hashlib
import json
import os
from pathlib import Path, PurePosixPath
import re
import shutil
import struct
import subprocess
import tarfile
import tempfile


ROOT = Path(__file__).resolve().parents[1]
LOCK_PATH = ROOT / "sources.lock.json"
ARTIFACT_ROOT = ROOT / "artifacts" / "images"
DOWNLOAD_TIMEOUT_SECONDS = 900
METADATA_TIMEOUT_SECONDS = 120
COMMAND_TIMEOUT_SECONDS = 900
CHUNK_SIZE = 4 * 1024 * 1024
SHA256_RE = re.compile(r"^[0-9a-f]{64}$")
SUM_LINE_RE = re.compile(r"^([0-9a-f]{64}) [ *](.+)$")
ALLOWED_TAR_TYPES = {
    tarfile.REGTYPE,
    tarfile.AREGTYPE,
    tarfile.LNKTYPE,
    tarfile.SYMTYPE,
    tarfile.CHRTYPE,
    tarfile.BLKTYPE,
    tarfile.DIRTYPE,
    tarfile.FIFOTYPE,
}


def fail(message):
    raise SystemExit(message)


def require_tool(name):
    path = shutil.which(name)
    if path is None:
        fail(f"required tool not found in PATH: {name}")
    return path


def sha256(path):
    digest = hashlib.sha256()
    with path.open("rb") as source:
        while chunk := source.read(CHUNK_SIZE):
            digest.update(chunk)
    return digest.hexdigest()


def validate_lock(lock):
    required_strings = (
        "release",
        "codename",
        "build",
        "architecture",
        "artifact",
        "url",
        "sha256",
        "manifest",
        "manifest_url",
        "manifest_sha256",
        "sha256sums_url",
        "sha256sums_sha256",
        "sha256sums_signature_url",
        "sha256sums_signature_sha256",
        "signing_key_url",
        "signing_key_sha256",
        "signing_key_fingerprint",
        "archive_format",
        "output_format",
        "filesystem_label",
        "filesystem_uuid",
    )
    for key in required_strings:
        if not isinstance(lock.get(key), str) or not lock[key]:
            fail(f"ubuntu lock field must be a nonempty string: {key}")
    for key in (
        "sha256",
        "manifest_sha256",
        "sha256sums_sha256",
        "sha256sums_signature_sha256",
        "signing_key_sha256",
    ):
        if not SHA256_RE.fullmatch(lock[key]):
            fail(f"ubuntu lock field is not a lowercase SHA256 digest: {key}")
    for key in (
        "artifact_size_bytes",
        "archive_uncompressed_size_bytes",
        "archive_member_count",
        "manifest_size_bytes",
        "sha256sums_size_bytes",
        "sha256sums_signature_size_bytes",
        "signing_key_size_bytes",
        "raw_image_size_bytes",
    ):
        if not isinstance(lock.get(key), int) or lock[key] <= 0:
            fail(f"ubuntu lock field must be a positive integer: {key}")
    packages = lock.get("expected_packages")
    if not isinstance(packages, dict) or not packages:
        fail("ubuntu lock expected_packages must be a nonempty object")
    if not all(isinstance(k, str) and isinstance(v, str) for k, v in packages.items()):
        fail("ubuntu lock expected_packages keys and values must be strings")
    if lock["architecture"] != "amd64":
        fail("the Ubuntu image provisioner only supports the locked amd64 image")
    if lock["archive_format"] != "tar.xz":
        fail("the Ubuntu image provisioner requires a locked tar.xz root archive")
    if lock["output_format"] != "raw ext4":
        fail("the Ubuntu image provisioner only creates a raw ext4 image")
    if lock["raw_image_size_bytes"] % 4096:
        fail("raw_image_size_bytes must be divisible by the 4096-byte block size")
    filesystem_label = lock["filesystem_label"]
    if (
        len(filesystem_label.encode("utf-8")) > 16
        or re.fullmatch(r"[A-Za-z0-9][A-Za-z0-9._-]*", filesystem_label) is None
    ):
        fail("filesystem_label must be a filename-safe ext4 label of at most 16 bytes")


def download(curl, url, destination, expected_sha256, expected_size=None):
    if expected_size is None:
        fail(f"download has no locked byte bound: {url}")
    if destination.is_symlink() or (destination.exists() and not destination.is_file()):
        fail(f"download destination is not a regular project file: {destination}")
    if destination.exists():
        actual_size = destination.stat().st_size
        actual_sha256 = sha256(destination)
        if expected_size is not None and actual_size != expected_size:
            fail(
                f"existing download has wrong size: {destination}\n"
                f"actual {actual_size}, expected {expected_size}; refusing to replace it"
            )
        if actual_sha256 != expected_sha256:
            fail(
                f"existing download checksum mismatch: {destination}\n"
                f"actual {actual_sha256}, expected {expected_sha256}; refusing to replace it"
            )
        if destination.stat().st_mode & 0o222:
            try:
                destination.chmod(0o444)
            except PermissionError:
                fail(f"verified download is writable and cannot be made read-only: {destination}")
        return {
            "bytes": actual_size,
            "path": str(destination.relative_to(ROOT)),
            "sha256": actual_sha256,
            "url": url,
        }

    destination.parent.mkdir(parents=True, exist_ok=True)
    temporary = destination.with_name(f".{destination.name}.download.{os.getpid()}")
    timeout = DOWNLOAD_TIMEOUT_SECONDS if expected_size and expected_size > 1024 * 1024 else METADATA_TIMEOUT_SECONDS
    command = [
        curl,
        "--fail",
        "--location",
        "--proto",
        "=https",
        "--tlsv1.2",
        "--connect-timeout",
        "20",
        "--max-time",
        str(timeout),
        "--retry",
        "3",
        "--retry-delay",
        "2",
        "--retry-max-time",
        str(timeout),
        "--max-filesize",
        str(expected_size),
        "--show-error",
        "--silent",
        "--output",
        str(temporary),
        url,
    ]
    try:
        subprocess.run(command, check=True, timeout=timeout + 30)
        actual_size = temporary.stat().st_size
        actual_sha256 = sha256(temporary)
        if expected_size is not None and actual_size != expected_size:
            fail(
                f"download size mismatch for {url}: actual {actual_size}, expected {expected_size}"
            )
        if actual_sha256 != expected_sha256:
            fail(
                f"download checksum mismatch for {url}:\n"
                f"actual {actual_sha256}, expected {expected_sha256}"
            )
        temporary.chmod(0o444)
        os.replace(temporary, destination)
    finally:
        temporary.unlink(missing_ok=True)
    return {
        "bytes": actual_size,
        "path": str(destination.relative_to(ROOT)),
        "sha256": actual_sha256,
        "url": url,
    }


def verify_signed_sums(gpg, gpgv, key_path, signature_path, sums_path, fingerprint):
    with tempfile.TemporaryDirectory(prefix="ubuntu-cloud-key-") as temp_directory:
        temporary = Path(temp_directory)
        gnupg_home = temporary / "gnupg"
        gnupg_home.mkdir(mode=0o700)
        environment = os.environ.copy()
        environment["GNUPGHOME"] = str(gnupg_home)
        key_result = subprocess.run(
            [gpg, "--batch", "--with-colons", "--show-keys", "--with-fingerprint", str(key_path)],
            check=True,
            text=True,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            timeout=METADATA_TIMEOUT_SECONDS,
            env=environment,
        )
        fingerprints = {
            fields[9].upper()
            for line in key_result.stdout.splitlines()
            if (fields := line.split(":"))[0] == "fpr" and len(fields) > 9
        }
        expected = fingerprint.replace(" ", "").upper()
        if expected not in fingerprints:
            fail(
                f"Ubuntu signing key fingerprint mismatch: expected {expected}, "
                f"found {sorted(fingerprints)}"
            )

        keyring = temporary / "ubuntu-cloud-image.gpg"
        subprocess.run(
            [
                gpg,
                "--batch",
                "--yes",
                "--output",
                str(keyring),
                "--dearmor",
                str(key_path),
            ],
            check=True,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            timeout=METADATA_TIMEOUT_SECONDS,
            env=environment,
        )
        result = subprocess.run(
            [
                gpgv,
                "--status-fd=1",
                "--keyring",
                str(keyring),
                str(signature_path),
                str(sums_path),
            ],
            check=True,
            text=True,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            timeout=METADATA_TIMEOUT_SECONDS,
        )
    valid_fingerprints = {
        line.split()[2].upper()
        for line in result.stdout.splitlines()
        if line.startswith("[GNUPG:] VALIDSIG ") and len(line.split()) > 2
    }
    if valid_fingerprints != {expected}:
        fail(
            "signed SHA256SUMS did not have exactly the locked valid signature: "
            f"expected {expected}, found {sorted(valid_fingerprints)}"
        )
    return expected


def parse_sums(path):
    sums = {}
    for line_number, line in enumerate(path.read_text(encoding="utf-8").splitlines(), 1):
        match = SUM_LINE_RE.fullmatch(line)
        if match is None:
            fail(f"invalid SHA256SUMS line {line_number}")
        digest, name = match.groups()
        if name in sums:
            fail(f"duplicate SHA256SUMS entry: {name}")
        sums[name] = digest
    return sums


def parse_manifest(path):
    packages = {}
    for line_number, line in enumerate(path.read_text(encoding="utf-8").splitlines(), 1):
        fields = line.split("\t")
        if len(fields) != 2 or not all(fields):
            fail(f"invalid Ubuntu package manifest line {line_number}")
        package, version = fields
        if package in packages:
            fail(f"duplicate package in Ubuntu manifest: {package}")
        packages[package] = version
    return packages


def safe_archive_name(value, description):
    if not value or "\x00" in value:
        fail(f"unsafe empty or NUL-containing {description} in root archive")
    path = PurePosixPath(value)
    if path.is_absolute() or ".." in path.parts:
        fail(f"unsafe {description} in root archive: {value!r}")
    normalized = str(path)
    if normalized in ("", "."):
        fail(f"unsafe root {description} in root archive: {value!r}")
    return normalized


def elf_machine(path, member):
    source = path.extractfile(member)
    if source is None:
        fail(f"cannot read required regular archive member: {member.name}")
    header = source.read(20)
    if len(header) != 20 or header[:4] != b"\x7fELF":
        fail(f"required archive member is not ELF: {member.name}")
    if header[4] != 2 or header[5] != 1:
        fail(f"required archive member is not little-endian ELF64: {member.name}")
    return struct.unpack_from("<H", header, 18)[0]


def inspect_root_archive(xz, archive, lock):
    xz_result = subprocess.run(
        [xz, "--robot", "--list", str(archive)],
        check=True,
        text=True,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        timeout=METADATA_TIMEOUT_SECONDS,
    )
    totals = [line.split("\t") for line in xz_result.stdout.splitlines() if line.startswith("totals\t")]
    if len(totals) != 1 or len(totals[0]) < 5:
        fail("xz did not report exactly one root archive totals record")
    try:
        compressed_bytes = int(totals[0][3])
        uncompressed_bytes = int(totals[0][4])
    except ValueError:
        fail("xz reported nonnumeric root archive sizes")
    if compressed_bytes != lock["artifact_size_bytes"]:
        fail(
            f"xz compressed size mismatch: actual {compressed_bytes}, "
            f"expected {lock['artifact_size_bytes']}"
        )
    if uncompressed_bytes != lock["archive_uncompressed_size_bytes"]:
        fail(
            f"xz uncompressed size mismatch: actual {uncompressed_bytes}, "
            f"expected {lock['archive_uncompressed_size_bytes']}"
        )
    try:
        with tarfile.open(archive, mode="r:xz") as root_tar:
            members = root_tar.getmembers()
            if len(members) != lock["archive_member_count"]:
                fail(
                    f"root archive member count mismatch: actual {len(members)}, "
                    f"expected {lock['archive_member_count']}"
                )
            names = {}
            symlinks = set()
            hardlinks = {}
            capability_xattrs = 0
            acl_xattrs = []
            root_fstab_spec = None
            for member in members:
                name = safe_archive_name(member.name, "member name")
                if name in names:
                    fail(f"duplicate root archive member: {name}")
                if member.type not in ALLOWED_TAR_TYPES:
                    fail(f"unsupported type for root archive member: {name}")
                names[name] = member
                if member.issym():
                    symlinks.add(name)
                if member.islnk():
                    hardlinks[name] = safe_archive_name(
                        member.linkname, f"hard-link target for {name}"
                    )
                if "SCHILY.xattr.security.capability" in member.pax_headers:
                    capability_xattrs += 1
                for attribute in ("system.posix_acl_access", "system.posix_acl_default"):
                    value = member.pax_headers.get(f"SCHILY.xattr.{attribute}")
                    if value is not None:
                        acl_xattrs.append({
                            "path": name,
                            "attribute": attribute,
                            "value_hex": value.encode("utf-8", "surrogateescape").hex(),
                        })

            for name in names:
                parts = PurePosixPath(name).parts
                for length in range(1, len(parts)):
                    prefix = "/".join(parts[:length])
                    if prefix in symlinks:
                        fail(f"root archive member descends through symlink {prefix}: {name}")
            for name, target in hardlinks.items():
                target_member = names.get(target)
                if target_member is None or not target_member.isreg():
                    fail(f"root archive hard link has no regular target: {name} -> {target}")
                target_parts = PurePosixPath(target).parts
                for length in range(1, len(target_parts)):
                    prefix = "/".join(target_parts[:length])
                    if prefix in symlinks:
                        fail(
                            f"root archive hard-link target descends through symlink "
                            f"{prefix}: {name} -> {target}"
                        )

            required = {
                "etc/fstab": "regular",
                "sbin": "symlink",
                "usr/sbin/init": "symlink",
                "usr/lib/systemd/systemd": "regular",
                "usr/lib/x86_64-linux-gnu/libc.so.6": "regular",
            }
            for name, kind in required.items():
                member = names.get(name)
                if member is None:
                    fail(f"required root archive member is absent: {name}")
                if kind == "symlink" and not member.issym():
                    fail(f"required root archive member is not a symlink: {name}")
                if kind == "regular" and not member.isreg():
                    fail(f"required root archive member is not regular: {name}")
            if names["sbin"].linkname != "usr/sbin":
                fail("root archive sbin symlink does not target usr/sbin")
            if names["usr/sbin/init"].linkname != "../lib/systemd/systemd":
                fail("root archive init symlink does not target systemd")
            for name in ("usr/lib/systemd/systemd", "usr/lib/x86_64-linux-gnu/libc.so.6"):
                if elf_machine(root_tar, names[name]) != 62:
                    fail(f"required root archive ELF is not AMD64: {name}")
            fstab_member = names["etc/fstab"]
            if fstab_member.size > 64 * 1024:
                fail("root archive etc/fstab exceeds the 64 KiB inspection bound")
            fstab_source = root_tar.extractfile(fstab_member)
            if fstab_source is None:
                fail("cannot read root archive etc/fstab")
            try:
                fstab = fstab_source.read(64 * 1024 + 1).decode("utf-8")
            except UnicodeDecodeError:
                fail("root archive etc/fstab is not UTF-8")
            root_entries = []
            for line in fstab.splitlines():
                fields = line.partition("#")[0].split()
                if len(fields) >= 2 and fields[1] == "/":
                    root_entries.append(fields[0])
            if len(root_entries) != 1:
                fail("root archive etc/fstab must contain exactly one root entry")
            root_fstab_spec = root_entries[0]
            expected_root_spec = f"LABEL={lock['filesystem_label']}"
            if root_fstab_spec != expected_root_spec:
                fail(
                    f"root archive etc/fstab uses {root_fstab_spec!r} for /, "
                    f"but filesystem_label requires {expected_root_spec!r}"
                )
    except (tarfile.TarError, OSError) as error:
        fail(f"cannot inspect locked Ubuntu root archive: {error}")
    return {
        "compressed_bytes": compressed_bytes,
        "uncompressed_bytes": uncompressed_bytes,
        "members": len(members),
        "security_capability_xattrs": capability_xattrs,
        "acl_xattrs": acl_xattrs,
        "systemd_path": "usr/lib/systemd/systemd",
        "libc_path": "usr/lib/x86_64-linux-gnu/libc.so.6",
        "root_fstab_spec": root_fstab_spec,
    }


def verify_existing_base(base, work, metadata_path, lock):
    if not metadata_path.exists():
        fail(f"base image exists without provisioning metadata: {base}")
    try:
        metadata = json.loads(metadata_path.read_text(encoding="utf-8"))
        expected = metadata["base_image"]["sha256"]
        recorded_bytes = metadata["base_image"]["bytes"]
        recorded_base_format = metadata["base_image"]["format"]
        recorded_base_path = metadata["base_image"]["path"]
        recorded_source = metadata["downloads"]["root_archive"]["sha256"]
        recorded_build = metadata["build"]
        recorded_label = metadata["filesystem"]["label"]
        recorded_uuid = metadata["filesystem"]["uuid"]
        recorded_root_spec = metadata["archive_inspection"]["root_fstab_spec"]
        recorded_work_base = metadata["work_image"]["base_sha256"]
        recorded_work_format = metadata["work_image"]["format"]
        recorded_work_path = metadata["work_image"]["path"]
    except (OSError, json.JSONDecodeError, KeyError, TypeError) as error:
        fail(f"invalid provisioning metadata {metadata_path}: {error}")
    if (
        recorded_bytes != lock["raw_image_size_bytes"]
        or recorded_base_format != lock["output_format"]
        or recorded_base_path != str(base.relative_to(ROOT))
        or recorded_source != lock["sha256"]
        or recorded_build != lock["build"]
        or recorded_label != lock["filesystem_label"]
        or recorded_uuid != lock["filesystem_uuid"]
        or recorded_root_spec != f"LABEL={lock['filesystem_label']}"
        or recorded_work_base != expected
        or recorded_work_format != lock["output_format"]
        or recorded_work_path != str(work.relative_to(ROOT))
    ):
        fail(f"provisioning metadata does not match the current Ubuntu lock: {metadata_path}")
    actual = sha256(base)
    if actual != expected:
        fail(f"base image checksum mismatch: actual {actual}, expected {expected}")
    return metadata, actual


def copy_sparse(source, destination):
    source_size = source.stat().st_size
    with source.open("rb", buffering=0) as input_file, destination.open("xb", buffering=0) as output_file:
        output_file.truncate(source_size)
        position = 0
        seek_data = getattr(os, "SEEK_DATA", None)
        seek_hole = getattr(os, "SEEK_HOLE", None)
        sparse_supported = seek_data is not None and seek_hole is not None
        while sparse_supported and position < source_size:
            try:
                data_start = os.lseek(input_file.fileno(), position, seek_data)
            except OSError as error:
                if error.errno == errno.ENXIO:  # No more data regions.
                    return
                sparse_supported = False
                break
            try:
                data_end = os.lseek(input_file.fileno(), data_start, seek_hole)
            except OSError:
                sparse_supported = False
                break
            os.lseek(input_file.fileno(), data_start, os.SEEK_SET)
            os.lseek(output_file.fileno(), data_start, os.SEEK_SET)
            remaining = min(data_end, source_size) - data_start
            while remaining:
                chunk = input_file.read(min(CHUNK_SIZE, remaining))
                if not chunk:
                    fail(f"unexpected EOF while copying {source}")
                output_file.write(chunk)
                remaining -= len(chunk)
            position = data_end
        if sparse_supported:
            return

        input_file.seek(0)
        output_file.seek(0)
        while chunk := input_file.read(CHUNK_SIZE):
            if any(chunk):
                output_file.write(chunk)
            else:
                output_file.seek(len(chunk), os.SEEK_CUR)
        output_file.truncate(source_size)


def sudo_owner():
    try:
        uid = int(os.environ.get("SUDO_UID", os.getuid()))
        gid = int(os.environ.get("SUDO_GID", os.getgid()))
    except ValueError:
        fail("SUDO_UID and SUDO_GID must be numeric when present")
    return uid, gid


def ext4_acl_from_linux(value):
    """Encode the authenticated Linux ACL in ext4's version-1 disk format."""
    if len(value) < 4 or (len(value) - 4) % 8 or struct.unpack_from("<I", value)[0] != 2:
        fail("root archive contains a malformed Linux POSIX ACL")
    result = bytearray(struct.pack("<I", 1))
    for offset in range(4, len(value), 8):
        tag, permissions, identity = struct.unpack_from("<HHI", value, offset)
        if tag not in (1, 2, 4, 8, 16, 32) or permissions > 7:
            fail("root archive contains an unsupported POSIX ACL entry")
        result.extend(struct.pack("<HH", tag, permissions))
        if tag in (2, 8):
            result.extend(struct.pack("<I", identity))
    return bytes(result)


def restore_archive_acls(debugfs, image, workspace, attributes):
    # libarchive consumes these PAX attributes into its ACL representation,
    # which mke2fs's archive importer does not write. Restore actual archive data.
    def argument(value):
        return '"' + str(value).replace("\\", "\\\\").replace('"', '\\"') + '"'

    for index, attribute in enumerate(attributes):
        expected = ext4_acl_from_linux(bytes.fromhex(attribute["value_hex"]))
        source = workspace / f"acl-{index}.bin"
        readback = workspace / f"acl-{index}.readback"
        source.write_bytes(expected)
        path = argument("/" + attribute["path"])
        name = argument(attribute["attribute"])
        for writable, command in (
            (True, f"ea_set -r -f {argument(source)} {path} {name}"),
            (False, f"ea_get -r -f {argument(readback)} {path} {name}"),
        ):
            subprocess.run(
                [debugfs, *(["-w"] if writable else []), "-R", command, str(image)],
                check=True,
                stdout=subprocess.PIPE,
                stderr=subprocess.PIPE,
                timeout=METADATA_TIMEOUT_SECONDS,
            )
        # debugfs can return zero on command errors; readback is mandatory.
        if not readback.exists() or readback.read_bytes() != expected:
            fail(f"created image did not preserve {attribute['attribute']} on {attribute['path']}")


def build_base_image(mke2fs, tune2fs, debugfs, archive, base, lock, archive_inspection):
    if os.uname().sysname != "Linux":
        fail(
            "a Linux provisioning host is required to preserve Linux ACL and "
            "security.capability metadata; this tooling step is not runtime acceptance"
        )

    base.parent.mkdir(parents=True, exist_ok=True)
    workspace = Path(tempfile.mkdtemp(prefix=".ubuntu-rootfs.build.", dir=base.parent))
    partial = workspace / "rootfs.partial.ext4"
    try:
        with partial.open("xb") as image:
            image.truncate(lock["raw_image_size_bytes"])
        blocks = lock["raw_image_size_bytes"] // 4096
        subprocess.run(
            [
                mke2fs,
                "-q",
                "-F",
                "-t",
                "ext4",
                "-b",
                "4096",
                "-I",
                "256",
                "-m",
                "0",
                "-L",
                lock["filesystem_label"],
                "-U",
                lock["filesystem_uuid"],
                "-O",
                "has_journal,ext_attr,resize_inode,dir_index,filetype,extent,64bit,flex_bg,sparse_super,large_file,huge_file,dir_nlink,extra_isize,metadata_csum",
                "-E",
                "lazy_itable_init=0,lazy_journal_init=0,root_owner=0:0",
                "-d",
                str(archive),
                str(partial),
                str(blocks),
            ],
            check=True,
            timeout=COMMAND_TIMEOUT_SECONDS,
            env={**os.environ, "LC_ALL": "C.UTF-8"},
        )
        restore_archive_acls(debugfs, partial, workspace, archive_inspection["acl_xattrs"])
        filesystem = subprocess.run(
            [tune2fs, "-l", str(partial)],
            check=True,
            text=True,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            timeout=METADATA_TIMEOUT_SECONDS,
        ).stdout
        required_lines = (
            "Filesystem magic number:  0xEF53",
            f"Filesystem volume name:   {lock['filesystem_label']}",
            f"Filesystem UUID:          {lock['filesystem_uuid']}",
            "Block size:               4096",
        )
        for line in required_lines:
            if line not in filesystem:
                fail(f"created image metadata is missing: {line}")
        partial.chmod(0o444)
        os.replace(partial, base)
    finally:
        shutil.rmtree(workspace)


def write_json_atomic(path, value):
    temporary = path.with_name(f".{path.name}.partial.{os.getpid()}")
    try:
        temporary.write_text(json.dumps(value, indent=2, sort_keys=True) + "\n", encoding="utf-8")
        os.replace(temporary, path)
    finally:
        temporary.unlink(missing_ok=True)


def main():
    curl = require_tool("curl")
    gpg = require_tool("gpg")
    gpgv = require_tool("gpgv")
    xz = require_tool("xz")

    try:
        lock = json.loads(LOCK_PATH.read_text(encoding="utf-8"))["ubuntu"]
    except (OSError, json.JSONDecodeError, KeyError) as error:
        fail(f"cannot read Ubuntu source lock: {error}")
    validate_lock(lock)

    release_name = f"ubuntu-{lock['release'].split()[0]}-{lock['build']}-{lock['architecture']}"
    release_directory = ARTIFACT_ROOT / release_name
    download_directory = release_directory / "downloads"
    archive = download_directory / lock["artifact"]
    manifest = download_directory / lock["manifest"]
    sums = download_directory / "SHA256SUMS"
    signature = download_directory / "SHA256SUMS.gpg"
    signing_key = download_directory / "ubuntu-cloud-image-signing-key.asc"
    image_basename = f"{release_name}-{lock['filesystem_label']}"
    base = release_directory / f"{image_basename}.base.ext4"
    work = release_directory / f"{image_basename}.ext4"
    metadata_path = release_directory / f"{image_basename}-provision.json"
    project_root = ROOT.resolve()
    for local_path in (ARTIFACT_ROOT, release_directory):
        if not local_path.resolve().is_relative_to(project_root):
            fail(f"Ubuntu image artifacts must remain project-local: {local_path}")

    records = {
        "signing_key": download(
            curl,
            lock["signing_key_url"],
            signing_key,
            lock["signing_key_sha256"],
            lock["signing_key_size_bytes"],
        ),
        "sha256sums": download(
            curl,
            lock["sha256sums_url"],
            sums,
            lock["sha256sums_sha256"],
            lock["sha256sums_size_bytes"],
        ),
        "sha256sums_signature": download(
            curl,
            lock["sha256sums_signature_url"],
            signature,
            lock["sha256sums_signature_sha256"],
            lock["sha256sums_signature_size_bytes"],
        ),
        "manifest": download(
            curl,
            lock["manifest_url"],
            manifest,
            lock["manifest_sha256"],
            lock["manifest_size_bytes"],
        ),
        "root_archive": download(
            curl,
            lock["url"],
            archive,
            lock["sha256"],
            lock["artifact_size_bytes"],
        ),
    }

    fingerprint = verify_signed_sums(
        gpg,
        gpgv,
        signing_key,
        signature,
        sums,
        lock["signing_key_fingerprint"],
    )
    official_sums = parse_sums(sums)
    for filename, digest in (
        (lock["artifact"], lock["sha256"]),
        (lock["manifest"], lock["manifest_sha256"]),
    ):
        if official_sums.get(filename) != digest:
            fail(
                f"authenticated SHA256SUMS does not contain the locked digest for {filename}"
            )

    packages = parse_manifest(manifest)
    for package, expected_version in lock["expected_packages"].items():
        actual_version = packages.get(package)
        if actual_version != expected_version:
            fail(
                f"Ubuntu package baseline mismatch for {package}: "
                f"actual {actual_version!r}, expected {expected_version!r}"
            )
    archive_inspection = inspect_root_archive(xz, archive, lock)

    metadata = None
    base_sha256 = None
    if base.is_symlink() or (base.exists() and not base.is_file()):
        fail(f"base image is not a regular project file: {base}")
    if work.is_symlink() or (work.exists() and not work.is_file()):
        fail(f"work image is not a regular project file: {work}")
    if work.exists() and not base.exists():
        fail(f"work image exists without its immutable base: {work}")
    if base.exists():
        metadata, base_sha256 = verify_existing_base(base, work, metadata_path, lock)
        if base.stat().st_size != lock["raw_image_size_bytes"]:
            fail(
                f"base image size mismatch: actual {base.stat().st_size}, "
                f"expected {lock['raw_image_size_bytes']}"
            )
    else:
        subprocess.run(
            ["sh", str(ROOT / "scripts/build-image-tools.sh")],
            check=True,
            timeout=COMMAND_TIMEOUT_SECONDS,
        )
        mke2fs = str(ROOT / "build/image-tools/misc/mke2fs")
        tune2fs = str(ROOT / "build/image-tools/misc/tune2fs")
        debugfs = str(ROOT / "build/image-tools/debugfs/debugfs")
        build_base_image(mke2fs, tune2fs, debugfs, archive, base, lock, archive_inspection)
        base_sha256 = sha256(base)
        metadata = {
            "archive_inspection": archive_inspection,
            "base_image": {
                "bytes": base.stat().st_size,
                "format": lock["output_format"],
                "path": str(base.relative_to(ROOT)),
                "sha256": base_sha256,
            },
            "build": lock["build"],
            "image_builder": json.loads(LOCK_PATH.read_text(encoding="utf-8"))["image_builder"],
            "downloads": records,
            "expected_packages": lock["expected_packages"],
            "filesystem": {
                "block_size": 4096,
                "label": lock["filesystem_label"],
                "uuid": lock["filesystem_uuid"],
            },
            "generated_at_utc": datetime.datetime.now(datetime.timezone.utc).isoformat(),
            "release": lock["release"],
            "purpose": "filesystem provisioning only; not runtime acceptance",
            "signature_fingerprint": fingerprint,
            "work_image": {
                "base_sha256": base_sha256,
                "format": lock["output_format"],
                "path": str(work.relative_to(ROOT)),
            },
        }
        write_json_atomic(metadata_path, metadata)

    if not work.exists():
        temporary_work = work.with_name(f".{work.name}.partial.{os.getpid()}")
        try:
            copy_sparse(base, temporary_work)
            temporary_work.chmod(0o644)
            if os.geteuid() == 0:
                os.chown(temporary_work, *sudo_owner())
            os.replace(temporary_work, work)
        finally:
            temporary_work.unlink(missing_ok=True)
    elif work.stat().st_size != lock["raw_image_size_bytes"]:
        fail(
            f"existing writable work image has wrong size: {work}; refusing to replace it"
        )

    print(f"UBUNTU_ROOT_ARCHIVE_OK {archive} {lock['sha256']}")
    print(f"UBUNTU_ROOT_MANIFEST_OK systemd={packages['systemd']} libc6:amd64={packages['libc6:amd64']}")
    print(f"UBUNTU_EXT4_BASE_OK {base} {base_sha256}")
    print(f"UBUNTU_EXT4_WORK_READY {work}")
    print(f"UBUNTU_PROVISION_METADATA {metadata_path}")


if __name__ == "__main__":
    main()
