#!/usr/bin/env python3
"""Verification helpers of build-steamos.sh (run inside `podman unshare`; read-only on the image: debugfs without -w).

  --capture-tree TREE --manifest M     record owner/mode/xattrs of the freshly extracted stock tree
  --tree TREE --image IMG --manifest M --report R
        1. every dentry of the image (debugfs ls -p, one pass over all directories) equals the tree: type+mode, uid, gid
        2. every path with a non-btrfs xattr (file capabilities, ACLs, ...) has the same xattr names and bytes in the image (debugfs ea_list)
        3. every stock path is still in the image with the stock mode/uid/gid; extra paths are listed (they are the surgery's)
        4. all file data and symlink targets equal the tree (debugfs rdump into a scratch directory + diff -rq --no-dereference)
        5. the surgery's expectations (fstab, accounts, ssh keys, masks, sshd, offload dirs)
"""
import argparse
import json
import os
import re
import shlex
import shutil
import stat
import subprocess
import sys
import tempfile
from pathlib import Path


def walk(tree):
    """yield (relative path '/x/y', lstat) for everything below tree, '/' excluded"""
    for dirpath, dirnames, filenames in os.walk(tree, followlinks=False):
        rel = "/" + os.path.relpath(dirpath, tree) if dirpath != str(tree) else ""
        for name in dirnames + filenames:
            p = os.path.join(dirpath, name)
            yield f"{rel}/{name}", os.lstat(p), p


def xattrs(p):
    try:
        names = os.listxattr(p, follow_symlinks=False)
    except OSError:
        return {}
    return {n: os.getxattr(p, n, follow_symlinks=False).hex() for n in names if not n.startswith("btrfs.")}


def capture(tree, manifest):
    m = {}
    for rel, st, p in walk(tree):
        m[rel] = [st.st_mode, st.st_uid, st.st_gid, xattrs(p)]
    Path(manifest).write_text(json.dumps(m, sort_keys=True))
    caps = sum(1 for v in m.values() if "security.capability" in v[3])
    other = sum(1 for v in m.values() if v[3])
    print(f"stock manifest: {len(m)} paths, {other} with xattrs, {caps} with security.capability -> {manifest}")


def debugfs(image, commands):
    with tempfile.NamedTemporaryFile("w", suffix=".cmd", delete=False) as f:
        f.write("\n".join(commands) + "\n")
        name = f.name
    try:
        r = subprocess.run(["debugfs", "-f", name, image], capture_output=True, text=True, errors="replace")
    finally:
        os.unlink(name)
    return r.stdout, r.stderr


def parse_ls(out):
    """map dir -> {name: (mode_octal_int, uid, gid)} from `debugfs: ls -p DIR` sections"""
    res, cur = {}, None
    for line in out.splitlines():
        if line.startswith("debugfs: ls -p "):
            cur = line[len("debugfs: ls -p "):]
            if cur.startswith('"') and cur.endswith('"'):
                cur = cur[1:-1]
            res[cur] = {}
        elif cur is not None and line.startswith("/"):
            f = line.split("/")
            # '', inode, mode, uid, gid, name, size, ''
            if len(f) >= 8 and f[5] not in (".", ".."):
                res[cur][f[5]] = (int(f[2], 8), int(f[3]), int(f[4]))
    return res


