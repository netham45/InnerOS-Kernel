#!/usr/bin/env python3
"""Evidence check for docs/ps5_ad/e27.md: re-derives, from the raw 10.60 kernel image (kernel_1060.bin, read only), every disassembly-proven claim about how a
user exception reaches sv_trap / sv_sendsig, and compares the core's FreeBSD->x86 translation tables (core/vec/vec_regs.c) with the kernel's own.

  python3 tests/ps5_e27_image_check.py [path/to/kernel_1060.bin]     (default $PS5_KERNEL_IMAGE or ~/ps5_kernel/kernel_1060.bin)

Exit 0 when every check holds; SKIP (exit 0, says so) when the image or capstone is missing.  Offsets are raw image offsets (text-relative).
"""
import os
from pathlib import Path
import re
import struct
import sys

ROOT = Path(__file__).resolve().parents[1]
IMG = Path(sys.argv[1] if len(sys.argv) > 1 else os.environ.get('PS5_KERNEL_IMAGE', str(Path.home() / 'ps5_kernel/kernel_1060.bin')))
try:
    import capstone
except ImportError:
    print('SKIP: capstone missing')
    sys.exit(0)
if not IMG.exists():
    print(f'SKIP: {IMG} missing')
    sys.exit(0)

data = IMG.read_bytes()
md = capstone.Cs(capstone.CS_ARCH_X86, capstone.CS_MODE_64)
checks = failures = 0


def check(cond, what):
    global checks, failures
    checks += 1
    if not cond:
        failures += 1
        print('FAIL:', what, '| missing:', has.missing)


def dis(start, end):
    """every instruction that STARTS in [start, end) (the last one may run past end)"""
    return [(i.address, i.mnemonic, i.op_str) for i in md.disasm(data[start:end + 15], start) if i.address < end]


def norm(text):
    """capstone prints small immediates in decimal, large ones in hex: compare integer values"""
    return re.sub(r'\b(0x[0-9a-f]+|\d+)\b', lambda m: str(int(m.group(0), 0)), text)


def text(start, end):
    return '\n'.join(f'{a:#x}: {m} {o}' for a, m, o in dis(start, end))


def has(start, end, *lines):
    """every line (substring of 'mnemonic op_str') appears in order inside [start, end)"""
    body = [norm(f'{m} {o}') for _, m, o in dis(start, end)]
    pos = 0
    for want in lines:
        want = norm(want)
        while pos < len(body) and want not in body[pos]:
            pos += 1
        if pos == len(body):
            has.missing = want
            return False
        pos += 1
    return True


has.missing = None


def rel_target(addr, disp):
    return addr + disp


# ---- 1. user jump table of trap(): trapno-1 indexes 36 int32 entries at 0x150761c (0x42bd18-0x42bd38) ----
check(has(0x42bd18, 0x42bd3a, 'lea eax, [r15 - 1]', 'cmp eax, 0x23', 'ja 0x42bfdc', 'lea rcx, [rip + 0x10db8f0]', 'mov edi, 4', 'jmp rax'), 'trap(): user switch prologue (0x42bd18-0x42bd38)')
table = {i + 1: 0x150761c + struct.unpack_from('<i', data, 0x150761c + 4 * i)[0] for i in range(36)}
expect_target = {1: 0x42c083, 3: 0x42bd3a, 6: 0x42c0c2, 9: 0x42bfbc, 10: 0x42bd3a, 12: 0x42bff7, 14: 0x42c099, 18: 0x42c0fc, 20: 0x42c0e4, 21: 0x42bf8b,
                 22: 0x42be8b, 24: 0x42bfa6, 26: 0x42befe, 27: 0x42befe, 29: 0x42c0b4, 32: 0x42c114, 34: 0x42bedb, 35: 0x42bedb, 36: 0x42bfc9}
for t, a in expect_target.items():
    check(table[t] == a, f'user jump table trapno {t} -> {a:#x} (found {table[t]:#x})')
