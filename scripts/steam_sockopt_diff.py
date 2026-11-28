#!/usr/bin/env python3
"""Diff two outputs of fixtures/steam_sockopt_matrix.c (native reference vs guest): `steam_sockopt_diff.py NATIVE.txt GUEST.txt`.  Prints every case whose result differs; `env.` cases
(global IPv6 routing, the device list) are listed apart because they depend on the machine's configuration.  Exit 1 if a non-env case differs."""
import sys


def load(path):
    rows = {}
    for line in open(path):
        parts = line.rstrip('\n').split('|', 2)
        if len(parts) == 3 and parts[0] == 'M':
            rows[parts[1]] = parts[2]
    return rows


def main():
    native, guest = load(sys.argv[1]), load(sys.argv[2])
    diff, env = [], []
    for name in sorted(set(native) | set(guest)):
        a, b = native.get(name, '<missing>'), guest.get(name, '<missing>')
        if a != b:
            (env if name.startswith('env.') or '.env.' in name else diff).append((name, a, b))
    for title, rows in (('DIFFERENT', diff), ('ENVIRONMENT-DEPENDENT', env)):
        print('== %s: %d' % (title, len(rows)))
        for name, a, b in rows:
            print('%-48s native: %-40s guest: %s' % (name, a, b))
    print('== %d cases native, %d guest' % (len(native), len(guest)))
    return 1 if diff else 0


if __name__ == '__main__':
    sys.exit(main())
