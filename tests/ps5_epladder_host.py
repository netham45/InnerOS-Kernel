#!/usr/bin/env python3
"""Host test of core/target/ps5/ps5_epladder.c (stage 6, the endpoint-chain ladder rungs 1-7 and 41) plus its mutation check.

Builds tests/ps5_epladder_host.c with the host compiler (`gcc -O1 -std=gnu11 -Wall -Wextra -Werror`) against the real ladder source and runs it: a recording mock kernel checks every rung's exact
call sequence, ordering (rung 4 releases BEFORE exit1, rungs 41 and 6 AFTER the reap), a model of rung 6's user-mode run (first frame against Sony's return path, program bytes, RX mapping, routed Linux vector, dispatcher entries, SIGKILL under the proc lock, status 9), result words, ring lines (and their 200-byte limit), failure injection at every step (the child must still exit1
with nothing leaked) and the kernel rules the mock enforces.  Then it builds every mutant of the ladder (one deliberate break each, applied to a private copy of the .c/.h) and requires the
test to FAIL (a non-zero exit, a crash or a build error counts as a kill).  Exit 0 only when the real source passes and every mutant is killed.
Usage: tests/ps5_epladder_host.py [--no-mutants]
"""
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[1]
CC = os.environ.get('CORE_CC', 'gcc')
INC = ['core/include', 'core/entry', 'core/host', 'core/target/ps5', 'core/vec', 'core/mm', 'core/dev', 'core/proc', 'kernel/arch/lkl/include']
FLAGS = ['-O1', '-std=gnu11', '-Wall', '-Wextra', '-Werror', '-DPS5_HOST_TEST=1', '-DLKL_TARGET_PS5=1', '-DLKL_VEC_TEST', '-fno-builtin-printf']