for t in (2, 4, 5, 7, 8, 11, 13, 15, 16, 17, 19, 23, 25, 28, 30, 31, 33):
    check(table[t] == 0x42bfdc, f'user jump table trapno {t} falls to the generic SIGBUS block')

# ---- 2. the per-trap (signal, code) blocks, all ending in `jmp 0x42c137` (ksiginfo build) ----
def block(addr):
    """(edi signal if set in the block, code stored to [rbp-0x154], address register store) of the straight-line block at addr"""
    sig = code = None
    for a, m, o in dis(addr, addr + 0x60):
        if m == 'mov' and o.startswith('edi, '):
            sig = int(o.split(', ')[1], 0)
        if m == 'mov' and o.startswith('dword ptr [rbp - 0x154], ') and code is None:
            try:
                code = int(o.split(', ')[1], 0)
            except ValueError:
                code = o.split(', ')[1]
        if m == 'jmp' and o == '0x42c137':
            break
    return sig, code


check(block(0x42bfdc) == (0xa, 3), 'generic/#GP block: SIGBUS BUS_OBJERR(3)')
check(block(0x42c099) == (0xa, 1), '#AC (trapno 14): SIGBUS BUS_ADRALN(1)')
check(block(0x42befe) == (0xa, 2), '#NP/#SS (26/27): SIGBUS BUS_ADRERR(2)')
check(block(0x42c0fc) == (8, 2), '#DE (18): SIGFPE FPE_INTDIV(2)')
check(block(0x42c0e4) == (8, 1), '#OF (20): SIGFPE FPE_INTOVF(1)')
check(block(0x42bf8b) == (8, 8), '#BR (21): SIGFPE FPE_FLTSUB(8)')
check(block(0x42bfa6) == (None, 7), 'T_FPOPFLT (24): code ILL_COPROC(7), signal = the default `mov edi,4` (SIGILL)')
check(block(0x42c083)[1] == 5, '#UD (1): code ILL_PRVOPC(5), signal = the default `mov edi,4` of 0x42bd2c (SIGILL)')
check(has(0x42bd3a, 0x42be34, 'cmp r15d, 0xa'), '#BP/#DB share a block that tests trapno 10')
check(has(0x42be14, 0x42be34, 'cmp r15d, 0xa', 'mov edi, 5', 'sete al', 'and byte ptr [r14 + 0xf9], 0xfe', 'inc eax', 'mov dword ptr [rbp - 0x154], eax'),
      '#BP/#DB tail: SIGTRAP, code 1 (BPT) / 2 (TRCTRAP), TF cleared in the saved rflags (0x42be14-0x42be2c)')
check(has(0x42c0b4, 0x42c0d8, 'mov qword ptr [rbp - 0x160], r13', 'call 0x74cbb0', 'cmp eax, -1', 'mov dword ptr [rbp - 0x154], eax'), '#XF: code from 0x74cbb0, -1 = handled')
check(has(0x42c0c2, 0x42c0e0, 'mov qword ptr [rbp - 0x160], r13', 'call 0x74cb10', 'cmp eax, -1', 'mov dword ptr [rbp - 0x154], eax', 'mov edi, 8'), '#MF: code from 0x74cb10, SIGFPE')
x87 = data[0x171b590:0x171b590 + 128]
check(x87[0] == 0 and all(3 <= v <= 8 for v in x87[1:]), 'x87/SSE code table 0x171b590: entry 0 = 0, every other entry FPE_FLT* (3..8)')

# ---- 3. which traps call sv_trap / sv_transtrap ----
check(has(0x42bff7, 0x42c038, 'mov rax, qword ptr [rbp - 0x170]', 'mov rax, qword ptr [rax + 0xa00]', 'mov r13, qword ptr [rax + 0xf0]', 'test r13, r13', 'lea rax, [rip - 0x16fa98]',
          'cmp rcx, 0x685', 'mov rdi, rbx', 'call r13', 'test eax, eax', 'je 0x42c347'), 'sv_trap (+0xf0): only #PF, call r13(td), 0 = handled -> trap() returns without userret')
