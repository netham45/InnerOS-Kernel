#!/usr/bin/env python3
"""reach.py ROOTS_REGEX obj.o [obj.o ...]: functions reachable from the roots through direct calls and
address-taken references; print every reference to a symbol not defined in the given objects, with a call chain."""
import re, subprocess, sys, collections
roots_re = re.compile(sys.argv[1]); objs = sys.argv[2:]
defs = {}      # name -> (obj, [refs])
for o in objs:
    out = subprocess.check_output(['llvm-objdump','-dr','--no-show-raw-insn',o], text=True)
    cur = None
    for line in out.splitlines():
        m = re.match(r'^[0-9a-f]+ <([^>]+)>:$', line)
        if m:
            cur = m.group(1); defs.setdefault(cur, (o, set())); continue
        m = re.match(r'^\s+[0-9a-f]+:\s+R_X86_64_\w+\s+(\S+?)(?:[+-]0x[0-9a-f]+)?$', line)
        if m and cur:
            defs[cur][1].add(m.group(1))
        m = re.search(r'\bcall[q]?\s+0x[0-9a-f]+ <([^>]+)>', line)
        if m and cur: defs[cur][1].add(m.group(1))
# section-symbol relocations (.text+0x..) hide local targets: resolve via symbol of the section is not possible here; ignore.
seen = {}; queue = collections.deque()
for n in defs:
    if roots_re.search(n): seen[n] = None; queue.append(n)
ext = collections.defaultdict(list)
while queue:
    n = queue.popleft()
    for r in defs[n][1]:
        r0 = r.split('+')[0]
        if r0 in defs:
            if r0 not in seen: seen[r0] = n; queue.append(r0)
        elif not r0.startswith(('.','__start_','__stop_','_GLOBAL_OFFSET')):
            ext[r0].append(n)
def chain(n):
    c=[]
    while n: c.append(n); n=seen.get(n)
    return ' <- '.join(c[:6])
print('reachable functions:', len(seen))
for r in sorted(ext): print('EXT', r, '  from', chain(ext[r][0]))
