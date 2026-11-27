#!/usr/bin/env python3
"""Compare two ELFs section by section: allocated vs debug/non-allocated."""
import sys,struct,json
def secs(p):
    b=open(p,'rb').read()
    shoff,=struct.unpack_from('<Q',b,0x28); shentsize,shnum,shstrndx=struct.unpack_from('<HHH',b,0x3a)
    S=[struct.unpack_from('<IIQQQQIIQQ',b,shoff+i*shentsize) for i in range(shnum)]
    st=S[shstrndx]; names=b[st[4]:st[4]+st[5]]
    out={}
    for s in S:
        n=names[s[0]:names.index(b'\0',s[0])].decode()
        out[n]=(s[2],s[3],s[5],b[s[4]:s[4]+s[5]] if s[1]!=8 else None)
    return out
a,b=secs(sys.argv[1]),secs(sys.argv[2])
alloc=[n for n in a if a[n][0]&2]
r={'alloc_sections':len(alloc),
   'alloc_differing':[n for n in alloc if a[n]!=b.get(n)],
   'nonalloc_differing':[n for n in a if not a[n][0]&2 and a[n]!=b.get(n)],
   'section_sets_equal':sorted(a)==sorted(b)}
print(json.dumps(r))
