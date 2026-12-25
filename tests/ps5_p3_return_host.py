#!/usr/bin/env python3
"""ps5_p3_return_host.py: the return-to-user / register-state audit of the core against retail 10.60 (docs/ps5_p3/return_path.md).

1. builds and runs tests/ps5_p3_return_host.c: the REAL core/vec/vec_regs.c and core/proc/proc_start.c (proc_frame_init) over the 10.60 trapframe/pcb
   layout derived from the golden firmware table, against a model of Sony's return path (literal offsets);
2. re-derives every literal of that model from the kernel image (default ~/ps5_kernel/kernel_1060.bin; SKIP, exit 0, when the image or capstone is
   missing): the instructions of the common user return 0x2524d0-0x2526ed, the syscall exit 0x252b44-0x252c97, fork_trampoline 0x24fba0, cpu_fork's
   FULL_IRET / td_frame setup, the iretq fault fixup 0x42be54 and its CFI thunks;
3. mutation: every MUT_* kabi mutant and every source mutant of vec_regs.c / proc_start.c must make step 1 FAIL, and flipping one byte of a copy of the image
   must make step 2 FAIL.

usage: python3 tests/ps5_p3_return_host.py [kernel_1060.bin] [--no-mutation]
"""
import os, re, shutil, subprocess, sys, tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
args = [a for a in sys.argv[1:] if not a.startswith('--')]
IMAGE = Path(args[0]) if args else Path.home() / 'ps5_kernel' / 'kernel_1060.bin'
MUTATION = '--no-mutation' not in sys.argv

INC = ['-I' + str(ROOT / d) for d in ('tests', 'core/target/ps5', 'core/include', 'core/host', 'core/vec', 'core/mm', 'core/dev', 'core/proc', 'kernel/arch/lkl/include')]
FLAGS = ['-std=gnu11', '-O1', '-g', '-Wall', '-Wextra', '-Werror', '-DLKL_VEC_TEST', '-DLKL_PROC_TEST', '-DLKL_CORE_TEST=1',
         '-DLKL_PROC_STEPS=0']    # the failure counters live in files this frame-only test doesn't link
failures = []


def check(cond, what):
    if not cond:
        failures.append(what)
        print('FAIL', what)


def build_run(out, defs=(), vec_regs=None, proc_start=None):
    cmd = ['cc', *FLAGS, *defs, *INC, str(ROOT / 'tests/ps5_p3_return_host.c'), str(ROOT / 'core/target/ps5/ps5_fw.c'),
           str(vec_regs or ROOT / 'core/vec/vec_regs.c'),
           str(proc_start or ROOT / 'core/proc/proc_start.c'), '-Wl,--unresolved-symbols=ignore-all', '-no-pie', '-o', str(out)]
    b = subprocess.run(cmd, capture_output=True, text=True)
    if b.returncode != 0:
        return None, b.stderr
    r = subprocess.run([str(out)], capture_output=True, text=True)
    return r.returncode, r.stdout


# ---- 2. the image facts -------------------------------------------------------------------------------------------------------------------