check(0x42c018 - 0x16fa98 == 0x2bc580, 'sv_trap CFI table base 0x2bc580 (0x686 entries)')
check(has(0x42c137, 0x42c16f, 'mov rax, qword ptr [rax + 0xa00]', 'mov r13, qword ptr [rax + 0x20]', 'cmp rcx, 4', 'mov esi, r15d', 'call r13'), 'sv_transtrap (+0x20): NULL skips; CFI 5 entries')
check(has(0x42bda4, 0x42be0e, 'call 0xb033b0', 'cmp r15d, 3', 'mov r13, qword ptr [rip + 0x35e21d9]', 'call r13'), '#BP: global hook 0x3a0dfb8 (not per process)')
check(0x42bddf + 0x35e21d9 == 0x3a0dfb8 and data[0x3a0dfb8:0x3a0dfb8 + 8] == bytes(8), 'dtrace-style hook word 0x3a0dfb8 is zero in the image')
# the only direct sysentvec loads in trap(): +0xf0 (#PF), +0x20 (all signals)
offs = sorted({o for a, m, o in dis(0x42bbc0, 0x42c600) if m == 'mov' and re.search(r'\[rax \+ 0xa00\]', o) is None and re.match(r'r13, qword ptr \[rax \+ 0x[0-9a-f]+\]', o)})
check(offs == ['r13, qword ptr [rax + 0x20]', 'r13, qword ptr [rax + 0xf0]'], f'trap() reads only sysentvec+0x20 and +0xf0 (found {offs})')

# ---- 4. ksiginfo built once at 0x42c177 and handed to trapsignal ----
check(has(0x42c177, 0x42c1b6, 'lea rdi, [rbp - 0xa0]', 'mov esi, 0x70', 'call 0x28e240', 'or byte ptr [rbp - 0x40], 1', 'mov ecx, dword ptr [rbp - 0x154]', 'mov rax, qword ptr [rbp - 0x160]',
          'mov dword ptr [rbp - 0x90], r13d', 'mov dword ptr [rbp - 0x88], ecx', 'mov dword ptr [rbp - 0x68], r15d', 'mov qword ptr [rbp - 0x78], rax'),
      'ksiginfo: 0x70 bytes, signo +0x10, code +0x18, trapno +0x38 (r15d = frame+0x78), addr +0x28, flags +0x60 = KSI_TRAP; si_errno +0x14 never written')
check(has(0x42c32d, 0x42c33c, 'lea rsi, [rbp - 0xa0]', 'mov rdi, rbx', 'call 0x586390') and has(0x42c33c, 0x42c347, 'call 0x511740'), 'trap(): trapsignal(td, &ksi) then userret(td, frame)')
check(has(0x42bbf9, 0x42bc10, 'mov r12, qword ptr [rdi + 0xf0]', 'mov r15d, dword ptr [rdi + 0x78]'), 'trap(): trapno = frame+0x78, cs = frame+0xf0')
check(has(0x42bced, 0x42bcee, 'mov qword ptr [rbx + 0x460], r14'), 'trap(): td_frame (td+0x460) = frame before any hook runs')
check(has(0x511930, 0x51194f, 'mov qword ptr [r14 + 0x460], rdi'), 'ast(): td_frame = frame (postsig/kick path)')

# ---- 5. trapsignal -> sendsig, CFI range, locks ----
check(0x5867c9 - 0x2d7e79 == 0x2ae950 and 0x5857b8 - 0x2d6e68 == 0x2ae950, 'both sendsig sites check against the table at 0x2ae950')
check(has(0x5867b7, 0x5867f1, 'mov rax, qword ptr [rax + 0xa00]', 'mov r8, qword ptr [rax + 0x30]', 'ror rcx, 3', 'cmp rcx, 0x40', 'mov rsi, qword ptr [rbp - 0x78]', 'mov rdx, r12',
          'mov rdi, qword ptr [r13 + r15*8]', 'call r8'), 'trapsignal sendsig call: rdi = handler, rsi = ksi, rdx = &td_sigmask, CFI 0x41 entries')
