"""Ground truth of the official rootfs from the btrfs metadata itself (btrfs inspect-internal dump-tree -t 5 output).

`btrfs restore -m` chowns after it chmods, and chown clears setuid/setgid, so the extracted tree is not trustworthy for modes.
This module turns the dump into {path: (mode, uid, gid, xattr_names)} for every inode/hardlink, applies the stored modes to the
extracted tree, and then proves that the whole tree equals the metadata.
"""
import os
import re
import stat
import sys


def parse(dump_path):
    inode = {}                  # ino -> [mode, uid, gid]
    refs = {}                   # ino -> [(parent, name)]
    xattr = {}                  # ino -> [names]
    cur = None
    with open(dump_path, "rb") as f:
        for raw in f:
            line = raw.decode("latin-1")
            m = re.match(r"\titem \d+ key \((\d+) (\w+) (\d+)\)", line)
            if m:
                ino, typ, off = int(m.group(1)), m.group(2), int(m.group(3))
                cur = (ino, typ, off)
                continue
            if cur is None:
                continue
            ino, typ, off = cur
            if typ == "INODE_ITEM":
                m = re.match(r"\t\tblock group \d+ mode (\d+) links \d+ uid (\d+) gid (\d+)", line)
                if m:
                    inode[ino] = [int(m.group(1), 8), int(m.group(2)), int(m.group(3))]
            elif typ == "INODE_REF":
                m = re.match(r"\t\tindex \d+ namelen (\d+) name: (.*)$", line.rstrip("\n"))
                if m:
                    refs.setdefault(ino, []).append((off, m.group(2).encode("latin-1").decode("utf-8", "surrogateescape")))
            elif typ == "INODE_EXTREF":
                m = re.match(r"\t\tindex \d+ parent (\d+) namelen \d+ name: (.*)$", line.rstrip("\n"))
                if m:
                    refs.setdefault(ino, []).append((int(m.group(1)), m.group(2).encode("latin-1").decode("utf-8", "surrogateescape")))
            elif typ == "XATTR_ITEM":
                m = re.match(r"\t\tname: (.*)$", line.rstrip("\n"))
                if m:
                    xattr.setdefault(ino, []).append(m.group(1))
    return inode, refs, xattr


def paths(inode, refs, xattr):
    """{path: (mode, uid, gid, sorted xattr names)}; every hardlink name is its own path"""
    root = 256
    memo = {root: ["/"]}

    def of(i, depth=0):
        if i in memo:
            return memo[i]
        if depth > 200:
            raise RuntimeError(f"path loop at inode {i}")
        out = []
        for parent, name in refs.get(i, []):
            for pp in of(parent, depth + 1):
                out.append(pp.rstrip("/") + "/" + name)
        memo[i] = out
        return out

    res = {}
    for i, (mode, uid, gid) in inode.items():
        if i == root:
            continue
        for p in of(i):
            res[p] = (mode, uid, gid, sorted(n for n in xattr.get(i, []) if not n.startswith("btrfs.")))
    return res


def fix_and_check(tree, dump_path, fix=True):
    inode, refs, xattr = parse(dump_path)
    truth = paths(inode, refs, xattr)
    fixed = []
    bad = []
    for p, (mode, uid, gid, xn) in truth.items():
        full = tree + p
        try:
            st = os.lstat(full)
        except FileNotFoundError:
            bad.append(f"missing in tree: {p}")
            continue
        if stat.S_ISLNK(mode):
            if (st.st_uid, st.st_gid) != (uid, gid):
                bad.append(f"{p}: owner {st.st_uid}:{st.st_gid} != btrfs {uid}:{gid}")
            continue
        if stat.S_IMODE(st.st_mode) != stat.S_IMODE(mode):
            if fix:
                os.chmod(full, stat.S_IMODE(mode))
                fixed.append((p, stat.S_IMODE(st.st_mode), stat.S_IMODE(mode)))
                st = os.lstat(full)
        if st.st_mode != mode or (st.st_uid, st.st_gid) != (uid, gid):
            bad.append(f"{p}: tree {st.st_mode:o} {st.st_uid}:{st.st_gid} != btrfs {mode:o} {uid}:{gid}")
        have = sorted(n for n in os.listxattr(full, follow_symlinks=False) if not n.startswith("btrfs."))
        if have != xn:
            bad.append(f"{p}: xattr names tree {have} != btrfs {xn}")
    extra = []
    for dirpath, dirs, files in os.walk(tree):
        for n in dirs + files:
            rel = "/" + os.path.relpath(os.path.join(dirpath, n), tree)
            if rel not in truth:
                extra.append(rel)
    return truth, fixed, bad, extra


if __name__ == "__main__":
    tree, dump = sys.argv[1:3]
    truth, fixed, bad, extra = fix_and_check(tree, dump)
    suid = [f for f in fixed if f[2] & 0o7000]
    print(f"btrfs metadata: {len(truth)} paths; modes re-applied to {len(fixed)} files ({len(suid)} with setuid/setgid/sticky bits: "
          + ", ".join(p for p, a, b in suid[:40]) + ")")
    print(f"after fix: {len(bad)} mismatches, {len(extra)} paths in tree not in btrfs")
    for l in bad[:20] + extra[:20]:
        print("  ", l)
    sys.exit(1 if bad or extra else 0)
