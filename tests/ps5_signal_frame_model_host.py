#!/usr/bin/env python3
"""Model Sony syscall-entry flags and the core's Linux signal-frame round trip.

The existing ps5_p3_return_host.c runs the real vec_regs.c against an independent
Sony iretq model; this focused check adds the entry-side CF loss and signal
frame inputs (neither are exercised by the ordinary return-only model).
"""
from pathlib import Path
import subprocess

ROOT = Path(__file__).resolve().parents[1]
SIGNAL = (ROOT / 'kernel/arch/lkl/kernel/ext_user/signal.c').read_text()
FETCH = (ROOT / 'core/vec/vec_syscall.c').read_text()
WRITEBACK = (ROOT / 'core/vec/vec_regs.c').read_text()
MASK = 0x40dd5


def check_source():
    assert 'TF64(tf, tf_r11) = TF64(tf, tf_rflags);' in FETCH
    assert '(in->rflags & LKL_VEC_RFLAGS_USER) | LKL_VEC_RFLAGS_FIXED' in WRITEBACK
    for field in ('sc->r11 = regs->r11;', 'sc->flags = regs->rflags;',
                  'sc->err = current->thread.fault.error_code;',
                  'sc->trapno = current->thread.fault.trap_number;',
                  'image.uc.sigmask = oldmask;', 'regs->rflags = (regs->rflags & ~LKL_X64_EFLAGS_FIXED) |'):
        assert field in SIGNAL, field
    image = Path.home() / 'ps5_kernel/kernel_1060.bin'
    if image.is_file() and (ROOT / 'build/ps5core-work/kdis.py').is_file():     # disassembly cross-check only where the read-only kernel image and the helper exist
        result = subprocess.run(['nice', '-n', '19', 'python3',
                                 'build/ps5core-work/kdis.py', '0x252910', '0x25293a'],
                                cwd=ROOT, capture_output=True, text=True, check=True)
        assert '0x25292c: btr r11, 0' in result.stdout
        assert '0x252931: mov qword ptr [rsp + 0xf8], r11' in result.stdout


def main():
    check_source()
    assert MASK & 1 and MASK & (1 << 8) and MASK & (1 << 10) and MASK & (1 << 18)
    assert not MASK & ((1 << 16) | (1 << 21) | (3 << 12) | (1 << 14))
    # stc; pushfq; pop saved_flags; mov eax,read; syscall. The mov preserves CF.
    saved_flags = 0x203
    ps5_tf_rflags = saved_flags & ~1  # Sony entry btr r11,0, BEFORE storing tf_rflags.
    tf_r11 = ps5_tf_rflags            # vec_fetch_syscall_args overwrites native tf_r11.
    frame = {'r11': tf_r11, 'flags': ps5_tf_rflags, 'ax': -4,
             'sp': 0x7000, 'ip': 0x400abc, 'mask': 66048}
    assert frame['ax'] == -4 and frame['sp'] == 0x7000
    assert frame['ip'] == 0x400abc and frame['mask'] == 66048
    assert frame['r11'] != saved_flags  # process_timer_abi checks 50 and 47.
    restored = (frame['flags'] & MASK) | 0x202
    assert restored == 0x202 and not restored & 1  # checks 47 and 51 fail.
    # With a native entry preserving CF, the same Linux code and native return pass.
    vm_frame_flags = saved_flags
    assert ((vm_frame_flags & MASK) | 0x202) == saved_flags
    assert vm_frame_flags == saved_flags
    # No TF/DF/AC is set by either fixture: write-back preserves these bits if
    # present; IF is forced; RF/ID/NT/IOPL are lost (not checked by fixtures).
    probe_flags = saved_flags | (1 << 8) | (1 << 10) | (1 << 18) | (1 << 16)
    assert ((probe_flags & MASK) | 0x202) == probe_flags & ~(1 << 16)
    # Linux ucontext fields relative to the handler's %rdx; PS5 does not
    # construct the Linux frame (signal.c does). #UD is native T_PRIVINFLT=1.
    context = {'sp': (160, 0x7000), 'ip': (168, 0x400abc),
               'err': (192, 0), 'trapno': (200, 6), 'sigmask': (296, 0x800)}
    assert [offset for offset, _ in context.values()] == [160, 168, 192, 200, 296]
    assert context['trapno'][1] == 6 and context['err'][1] == 0
    print('PASS PS5 entry CF=0 -> timer checks 47/50/51 fail; VM CF=1 passes; '
          'Linux signal-frame offsets/trap input modeled')


if __name__ == '__main__':
    main()