check(has(0x5857a2, 0x5857db, 'mov rax, qword ptr [r12 + 0xa00]', 'mov r12, qword ptr [rax + 0x30]', 'ror rcx, 3', 'cmp rcx, 0x40', 'lea rsi, [rbp - 0xb0]', 'lea rdx, [rbp - 0xc0]', 'call r12'),
      'postsig sendsig call: rsi = &ksi (stack copy), rdx = &returnmask (stack copy), CFI 0x41 entries')
check(has(0x5863f8, 0x58641e, 'lea rdi, [r12 + 0x148]', 'call 0x4eec40') and has(0x58642c, 0x58643b, 'lea r15, [r13 + 0xcc0]', 'call 0x4eec40'), 'trapsignal takes proc+0x148 then sigacts+0xcc0')
check(has(0x511b92, 0x511be0, 'lea r12, [r15 + 0x148]', 'call 0x4eec40', 'add rdi, r13', 'call 0x4eec40', 'call 0x582f10', 'call 0x5855c0'), 'postsig callers hold proc+0x148 and sigacts+0xcc0')
check(has(0x58660d, 0x58662e, 'test dword ptr [r13 + r14*4 + 0xc60], ebx', 'je 0x58662e', 'test dword ptr [rax + r14*4 + 0x3b0], ebx', 'je 0x586763'),
      'trapsignal: caught and NOT blocked in td+0x3b0 -> sendsig (a blocked trap signal is queued instead)')

# ---- 6. exception stubs: trapno immediates, hardware error slot, common tails ----
stub = {3: 0x24d670, 18: 0x24d930, 1: 0x24dd50, 6: 0x24e430, 29: 0x24e590, 10: 0x24f420}            # no hardware error code: `sub rsp,0xe8`, err slot zeroed
for t, a in stub.items():
    check(has(a, a + 0x20, 'sub rsp, 0xe8', f'mov dword ptr [rsp + 0x78], {t:#x}', 'mov qword ptr [rsp + 0x80], 0', 'mov qword ptr [rsp + 0xe0], 0'), f'stub trapno {t}: tf_err = 0, tf_addr = 0')
for t, a in {9: 0x24f270, 14: 0x24eca0, 26: 0x24ec60, 27: 0x24ec80}.items():
    check(has(a, a + 0x10, 'sub rsp, 0xe0', f'mov dword ptr [rsp + 0x78], {t:#x}'), f'stub trapno {t}: hardware error code stays at frame+0xe0')
check(has(0x24f0e0, 0x24f270, 'mov dword ptr [rsp + 0x78], 0xc', 'mov rdi, cr2', 'mov qword ptr [rsp + 0x80], rdi'), '#PF stub: tf_addr = cr2, tf_err = hardware code')
check(has(0x24f5ea, 0x24f5f2, 'mov rdi, rsp', 'call 0x42bbc0'), '#DB (trapno 10) calls trap() directly, bypassing the 0x42cd10 prehook')
check(has(0x24eecf, 0x24eedc, 'mov rdi, rsp', 'call 0x42cd10', 'jmp 0x2524d0'), 'common tail: prehook 0x42cd10, then the exit path 0x2524d0')
check(has(0x24edf0, 0x24ee11, 'swapgs', 'and dword ptr [rdi + 0x100], 0xfffffffe'), 'common entry clears PCB_FULL_IRET (pcb+0x100 bit 0) for user traps')
check(has(0x2524d0, 0x2524f9, 'test dword ptr [rax + 0xe4], 0x10800', 'call 0x511930'), 'exit path runs ast() while td_flags has AST/resched bits, so trap() returning early (sv_trap = 0) still delivers pending signals')