# (name, file, old text, new text): each must change the source exactly once and make the test fail
MUTANTS = [
    ('vmspace_free(old) missing', 'c', '    lki->vmspace_free(oldvm);\n    LOG("r2: vmspace_free(old', '    LOG("r2: vmspace_free(old'),
    ('TDP_EXECVMSPC not cleared', 'c', 'pflags & ~(lkl_u32)kab->k_TDP_EXECVMSPC;', 'pflags;'),
    ('vm_map_unlock_ skipped', 'c', '    lki->vm_map_unlock_(map, "lkl", 0);\n', ''),
    ('vm_map_lock_ skipped', 'c', '    lki->vm_map_lock_(map, "lkl", 0);\n', ''),
    ('placeholder starts at 0x1000', 'c', 'lkl_u64 start = EL_G,', 'lkl_u64 start = 0x1000,'),
    ('placeholder end not clamped to maxuser', 'c', '    if (end > el.maxuser)\n        end = el.maxuser & ~(EL_G - 1);', '    if (0)\n        end = el.maxuser & ~(EL_G - 1);'),
    ('placeholder end clamped without alignment', 'c', 'end = el.maxuser & ~(EL_G - 1);', 'end = el.maxuser;'),
    ('placeholder protection not NONE', 'c', '0 /* VM_PROT_NONE */', '1 /* VM_PROT_READ */'),
    ('rung 4 releases after exit1', 'c', 'el.after = rung == 41 || rung == 6;', 'el.after = rung == 41 || rung == 6 || rung == 4;'),
    ('rung 6 does not release after the reap', 'c', 'el.after = rung == 41 || rung == 6;', 'el.after = rung == 41;'),
    ('child returns instead of exit1', 'c', '    lki->exit1(td, 0, 0);               /* never returns: the process becomes a zombie of the kproc */\n', ''),
    ('vmspace_free(ref) missing in the release', 'c', '    lki->vmspace_free(ref);\n    LOG("%s: vmspace_free(%p) (the projector', '    LOG("%s: vmspace_free(%p) (the projector'),
    ('rung 41 parent release skipped', 'c', 'if (el.after && el.held_ref != NULL) {', 'if (0) {'),
    ('ps5_mm_remove end not 16 KiB aligned', 'c', 'ps5_mm_remove(pmap, 0, EL_USER_TOP)', 'ps5_mm_remove(pmap, 0, EL_USER_TOP - 0x1000)'),
    ('ps5_mm_remove skipped (group freed while mapped)', 'c', '    e = ps5_mm_remove(pmap, 0, EL_USER_TOP);', '    e = 0;'),
    ('resident check removed', 'c', 'else if (resAfter != res0)', 'else if (0)'),
    ('kproc NOCLDWAIT not cleared', 'c', 'f & ~(kab->k_PS_NOCLDWAIT | ps5_fw(PS5_FW_PS5_CONST_PS_CLDSIGIGN))', 'f'),
    ('thread lock not released', 'c', '    lki->mtx_unlock_spin_flags_((lkl_u8 *)rdp(td2, kab->thread_td_lock) + kab->mtx_mtx_lock, 0, "lkl", 0);\n', ''),
    ('thread not marked CAN_RUN', 'c', '        *(volatile lkl_u32 *)fld(td2, kab->thread_td_state) = kab->k_TDS_CAN_RUN;\n', ''),
    ('endpoint_cred_set skipped', 'c', '    err = lki->endpoint_cred_set(p2, td2, cred);', '    err = 0;'),
    ('sigaction loop includes SIGKILL', 'c', 'if (sig == EL_SIGKILL || sig == EL_SIGSTOP)\n            continue;', 'if (sig == EL_SIGSTOP)\n            continue;'),
    ('sigaction range 127', 'c', '#define EL_SIGMAX ((int)ps5_fw(PS5_FW_PS5_CONST_SIGRTMAX))', '#define EL_SIGMAX 127'),
    ('sigacts caught bits not judged', 'c', 'if (miss != 0 || extra != 0)', 'if (0)'),
    ('zero-header case skipped', 'c', 'if (fi.xsave) {\n        fpu_build(fpu_img, size, xbv, (lkl_u32)ps5_fw(PS5_FW_PS5_CONST_NATIVE_MXCSR_DEFAULT));', 'if (0) {\n        fpu_build(fpu_img, size, xbv, (lkl_u32)ps5_fw(PS5_FW_PS5_CONST_NATIVE_MXCSR_DEFAULT));'),
    ('zero-header case passes a real header', 'c', 'zero_hdr ? zero_header :', 'zero_hdr ? fpu_img + ps5_fw(PS5_FW_PS5_SIZE_FPU_LEGACY_SIZE) :'),
    ('reserved-MXCSR case passes a clean MXCSR', 'c', 'fpu_build(fpu_img, size, xbv, (lkl_u32)ps5_fw(PS5_FW_PS5_CONST_NATIVE_MXCSR_DEFAULT) | 0x00010000u | 0x80000000u);', 'fpu_build(fpu_img, size, xbv, (lkl_u32)ps5_fw(PS5_FW_PS5_CONST_NATIVE_MXCSR_DEFAULT));'),
    ('fpugetregs result ignored', 'c', '    return *get_rc == (int)ps5_fw(PS5_FW_PS5_CONST_FPU_OWNED_FPU) || *get_rc == (int)ps5_fw(PS5_FW_PS5_CONST_FPU_OWNED_PCB);', '    return 1;'),
    ('MXCSR readback not compared', 'c', 'if (rb != (((lkl_u32)ps5_fw(PS5_FW_PS5_CONST_NATIVE_MXCSR_DEFAULT) | 0x00010000u | 0x80000000u) & mask))', 'if (0)'),
    ('acquire_ref NULL unchecked', 'c', 'kp(ref) ? rd32(ref, EL_VM_REFCNT) : 0);\n    if (!kp(ref))\n        return fail(PS5_EPLADDER_RUNG, PS5_ELS_PMAP_REF, 22);', 'kp(ref) ? rd32(ref, EL_VM_REFCNT) : 0);'),
    ('r6 acquire_ref NULL unchecked', 'c', 'rdp(proc, kab->proc_p_vmspace));\n    if (!kp(ref))\n        return fail(PS5_EPLADDER_RUNG, PS5_ELS_PMAP_REF, 22);', 'rdp(proc, kab->proc_p_vmspace));'),
    ('vmspace_exec error ignored', 'c', '    if (err != 0)\n        return fail(PS5_EPLADDER_RUNG, PS5_ELS_EXEC, (lkl_u32)err);', ''),
    ('exec result vmspace unchecked', 'c', 'if (!kp(newvm) || newvm == oldvm) {', 'if (0) {'),
    ('vm_map_insert error ignored', 'c', '    if (err != 0)\n        return fail(PS5_EPLADDER_RUNG, PS5_ELS_MAP_INSERT, (lkl_u32)err);', ''),
    ('fork1 error ignored', 'c', 'if (err != 0 || p2 == NULL)', 'if (0)'),
    ('rung 6 refused', 'c', 'case 1: case 2: case 3: case 4: case 5: case 6: case 7:', 'case 1: case 2: case 3: case 4: case 5: case 7:'),
    ('rung 41 is not rung 4', 'c', '    case 41:\n        return 4;', '    case 41:\n        return 3;'),
    ('pte hole not applied', 'c', '    if ((r = pte_apply(pmap, "hole in slot 3", 0x8, holeSlot)) != 0 || (r = pte_check(pmap, 4, "RX+hole", wantHole)) != 0)\n        goto out;', ''),
    ('child never signals it ran', 'c', '    __atomic_store_n(&el.child_ran, 1, __ATOMIC_SEQ_CST);', ''),
    ('timeouts return success', 'c', '        return fail(PS5_EPLADDER_CHILD, 1, 0);', '        return PS5_EPLADDER_OK;'),
    # rung 6 (a list as old/new = several edits that together make ONE break)
    ('r6 wrong selectors in the first frame', 'c', ['*(volatile lkl_u64 *)fld(tf, kab->trapframe_tf_cs) = kab->k_UCODESEL;', '    r.cs = kab->k_UCODESEL;'], ['*(volatile lkl_u64 *)fld(tf, kab->trapframe_tf_cs) = kab->k_UDATASEL;', '    r.cs = kab->k_UDATASEL;']),
    ('r6 wrong rip in the first frame', 'c', '    r.rip = EL_UVA;', '    r.rip = EL_UVA + 1;'),
    ('r6 rsp outside the program group', 'c', 'r.rsp = EL_UVA + EL_G - 0x100;', 'r.rsp = 0;'),
    ('r6 frame not built', 'c', '    refused = lkl_vec_regs_to_tf(tf, pcb, &r, 0);', '    refused = 0;'),
    ('r6 returns without PCB_FULL_IRET', 'c', ['    refused = lkl_vec_regs_to_tf(tf, pcb, &r, 0);', '    if ((rd32(pcb, kab->pcb_pcb_flags) & kab->k_PCB_FULL_IRET) == 0)'], ['    refused = lkl_vec_regs_to_tf(tf, pcb, &r, 0);\n    *(volatile lkl_u32 *)fld(pcb, kab->pcb_pcb_flags) &= ~(lkl_u32)kab->k_PCB_FULL_IRET;', '    if (0)']),
    ('r6 frame check without FULL_IRET judgement (flag cleared too)', 'c', ['    if ((rd32(pcb, kab->pcb_pcb_flags) & kab->k_PCB_FULL_IRET) == 0)\n        return fail(PS5_EPLADDER_RUNG, PS5_ELS_USER_FRAME, 6);', '    refused = lkl_vec_regs_to_tf(tf, pcb, &r, 0);'], ['', '    refused = lkl_vec_regs_to_tf(tf, pcb, &r, 0);\n    *(volatile lkl_u32 *)fld(pcb, kab->pcb_pcb_flags) &= ~(lkl_u32)kab->k_PCB_FULL_IRET;']),
    ('r6 TF_HASSEGS not set', 'c', '    *(volatile lkl_u32 *)fld(tf, kab->trapframe_tf_flags) = kab->k_TF_HASSEGS;\n', ''),
    ('r6 creator frame not cleared', 'c', '    for (i = 0; i < kab->sizeof_trapframe; i++)\n        *(volatile lkl_u8 *)fld(tf, i) = 0;\n', ''),
    ('r6 p_sysent not switched', 'c', '        *(void *volatile *)fld(proc, kab->proc_p_sysent) = lvec;\n', ''),
    ('r6 p_sysent switched without the proc lock', 'c', '        lki->mtx_lock_flags_(lw, 0, "lkl", 0);\n        *(void *volatile *)fld(proc, kab->proc_p_sysent) = lvec;\n        lki->mtx_unlock_flags_(lw, 0, "lkl", 0);', '        *(void *volatile *)fld(proc, kab->proc_p_sysent) = lvec;'),
    ('r6 vector routes not checked', 'c', '    if ((v = vec_routed(lvec)) != 0) {', '    if (0) {'),
    ('r6 dispatcher slot not compared', 'c', 'rd64(table, kab->sysent_sy_call) != ps5_cfi_thunk(PS5_ROUTE_DISPATCH))', '0)'),
    ('r6 group left RW (never RX)', 'c', '    if ((r = pte_apply(pmap, "RX", 0xf, wantRX)) != 0 || (r = pte_check(pmap, 6, "RX", wantRX)) != 0)\n        return r;\n', ''),
    ('r6 program: syscall opcode wrong', 'c', '0x0f, 0x05, 0xeb, 0xf7 }', '0x0f, 0x04, 0xeb, 0xf7 }'),
    ('r6 program: loop target wrong', 'c', '0x05, 0xeb, 0xf7 }', '0x05, 0xeb, 0xf6 }'),
    ('r6 program not written', 'c', '        *(volatile lkl_u8 *)fld(kva, i) = el_prog[i];\n', ''),
    ('r6 held group not recorded before the mapping', 'c', '    el.held_ref = ref;                          /* from here on', '    /* from here on'),
    ('r6 child exits instead of returning into user mode', 'c', '        lkl_host_wake(&el.child_done);\n        return;\n    }', '        lkl_host_wake(&el.child_done);\n    }'),
    ('r6 never kills', 'c', '    lki->tdsignal(td2, EL_SIGKILL);\n', ''),
    ('r6 kills without the proc lock', 'c', '    lki->mtx_lock_flags_(lw, 0, "lkl", 0);\n    lki->tdsignal(td2, EL_SIGKILL);\n    lki->mtx_unlock_flags_(lw, 0, "lkl", 0);', '    lki->tdsignal(td2, EL_SIGKILL);'),
    ('r6 kills with SIGTERM', 'c', '#define EL_SIGKILL ((int)ps5_fw(PS5_FW_PS5_CONST_SIGKILL))', '#define EL_SIGKILL 15'),
    ('r6 kills only when the count is good', 'c', '    lki->mtx_lock_flags_(lw, 0, "lkl", 0);\n    lki->tdsignal(td2, EL_SIGKILL);\n    lki->mtx_unlock_flags_(lw, 0, "lkl", 0);\n    if (el.r6_entries < 2', '    if (el.r6_entries >= 2) {\n    lki->mtx_lock_flags_(lw, 0, "lkl", 0);\n    lki->tdsignal(td2, EL_SIGKILL);\n    lki->mtx_unlock_flags_(lw, 0, "lkl", 0);\n    }\n    if (el.r6_entries < 2'),
    ('r6 does not let the child run', 'c', 'for (waited = 0; waited < EL_RUN_MS; waited += 20)', 'for (waited = 0; waited < 0; waited += 20)'),
    ('r6 counters not taken before the child runs', 'c', '    if (el.level == 6)\n        lkl_vec_stats_get(&el.stats0);', '    if (el.level == 6)\n        (void)0;'),
    ('r6 entry count not judged', 'c', '    if (el.r6_entries < 2 || el.r6_no_task < 2)', '    if (0)'),
    ('r6 no_task not judged', 'c', 'if (el.r6_entries < 2 || el.r6_no_task < 2)', 'if (el.r6_entries < 2)'),
    ('r6 wait status not judged', 'c', '&& (status & 0x7f) != EL_SIGKILL) {', '&& 0) {'),
    ('r6 zombie wait after the kill skipped', 'c', '    if (el.level == 6 && el.child_result == PS5_EPLADDER_OK && !zombie) {', '    if (0) {'),
    ('r6 verdict dropped', 'c', '                if (el.r6_result != PS5_EPLADDER_OK)\n                    return el.r6_result;\n', ''),
    ('r6 pte tag not reset between rungs', 'c', '    pte_tag = "r4";\n    el.rung = rung;', '    el.rung = rung;'),
    ('stage constants: wrong error code', 'h', '#define PS5_EPLADDER_UNSUPPORTED 7 ', '#define PS5_EPLADDER_UNSUPPORTED 0 '),
]