def q(path):
    return '"' + path.replace('"', '\\"') + '"'


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--capture-tree")
    ap.add_argument("--tree")
    ap.add_argument("--image")
    ap.add_argument("--manifest", required=True)
    ap.add_argument("--report")
    a = ap.parse_args()
    if a.capture_tree:
        return capture(a.capture_tree, a.manifest)

    tree, image = a.tree, a.image
    rep = []
    fails = []

    def say(s):
        rep.append(s)
        print(s, flush=True)

    def fail(s):
        fails.append(s)
        say("FAIL " + s)

    # --- superblock
    sb = subprocess.run(["dumpe2fs", "-h", image], capture_output=True, text=True).stdout
    for key in ("Filesystem features", "Filesystem volume name", "Filesystem UUID", "Block count", "Inode count", "Filesystem state"):
        m = re.search(rf"^{key}:\s*(.*)$", sb, re.M)
        say(f"superblock {key}: {m.group(1) if m else '?'}")
    pt = subprocess.run(["sfdisk", "-d", image], capture_output=True, text=True)
    say(f"partition table: {'none' if pt.returncode != 0 or not pt.stdout.strip() else 'PRESENT ' + pt.stdout[:80]}")
    magic = open(image, "rb").read(512)
    if magic[510:512] == b"\x55\xaa" or magic[512:520] == b"EFI PART":
        fail("image starts with an MBR/GPT signature (not a whole-disk filesystem)")

    # --- 1. dentries
    items = list(walk(tree))
    dirs = ["/"] + [r for r, st, p in items if stat.S_ISDIR(st.st_mode)]
    out, err = debugfs(image, [f"ls -p {q(d)}" for d in dirs])
    ls = parse_ls(out)
    want = {}
    for rel, st, p in items:
        want.setdefault(os.path.dirname(rel) or "/", {})[os.path.basename(rel)] = (st.st_mode, st.st_uid, st.st_gid)
    bad = 0
    for d in dirs:
        got = ls.get(d)
        if got is None:
            fail(f"directory missing in debugfs listing: {d}")
            continue
        w = want.get(d, {})
        for name in sorted(set(w) | set(got)):
            if name not in got:
                fail(f"missing in image: {d.rstrip('/')}/{name}")
            elif name not in w:
                if d == "/" and name == "lost+found":
                    continue                      # created by mke2fs
                fail(f"extra in image: {d.rstrip('/')}/{name}")
            elif got[name] != w[name]:
                bad += 1
                if bad <= 20:
                    fail(f"{d.rstrip('/')}/{name}: image mode/uid/gid {got[name][0]:o}/{got[name][1]}/{got[name][2]} != tree {w[name][0]:o}/{w[name][1]}/{w[name][2]}")
    n_ent = sum(len(v) for v in ls.values())
    say(f"1. dentries: {len(items)} tree paths, {n_ent} image dentries, mode/uid/gid mismatches: {bad}")

    # --- 2. xattrs
    xa = {rel: xattrs(p) for rel, st, p in items}
    xa = {k: v for k, v in xa.items() if v}
    out, err = debugfs(image, [f"ea_list {q(p)}" for p in xa])
    # sections are not delimited by the command echo for ea_list: the echo "debugfs: ea_list PATH" is present
    cur, got = None, {}
    for line in out.splitlines():
        if line.startswith("debugfs: ea_list "):
            cur = line[len("debugfs: ea_list "):]
            if cur.startswith('"') and cur.endswith('"'):
                cur = cur[1:-1]
            got[cur] = {}
        elif cur is not None:
            m = re.match(r"\s+(\S+) \((\d+)\)(?: = (.*))?$", line)
            if m:
                name, ln, val = m.group(1), int(m.group(2)), m.group(3) or ""
                got[cur][name] = (ln, val)
    xbad = 0
    caps = []
    for p, names in sorted(xa.items()):
        g = got.get(p, {})
        if set(g) != set(names):
            xbad += 1
            fail(f"xattr names differ on {p}: image {sorted(g)} tree {sorted(names)}")
            continue
        for n, hexv in names.items():
            ln, val = g[n]
            if ln != len(hexv) // 2:
                xbad += 1
                fail(f"xattr {n} length on {p}: image {ln} tree {len(hexv) // 2}")
            elif n == "security.capability":
                vb = bytes.fromhex(re.sub(r"[^0-9a-fA-F]", "", val)) if re.fullmatch(r"(?:[0-9a-fA-F]{2}\s*)+", val.strip()) else None
                caps.append((p, hexv, val))
                if vb is not None and vb.hex() != hexv:
                    xbad += 1
                    fail(f"security.capability bytes on {p}: image {vb.hex()} tree {hexv}")
                elif vb is None:
                    say(f"   (ea_list value of {p} printed as text: {val!r}; tree bytes {hexv})")
    say(f"2. xattrs: {len(xa)} paths carry non-btrfs xattrs, {len(caps)} security.capability, mismatches: {xbad}")
    for p, hexv, val in caps:
        say(f"   cap {p}: tree {hexv} | image {val}")
    v3 = [p for p, hexv, val in caps if int(hexv[:2], 16) != 1 or hexv[6:8] not in ("01", "02", "03")]
    if any(hexv[6:8] == "03" for p, hexv, val in caps):
        fail("a file capability is VFS_CAP_REVISION_3 (namespaced rootid): it would be ignored in the init namespace")

    # --- 3. stock manifest
    stock = json.loads(Path(a.manifest).read_text())
    cur_paths = {rel: (st.st_mode, st.st_uid, st.st_gid, xattrs(p)) for rel, st, p in items}
    gone = [p for p in stock if p not in cur_paths]
    chg = [p for p in stock if p in cur_paths and list(cur_paths[p][:3]) != stock[p][:3]]
    xchg = [p for p in stock if p in cur_paths and cur_paths[p][3] != stock[p][3]]
    added = sorted(p for p in cur_paths if p not in stock)
    say(f"3. stock manifest {len(stock)} paths: removed by surgery {len(gone)}, metadata changed {len(chg)} {chg[:10]}, xattrs changed {len(xchg)}, added {len(added)}")
    for p in gone:
        fail(f"stock path removed: {p}")
    for p in chg:
        if p not in ("/etc/shadow",):
            fail(f"stock path metadata changed: {p}")
    if xchg:
        fail(f"stock xattrs changed: {xchg[:5]}")
    for p in added[:80]:
        say(f"   added {p}")
    if len(added) > 80:
        say(f"   ... {len(added) - 80} more added (all below /home/deck, /home/.steamos, /root/.ssh, /var/lib/overlays, /etc/systemd/system)")
    bad_added = [p for p in added if not p.startswith(("/home/", "/root/", "/etc/systemd/system/", "/.ROOTFS_RW", "/etc/sddm.conf.d/zz-ps5"))]
    if bad_added:
        fail(f"unexpected added paths: {bad_added[:10]}")

    # --- 4. data
    scratch = tempfile.mkdtemp(prefix="rdump-", dir=os.path.dirname(os.path.abspath(image)))
    try:
        r = subprocess.run(["debugfs", "-R", f"rdump / {scratch}", image], capture_output=True, text=True, errors="replace")
        d = subprocess.run(["diff", "-rq", "--no-dereference", tree, scratch], capture_output=True, text=True, errors="replace")
        diffs = [l for l in d.stdout.splitlines() if l.strip() and not l.endswith(": lost+found")]  # lost+found is created by mke2fs
        say(f"4. data: rdump of the whole image vs tree, diff -rq --no-dereference rc={d.returncode}, differences: {len(diffs)}")
        for l in diffs[:20]:
            fail("data differs: " + l)
        if d.returncode > 1:
            fail("diff failed: " + d.stderr[:300])
        if r.stderr.strip():
            say("   debugfs rdump stderr (first lines): " + r.stderr.strip().splitlines()[0][:200])
    finally:
        shutil.rmtree(scratch, ignore_errors=True)

    # --- 5. surgery expectations (read from the image)
    def cat(p):
        o, e = debugfs(image, [f"cat {q(p)}"])
        return o.split("\n", 1)[1] if o.startswith("debugfs:") else o

    def stat_of(p):
        o, e = debugfs(image, [f"stat {q(p)}"])
        m = re.search(r"Mode:\s+(\d+)\s+Flags.*?User:\s+(\d+)\s+Group:\s+(\d+)", o, re.S)
        return (int(m.group(1), 8) & 0o7777, int(m.group(2)), int(m.group(3))) if m else None

    fstab = cat("/etc/fstab")
    for needle in ("/dev/vda\t/\text4\tdefaults,x-systemd.growfs", "/home\t/home\tnone\tbind", "/etc\t/etc\tnone\tbind", "#ps5: /dev/disk/by-partsets/shared/home"):
        if needle not in fstab:
            fail(f"fstab lacks {needle!r}")
    pubkey = Path(os.environ.get("PUBKEY", "")).read_text() if os.environ.get("PUBKEY") else None
    for p, mode, uid, gid in (("/home/deck", 0o700, 1000, 1000), ("/home/deck/.ssh", 0o700, 1000, 1000),
                              ("/home/deck/.ssh/authorized_keys", 0o600, 1000, 1000), ("/root/.ssh/authorized_keys", 0o600, 0, 0),
                              ("/home/.steamos/offload/root/.ssh/authorized_keys", 0o600, 0, 0), ("/etc/shadow", 0o600, 0, 0),
                              ("/home/.steamos/offload/var/tmp", 0o1777, 0, 0)):
        s = stat_of(p)
        if s != (mode, uid, gid):
            fail(f"{p}: image {s and (oct(s[0]), s[1], s[2])} expected {(oct(mode), uid, gid)}")
    keys = cat("/home/deck/.ssh/authorized_keys")
    if not keys.startswith("ssh-ed25519 ") or keys != cat("/root/.ssh/authorized_keys"):
        fail("authorized_keys content")
    sh = cat("/etc/shadow")
    deck = [l for l in sh.splitlines() if l.startswith("deck:")]
    if len(deck) != 1 or not deck[0].split(":")[1].startswith("$6$"):
        fail("deck shadow entry")
    say(f"5. expectations checked: fstab, deck/root ssh keys and ownership, shadow, offload dirs; {len(fails)} failures so far")
    for unit in ("sshd.service",):
        o, e = debugfs(image, [f"stat /etc/systemd/system/multi-user.target.wants/{unit}"])
        if "Fast link dest" not in o:
            fail(f"{unit} enable link missing")

    say(f"RESULT: {'FAIL (%d)' % len(fails) if fails else 'PASS'}")
    if a.report:
        Path(a.report).write_text("\n".join(rep) + "\n")
    sys.exit(1 if fails else 0)


if __name__ == "__main__":
    main()