# ---- 7. #GP chain: 0xb24a00 returns -1 for a process with proc+0x3e8 == NULL ----
check(has(0xb24a11, 0xb24a39, 'mov r13d, 0xffffffff', 'mov rax, qword ptr [rdi + 8]', 'mov rbx, qword ptr [rax + 0x3e8]', 'test rbx, rbx', 'je 0xb24c81'), '#GP handler 0xb24a00(td, frame): -1 when [td_proc+0x3e8] == NULL')
check(has(0xb24a76, 0xb24a8a, 'cmp byte ptr [rbp - 0x50], 0xff', 'jne 0xb24c7a', 'cmp byte ptr [rbp - 0x4f], 0x25', 'jne 0xb24c7a'), '#GP handler only acts on `ff 25` (jmp [rip+x]) at the faulting rip')
check(has(0x42bfbc, 0x42bff3, 'call 0xb24a00', 'jmp 0x42bfd4', 'test eax, eax', 'jns 0x42c33c', 'mov edi, 0xa', 'mov dword ptr [rbp - 0x154], 3'), '#GP: handler >= 0 swallows, else SIGBUS code 3')

# ---- 8. Sony sendsig's own mcontext (what the SDK mc_trapno oracle read) ----
check(has(0xa083a9, 0xa0841b, 'lea rsi, [rbx + 0xf8]', 'mov rdi, r15', 'mov edx, 0x90', 'call 0x28ed50'), 'sendsig copies trapframe[0..0x90) to mcontext+8: raw tf_trapno lands at mc+0x80')
check(has(0xa08592, 0xa0859d, 'mov rsi, r14', 'call 0xc958f0') and has(0xa0861e, 0xa08625, 'lea rax, [r14 + 0x40]'), 'sendsig: mcontext = sigframe+0x80, ucontext = sigframe+0x40 (mcontext at ucontext+0x40)')
sony_vec = {}
base = 0xc9590c + 0xd9192c
tgt = {0xc95915: 6, 0xc9591f: 11, 0xc95929: 7, 0xc95933: 1, 0xc9593d: 10, 0xc95944: 3, 0xc95970: 8, 0xc95977: 13, 0xc9598b: 16, 0xc95992: 17, 0xc95999: 0,
       0xc9599d: 12, 0xc959a4: 18, 0xc959ab: 5, 0xc959b2: 4, 0xc959b9: 19}
for i in range(0x1d):
    t = base + struct.unpack_from('<i', data, base + 4 * i)[0]
    if t == 0xc9594b:
        sony_vec[i + 1] = 14
    elif t in tgt:
        sony_vec[i + 1] = tgt[t]
check(has(0xc9594b, 0xc95960, 'mov eax, dword ptr [rax + 0xe0]', 'shl eax, 8', 'or eax, 0xe'), 'get_mcontext 0xc958f0: #PF mc+0xf0 = (tf_err << 8) | 14, mc+0xf8 = tf_addr')

# ---- 9. the core's FreeBSD -> x86 vector map equals the kernel's own (0xc958f0) for every trap a user can raise ----
src = (ROOT / 'core/vec/vec_regs.c').read_text()
m = re.search(r'static const signed char map\[\] = \{(.*?)\};', src, re.S)
core_map = [int(x) for x in re.findall(r'-?\d+', re.sub(r'/\*.*?\*/', '', m.group(1), flags=re.S))]
for t, v in sorted(sony_vec.items()):
    if t in (1, 3, 6, 9, 10, 12, 14, 18, 20, 21, 22, 23, 25, 26, 27, 28, 29):
        check(core_map[t] == v, f'core lkl_vec_trapno_to_linux({t}) == kernel mcontext vector {v} (core: {core_map[t]})')

print(f'ps5_e27_image_check: {checks} checks, {failures} failures')
sys.exit(1 if failures else 0)