# (raw address, "mnemonic operands" as capstone prints them)
FACTS = [
    # common user return (doreti-equivalent)
    (0x2524d0, 'test byte ptr [rsp + 0xf0], 3'), (0x2524e4, 'test dword ptr [rax + 0xe4], 0x10800'), (0x2524f4, 'call 0x511930'),
    (0x2524fb, 'mov r8, qword ptr gs:[0x20]'), (0x252512, 'test dword ptr [r8 + 0x100], 1'), (0x25251d, 'je 0x2525a5'),
    (0x252523, 'test dword ptr [rsp + 0x88], 1'), (0x25252e, 'je 0x2526ef'),
    (0x252534, 'mov ax, word ptr [rsp + 0x7c]'), (0x252539, 'mov fs, eax'), (0x25253b, 'cmp ax, 0x13'),
    (0x252546, 'mov eax, dword ptr [r8 + 0x40]'), (0x25254a, 'mov edx, dword ptr [r8 + 0x44]'), (0x25254e, 'wrmsr'),
    (0x252550, 'mov si, word ptr [rsp + 0x7e]'), (0x252555, 'pushfq'), (0x252556, 'cli'), (0x252557, 'mov ecx, 0xc0000101'), (0x25255c, 'rdmsr'),
    (0x252564, 'mov gs, esi'), (0x252574, 'wrmsr'), (0x252577, 'mov ecx, 0xc0000102'), (0x25257c, 'cmp si, 0x1b'),
    (0x252582, 'mov eax, dword ptr [r8 + 0x48]'), (0x252586, 'mov edx, dword ptr [r8 + 0x4c]'), (0x252595, 'wrmsr'),
    (0x252597, 'mov es, word ptr [rsp + 0x8c]'), (0x25259e, 'mov ds, word ptr [rsp + 0x8e]'),
    (0x2525a5, 'test dword ptr [rsp + 0x88], 8'), (0x2525b6, 'mov rax, qword ptr [rsp + 0xa0]'), (0x25267e, 'shr rdx, 0x20'),
    (0x25268e, 'mov rdi, qword ptr [rsp]'), (0x252692, 'mov rsi, qword ptr [rsp + 8]'), (0x252697, 'mov rdx, qword ptr [rsp + 0x10]'),
    (0x25269c, 'mov rcx, qword ptr [rsp + 0x18]'), (0x2526a1, 'mov r8, qword ptr [rsp + 0x20]'), (0x2526a6, 'mov r9, qword ptr [rsp + 0x28]'),
    (0x2526ab, 'mov rax, qword ptr [rsp + 0x30]'), (0x2526b0, 'mov rbx, qword ptr [rsp + 0x38]'), (0x2526b5, 'mov rbp, qword ptr [rsp + 0x40]'),
    (0x2526ba, 'mov r10, qword ptr [rsp + 0x48]'), (0x2526bf, 'mov r11, qword ptr [rsp + 0x50]'), (0x2526c4, 'mov r12, qword ptr [rsp + 0x58]'),
    (0x2526c9, 'mov r13, qword ptr [rsp + 0x60]'), (0x2526ce, 'mov r14, qword ptr [rsp + 0x68]'), (0x2526d3, 'mov r15, qword ptr [rsp + 0x70]'),
    (0x2526d8, 'test byte ptr [rsp + 0xf0], 3'), (0x2526e3, 'swapgs'), (0x2526e6, 'add rsp, 0xe8'), (0x2526ed, 'iretq'),
    (0x2526ef, 'mov ax, 0x3b'), (0x2526f3, 'mov word ptr [rsp + 0x8e], ax'), (0x2526fb, 'mov word ptr [rsp + 0x8c], ax'),
    (0x252703, 'mov word ptr [rsp + 0x7c], 0x13'), (0x25270a, 'mov word ptr [rsp + 0x7e], 0x1b'),
    # doreti_iret_fault and the segment-load fault re-entries (trapno 9, tf_err/tf_addr zero, then trap() as a user fault)
    (0x252720, 'sub rsp, 0xe8'), (0x252727, 'test dword ptr [rsp + 0xf8], 0x200'), (0x25274b, 'mov dword ptr [rsp + 0x88], 1'),
    (0x2527a0, 'mov dword ptr [rsp + 0x78], 9'), (0x2527a8, 'mov qword ptr [rsp + 0xe0], 0'), (0x2527b4, 'mov qword ptr [rsp + 0x80], 0'),
    (0x2527c0, 'jmp 0x24eecf'),
    # syscall entry (fast_syscall) and exit
    (0x252971, 'and dword ptr [r11 + 0x100], 0xfffffffe'), (0x25294a, 'mov qword ptr [rsp + 0x100], r11'), (0x25297e, 'mov qword ptr [rsp + 0x18], rcx'),
    (0x252aa0, 'mov qword ptr [rsp + 0x108], 0x3b'), (0x252aac, 'mov qword ptr [rsp + 0xf0], 0x43'), (0x252ab8, 'mov qword ptr [rsp + 0xe0], 2'),
    (0x252ac8, 'mov qword ptr [rsp + 8], rsi'), (0x252ad2, 'mov qword ptr [rsp + 0x18], r10'), (0x252ae1, 'mov qword ptr [rsp + 0x48], 0x515ca11'),
    (0x252b0d, 'mov dword ptr [rsp + 0x88], 1'), (0x252b2b, 'mov qword ptr [rdi + 0x460], rsp'),
    (0x252b4e, 'test dword ptr [rax + 0x100], 1'), (0x252b58, 'jne 0x252ca8'), (0x252b77, 'test dword ptr [rsp + 0x88], 8'),
    (0x252c73, 'mov r11, qword ptr [rsp + 0xf8]'), (0x252c7b, 'mov rcx, qword ptr [rsp + 0xe8]'), (0x252c83, 'mov rsp, qword ptr [rsp + 0x100]'),
    (0x252c8b, 'xor r8, r8'), (0x252c91, 'xor r10, r10'), (0x252c94, 'swapgs'), (0x252c97, 'sysretq'), (0x252ca8, 'jmp 0x2524d0'),
    # fork_trampoline
    (0x24fba0, 'mov rdi, r12'), (0x24fba3, 'mov rsi, rbx'), (0x24fba6, 'mov rdx, rsp'), (0x24fbae, 'jmp 0x2524d0'),
    # cpu_fork: pcb / td_frame / FULL_IRET
    (0xa50793, 'mov qword ptr [r14 + 0x3f8], rbx'), (0xa507fe, 'mov rsi, 0xfffffffffffffef0'), (0xa5080c, 'mov edx, 0x110'),
    (0xa50811, 'mov qword ptr [r14 + 0x460], rsi'), (0xa50895, 'add rax, -8'), (0xa50899, 'mov qword ptr [rbx + 0x28], rax'),
    (0xa508d8, 'or dword ptr [rbx + 0x100], 1'), (0xa507a9, 'mov qword ptr [r12 - 0x78], r12'),
    # trap(): td_frame set before any hook, and the iretq-fault fixup
    (0x42bced, 'mov qword ptr [rbx + 0x460], r14'),
    (0x42be54, 'cmp dword ptr [rbx + 0x138], 0'), (0x42be61, 'mov rax, qword ptr [r14 + 0xe8]'), (0x42be68, 'lea rcx, [rip - 0x17b0bf]'),
    (0x42be6f, 'cmp rax, rcx'), (0x42be78, 'lea rax, [rip - 0x17afff]'), (0x42be7f, 'mov qword ptr [r14 + 0xe8], rax'),
    # the CFI thunks the fixup compares against / returns to
    (0x2b0db0, 'jmp 0x2526ed'), (0x2b0e80, 'jmp 0x252720'), (0x2b0eb8, 'jmp 0x252539'), (0x2b0e38, 'jmp 0x252564'), (0x2b0c98, 'jmp 0x252597'),
    (0x2b0d30, 'jmp 0x25259e'),
]
SYSRET_SITES = [0x252c97]      # the only `sysretq` in the text segment (checked below by scanning)