def build(workdir, out, strict=True):
    flags = FLAGS if strict else [f for f in FLAGS if f != '-Werror']      # a mutant that only breaks the warning-free build is not a kill
    cmd = [CC, *flags, '-I' + str(workdir), '-I' + str(ROOT / 'tests'), *['-I' + str(ROOT / d) for d in INC], str(workdir / 'ps5_epladder.c'), str(ROOT / 'core/vec/vec_regs.c'), str(ROOT / 'tests/ps5_epladder_host.c'), str(ROOT / 'core/target/ps5/ps5_fw.c'), '-o', str(out)]
    return subprocess.run(cmd, capture_output=True, text=True)


def run(exe, golden):
    try:
        return subprocess.run([str(exe)], capture_output=True, text=True, timeout=120,
                              env={**os.environ, 'PS5_FW_GOLDEN_TABLE': str(golden)})
    except subprocess.TimeoutExpired:
        return None


def main():
    mutants = '--no-mutants' not in sys.argv
    with tempfile.TemporaryDirectory(prefix='ps5-epladder-') as t:
        tmp = Path(t)
        golden = tmp / 'golden.bin'
        subprocess.run([sys.executable, str(ROOT / 'tools/ps5-fw-table-gen.py'), '--check', '--golden-table', str(golden)], check=True, cwd=ROOT)
        real = tmp / 'real'
        real.mkdir()
        for name in ('ps5_epladder.c', 'ps5_epladder.h'):
            shutil.copy(ROOT / 'core/target/ps5' / name, real / name)
        b = build(real, tmp / 'real.exe')
        if b.returncode:
            print('BUILD FAILED\n' + b.stderr)
            return 1
        r = run(tmp / 'real.exe', golden)
        if r is None or r.returncode != 0:
            print((r.stdout if r else 'timed out') + (r.stderr if r else ''))
            return 1
        print(r.stdout.strip())
        if not mutants:
            return 0
        survivors = []
        for i, (name, which, old, new) in enumerate(MUTANTS):
            d = tmp / f'm{i}'
            d.mkdir()
            for fname in ('ps5_epladder.c', 'ps5_epladder.h'):
                shutil.copy(ROOT / 'core/target/ps5' / fname, d / fname)
            path = d / ('ps5_epladder.' + which)
            text = path.read_text()
            olds, news = (old, new) if isinstance(old, list) else ([old], [new])
            for o, n in zip(olds, news):
                if text.count(o) != 1:
                    print(f'MUTANT BROKEN: {name!r}: pattern found {text.count(o)} times: {o[:70]!r}')
                    return 1
                text = text.replace(o, n)
            path.write_text(text)
            b = build(d, d / 'm.exe', strict=False)
            if b.returncode:
                killed = 'build error'
            else:
                r = run(d / 'm.exe', golden)
                killed = 'timeout' if r is None else ('exit %d' % r.returncode if r.returncode else None)
            print(f'  mutant {i:2d} {name}: ' + (f'killed ({killed})' if killed else 'SURVIVED'))
            if not killed:
                survivors.append(name)
        if survivors:
            print('SURVIVING MUTANTS: ' + ', '.join(survivors))
            return 1
        print(f'ps5_epladder_host: all {len(MUTANTS)} mutants killed')
    return 0


if __name__ == '__main__':
    sys.exit(main())
