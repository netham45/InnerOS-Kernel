#!/usr/bin/env python3
"""Writes synthetic_exec_fork.txt: the projection sequence the QUARTET kernel is expected to emit for a static x86-64 ELF (exec, first faults in text/data/bss/stack/vDSO,
a fork, copy-on-write in both directions, munmap of one page, exit), written down from the kernel/mm/lkl_quartet.c + mm_fault.inc logic.  It is the self-test of the replay machinery and the
reference the real traces (linux_*.txt, captured from the FreeBSD-VM shim blob) are compared against by eye.  Line format: core/mm/mm_proj.c ("mmt")."""
import sys

MAP, UNMAP, PROT = 1, 2, 3
R, W, X = 1, 2, 4
out = []

def A(mm, pid): out.append(f"mmt A {mm:x} {pid:x} {pid:x}")
def Rel(mm): out.append(f"mmt R {mm:x}")
def O(mm, kind, addr, ln, poff, prot, res, rc=0): out.append(f"mmt O {mm:x} {kind:x} {addr:x} {ln:x} {poff:x} {prot:x} {res:x} {rc}")
def nib(*a): return a[0] | (a[1] << 4) | (a[2] << 8) | (a[3] << 12)
def fr(i): return i * 4096

# page-cache owner groups of the (shared) file: file page index p lives at frame FILE0 + p (colour = p & 3 = VA slot for a 16 KiB-congruent mapping)
FILE0 = 0x2000
ANON = [0x4000 + 4 * i for i in range(64)]      # anonymous quartet owners, handed out in order
anon_next = [0]
def anon():
    v = ANON[anon_next[0]]; anon_next[0] += 1; return v

# ---------------------------------------------------------------- process 1: exec of a static ELF
P = 5
A(P, 1)
# text 0x400000 .. 0x408000 read-execute, file pages 0..7 (colour == slot): one MAP per first fault, cumulative nibbles inside a granule
text_present = {}
for pg in range(8):
    g = 0x400000 + (pg // 4) * 0x4000
    text_present.setdefault(g, [0, 0, 0, 0])[pg % 4] = R | X
    O(P, MAP, g, 0x4000, fr(FILE0 + (pg // 4) * 4), R | X, nib(*text_present[g]))
# a second touch of an already present page: no operation. rodata/data segment 0x4c5000 (VA slot 1) maps file page 0xc3 (colour 3): colour mismatch -> rehome copies into an anonymous quartet
o = anon()
O(P, MAP, 0x4c4000, 0x4000, fr(o), R, nib(0, R, 0, 0))                      # read fault: private file page copied to an anon owner (rehome), read-only
O(P, MAP, 0x4c4000, 0x4000, fr(o), R | W, nib(0, R | W, 0, 0))              # write fault on it: the anonymous page is exclusive, made writable in place
# a read of a second data page of the same granule (file page 0xc4, colour 0 != slot 2): rehome again into the SAME group: present slots 1,2 copied to a new owner
o2 = anon()
O(P, MAP, 0x4c4000, 0x4000, fr(o2), R | W, nib(0, R | W, R, 0))
# bss / heap: anonymous zero-fill write fault: the whole granule is populated from one owner (do_anonymous_page hook)
o = anon()
O(P, MAP, 0x4c8000, 0x4000, fr(o), R | W, nib(R | W, R | W, R | W, R | W))
# brk grows by one page into the next granule: first touch populates that granule completely
o = anon()
O(P, MAP, 0x4cc000, 0x4000, fr(o), R | W, nib(R | W, R | W, R | W, R | W))
# stack: the top granule 0x7fffffffc000..0x800000000000 holds 3 real pages (the 4th slot is above TASK_SIZE and is never present)
o = anon()
O(P, MAP, 0x7fffffffc000, 0x4000, fr(o), R | W, nib(R | W, R | W, R | W, 0))
o = anon()
O(P, MAP, 0x7fffffff8000, 0x4000, fr(o), R | W, nib(R | W, R | W, R | W, R | W))
# vvar (read only, kernel owned, 16 KiB aligned) and vDSO text (read-execute)
O(P, MAP, 0x7ffff7ff8000, 0x4000, fr(0x1000), R, nib(R, R, R, R))
O(P, MAP, 0x7ffff7ffc000, 0x4000, fr(0x1004), R | X, nib(R | X, R | X, R | X, R | X))
# a refused attempt (host memory shortage) leaves no trace in the Linux-visible state; Linux retries
O(P, MAP, 0x4d0000, 0x4000, fr(ANON[40]), R | W, nib(R | W, R | W, R | W, R | W), -11)
o = anon()
O(P, MAP, 0x4d0000, 0x4000, fr(o), R | W, nib(R | W, R | W, R | W, R | W))
# munmap of the single page 0x4d1000: the slot becomes a hole, the granule stays
O(P, UNMAP, 0x4d1000, 0x1000, 0, 0, 0)
# munmap of a whole granule
O(P, UNMAP, 0x4cc000, 0x4000, 0, 0, 0)

# ---------------------------------------------------------------- fork: process 2
C = 6
for base in (0x4c4000, 0x4c8000):                                   # copy_page_range write-protects the parent's private writable pages (the revoke is a PROTECT: access &= R|X)
    O(P, PROT, base, 0x4000, 0, R | X, 0)
O(P, PROT, 0x4d0000, 0x4000, 0, R | X, 0)
O(P, PROT, 0x7fffffff8000, 0x8000, 0, R | X, 0)
A(C, 2)
# child: first instruction fetch + stack access: file text shares the cache owners, anonymous pages (still shared with the parent) are re-faulted read-only from the same owners
O(C, MAP, 0x400000, 0x4000, fr(FILE0), R | X, nib(R | X, 0, 0, 0))
o = ANON[2]
O(C, MAP, 0x4c8000, 0x4000, fr(o), R, nib(R, R, R, R))
# child writes a stack page: copy-on-write -> a new anonymous page that does not share the quartet owner -> rehome: the present slots move to a new owner together
o = anon()
O(C, MAP, 0x7fffffffc000, 0x4000, fr(o), R | W, nib(R | W, 0, 0, 0))
# parent writes bss after the fork: its page was write-protected and is shared with the child: copy-on-write in the parent (new owner for the slots it has present)
o = anon()
O(P, MAP, 0x4c8000, 0x4000, fr(o), R | W, nib(R | W, R, R, R))
Rel(C)                                                              # the child exits
O(P, UNMAP, 0x7fffffff8000, 0x8000, 0, 0, 0)
Rel(P)

open(sys.argv[1] if len(sys.argv) > 1 else "synthetic_exec_fork.txt", "w").write("\n".join(out) + "\n")
print(len(out), "lines")