def image_checks(path):
    import capstone
    data = path.read_bytes()
    md = capstone.Cs(capstone.CS_ARCH_X86, capstone.CS_MODE_64)
    bad = []

    def ins(addr):
        for i in md.disasm(data[addr:addr + 16], addr):
            return f'{i.mnemonic} {i.op_str}'.strip()
        return '?'

    for addr, want in FACTS:
        got = ins(addr)
        if got != want:
            bad.append(f'{addr:#x}: {got!r}, expected {want!r}')
    # the only sysretq is in the syscall exit stub (so a fresh thread, which leaves through fork_trampoline -> 0x2524d0, can only use iretq)
    sites = [m.start() for m in re.finditer(re.escape(b'\x48\x0f\x07'), data[:0xd00000])]
    if sites != SYSRET_SITES:
        bad.append(f'sysretq sites {[hex(s) for s in sites]}, expected {[hex(s) for s in SYSRET_SITES]}')
    # fork_trampoline: call fork_exit then jmp to the common return
    ft = data[0x24fba0:0x24fba9]
    if ft != bytes.fromhex('4c89e74889de4889e2'):
        bad.append('fork_trampoline prologue bytes differ')
    # every entry into the common return from the vector stubs and the fork path: jmp 0x2524d0 (a census of the text: 27 sites, none a `call`)
    n = 0
    md.skipdata = True
    for i in md.disasm(data[0x200000:0xd00000], 0x200000):
        if i.id and i.op_str == '0x2524d0':
            n += 1
            if i.mnemonic != 'jmp':
                bad.append(f'{i.address:#x}: {i.mnemonic} 0x2524d0')
    if n != 27:
        bad.append(f'{n} references to 0x2524d0, expected 27')
    return bad


