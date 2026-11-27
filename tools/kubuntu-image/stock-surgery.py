#!/usr/bin/env python3
"""Remove the builder-only ubuntu login from an extracted stock root tree."""

import shutil
import sys
from pathlib import Path


def drop_user(text: str) -> str:
    return "".join(line for line in text.splitlines(keepends=True) if not line.startswith("ubuntu:"))


def drop_group_member(text: str) -> str:
    output = []
    for line in text.splitlines(keepends=True):
        if line.startswith("ubuntu:"):
            continue
        fields = line.rstrip("\n").split(":")
        if len(fields) >= 4:
            fields[-1] = ",".join(member for member in fields[-1].split(",") if member != "ubuntu")
            line = ":".join(fields) + "\n"
        output.append(line)
    return "".join(output)


def update(tree: Path, relative: str, transform) -> None:
    path = tree / relative
    if path.exists():
        original = path.read_text()
        changed = transform(original)
        if changed != original:
            path.write_text(changed)


def main(tree: Path) -> None:
    if not (tree / "etc/passwd").is_file():
        raise SystemExit(f"Not an extracted root tree: {tree}")
    for relative in (
        "etc/passwd", "etc/shadow", "etc/passwd-", "etc/shadow-",
        "etc/subuid", "etc/subgid", "etc/subuid-", "etc/subgid-",
    ):
        update(tree, relative, drop_user)
    for relative in ("etc/group", "etc/gshadow", "etc/group-", "etc/gshadow-"):
        update(tree, relative, drop_group_member)

    home = tree / "home/ubuntu"
    if home.exists():
        shutil.rmtree(home)
    for relative in ("var/mail/ubuntu", "etc/sddm.conf.d/ps5-autologin.conf"):
        (tree / relative).unlink(missing_ok=True)
    try:
        (tree / "etc/sddm.conf.d").rmdir()
    except OSError:
        pass

    # The builder's account and SDDM autologin are gone; cloud-init creates
    # the normal first-boot user from this NoCloud seed instead.
    (tree / "var/lib/cloud/seed/nocloud/user-data").write_text(
        "#cloud-config\nhostname: ps5-lkl\nusers:\n  - default\n"
        "ssh_pwauth: false\nchpasswd:\n  expire: false\n  users:\n"
        "    - name: ubuntu\n      password: lkl-g-k1\n      type: text\n"
    )


if __name__ == "__main__":
    if len(sys.argv) != 2:
        raise SystemExit("usage: stock-surgery.py TREE")
    main(Path(sys.argv[1]))