def main():
    tmp = Path(tempfile.mkdtemp(prefix='ps5-p3-return-'))
    golden = tmp / 'golden.bin'
    generated = subprocess.run([sys.executable, str(ROOT / 'tools/ps5-fw-table-gen.py'),
                                '--check', '--golden-table', str(golden)],
                               capture_output=True, text=True)
    if generated.returncode:
        print(generated.stderr or generated.stdout)
        shutil.rmtree(tmp, ignore_errors=True)
        return generated.returncode
    os.environ['PS5_FW_GOLDEN_TABLE'] = str(golden)
    try:
        rc, out = build_run(tmp / 'base')
        check(rc == 0, 'host test on the unmodified core: ' + (out if rc is None else out[-400:]))
        print('host test:', out.strip().splitlines()[-1] if rc is not None and out.strip() else out)
        base_ok = rc == 0

        if IMAGE.exists():
            try:
                import capstone  # noqa: F401
            except ImportError:
                print('SKIP image checks: capstone not installed')
            else:
                bad = image_checks(IMAGE)
                for b in bad:
                    check(False, 'image: ' + b)
                print(f'image checks: {len(FACTS)} instruction facts + sysretq census + fork_trampoline + 0x2524d0 census, {len(bad)} deviations')
        else:
            print('SKIP image checks: %s missing' % IMAGE)

        if MUTATION and base_ok:
            kabi = ['MUT_TF_RIP', 'MUT_TF_CS', 'MUT_TF_RFLAGS', 'MUT_TF_RSP', 'MUT_TF_FLAGS', 'MUT_TF_FS', 'MUT_UCODESEL', 'MUT_UDATASEL', 'MUT_FULL_IRET',
                    'MUT_PCB_FSBASE', 'MUT_SIZEOF_TF', 'MUT_PCB_FLAGS']
            survived = []
            for m in kabi:
                rc, out = build_run(tmp / m, ['-D' + m])
                if rc == 0:
                    survived.append(m)
            vr = (ROOT / 'core/vec/vec_regs.c').read_text()
            ps = (ROOT / 'core/proc/proc_start.c').read_text()
            src = [
                ('V1 rflags unmasked', 'vr', 'TF64(tf, tf_rflags) = (in->rflags & LKL_VEC_RFLAGS_USER) | LKL_VEC_RFLAGS_FIXED;', 'TF64(tf, tf_rflags) = in->rflags | LKL_VEC_RFLAGS_FIXED;'),
                ('V2 IOPL allowed', 'vr', '(in->rflags & LKL_VEC_RFLAGS_USER)', '(in->rflags & (LKL_VEC_RFLAGS_USER | 0x3000))'),
                ('V3 no FULL_IRET', 'vr', '__atomic_fetch_or(&FLD32(pcb, VK->pcb_pcb_flags), VK->k_PCB_FULL_IRET, __ATOMIC_SEQ_CST);', ''),
                ('V4 FS base unchecked', 'vr', 'if (in->fs_base < LKL_VEC_TASK_SIZE) {', 'if (1) {'),
                ('V5 GS base unchecked', 'vr', 'if (in->gs_base < LKL_VEC_TASK_SIZE) {', 'if (1) {'),
                ('V6 rip dropped', 'vr', 'S(rip); S(rsp);', 'S(rsp);'),
                ('V7 FS selector null', 'vr', 'else if (in->fs == 0 || in->fs == VK->k_UFSSEL)\n        FLD16(tf, VK->trapframe_tf_fs) = (u16)VK->k_UFSSEL;', 'else if (in->fs == 0 || in->fs == VK->k_UFSSEL)\n        FLD16(tf, VK->trapframe_tf_fs) = 0;'),
                ('V8 any ss accepted', 'vr', '(in->ss <= 0xffff && LKL_VEC_SEL_IS_LDT((u32)in->ss))', '1'),
                ('V9 any cs accepted', 'vr', '(in->cs <= 0xffff && LKL_VEC_SEL_IS_LDT((u32)in->cs))', '1'),
                ('V10 any gs accepted', 'vr', 'else if (in->gs <= 0xffff && LKL_VEC_SEL_IS_LDT((u32)in->gs))', 'else if (1)'),
                ('P1 junk frame kept', 'ps', 'b[i] = 0;', 'b[i] = b[i];'),
                ('P2 MSR-restore flag', 'ps', 'FLD32(tf, VK->trapframe_tf_flags) = VK->k_TF_HASSEGS;', 'FLD32(tf, VK->trapframe_tf_flags) = VK->k_TF_HASSEGS | 8;'),
                ('P3 cs = data selector', 'ps', 'TF64(tf, tf_cs) = VK->k_UCODESEL;', 'TF64(tf, tf_cs) = VK->k_UDATASEL;'),
                ('P4 no HASSEGS', 'ps', 'FLD32(tf, VK->trapframe_tf_flags) = VK->k_TF_HASSEGS;', 'FLD32(tf, VK->trapframe_tf_flags) = 0;'),
                ('P5 regs not written', 'ps', 'if (lkl_vec_regs_to_tf(tf, pcb, &ep->regs, ep->kt.ia32_process) != 0)', 'if (0)'),
            ]
            for name, which, old, new in src:
                text = vr if which == 'vr' else ps
                if old not in text:
                    check(False, f'mutant {name}: pattern not found (source changed: update the mutant)')
                    continue
                d = tmp / name.split()[0]
                d.mkdir()
                (d / ('vec_regs.c' if which == 'vr' else 'proc_start.c')).write_text(text.replace(old, new, 1))
                rc, out = build_run(d / 'bin', vec_regs=d / 'vec_regs.c' if which == 'vr' else None, proc_start=d / 'proc_start.c' if which == 'ps' else None)
                if rc == 0:
                    survived.append(name)
            if IMAGE.exists():
                try:
                    import capstone  # noqa: F401
                    chunk = IMAGE.read_bytes()[:0xd00000]
                    for addr, what in ((0x25253b + 3, 'cmp ax,0x13 imm'), (0x252512 + 4, 'pcb flags displacement 0x100 -> 0'), (0x2526ed + 1, 'iretq opcode'),
                                       (0xa508d8 + 6, 'cpu_fork FULL_IRET immediate'), (0x42be68 + 3, 'fixup thunk lea displacement')):
                        m = bytearray(chunk)
                        m[addr] ^= 0x01
                        mp = tmp / 'image-mut.bin'
                        mp.write_bytes(bytes(m) + b'\0' * 16)
                        if not image_checks(mp):
                            survived.append(f'image byte {addr:#x} ({what})')
                except ImportError:
                    pass
            print('mutants: %d kabi + %d source (+5 image bytes): survived %s' % (len(kabi), len(src), survived or 'none'))
            check(not survived, f'surviving mutants: {survived}')
    finally:
        shutil.rmtree(tmp, ignore_errors=True)
    print('ps5_p3_return_host.py:', 'FAIL' if failures else 'ok')
    return 1 if failures else 0


if __name__ == '__main__':
    sys.exit(main())
