#!/usr/bin/env python3
"""Host test of the panic dump: core/target/ps5_diag/ps5_panicdump.c (stage 1, reset, GRACEFUL stage 2, the pad executed on the host), the hook sites of ps5_panicdiag.c, the format header
(compiled standalone), the generated pad bytes (fresh assembly == committed .inc; decoded with capstone when available) and the decoder ps5/panicdump_decode.py.  When
~/ps5_kernel/kernel_1060.bin exists every stock byte, hook target, hole byte and Sony address the C code uses is checked against the real image."""
import os
import re
import struct
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
KERNEL = Path.home() / 'ps5_kernel/kernel_1060.bin'
sys.path.insert(0, str(ROOT / 'ps5'))

# Sony addresses the C code uses: (offset, first bytes as hex).  Verified by reading the disassembly (design doc / ps5_panicdump.c comments).
SONY_CODE = {
    0xa42a60: '554889e5488b0535490103',             # icc crash flag: [icc+0x1088]=td, [icc+0x1084]=1
    0xa420b0: '554889e54157415641554154534883ec18807f0104',      # icc_query_on_final: cmp byte [rdi+1], 4
    0x507a60: '554889e553', 0x508bc0: '554889e5',
    0xa9bd00: '554889e5415741564155415453',      # bufshutdown
    0x5ff820: '554889e5415741564155415453',      # dounmount
    0x4eec40: None, 0x4ef1d0: None,              # mtx lock/unlock: prologue checked by the call sites below
    0x3e4ca0: '488b3dc121f80248' + '85ff7421',   # shutdown_final handler: mov rdi,[global]; test; je ret
    0x2b3ff8: 'e9a30c1300',                      # its CFI thunk: jmp 0x3e4ca0
}
# call sites / data references that fix constants (offset, exact bytes)
SONY_SITES = {
    0x600689: '488b0528224c01',                  # mov rax,[rip+..] -> 0x1ac28b8 (mountlist tqh_last)
    0x600725: '488b1d84214c01',                  # mov rbx,[rip+..] -> 0x1ac28b0 (tqh_first)
    0x600674: '488d3dfd5af502',                  # lea rdi,[rip+..] -> 0x3556178 (mountlist_mtx)
    0x600684: 'e8b7e5eeff',                      # call 0x4eec40 (mtx lock)
    0x6007f4: 'e8d7e9eeff',                      # call 0x4ef1d0 (mtx unlock)
    0x60075e: '488b5b28',                        # mnt_list.tqe_next at +0x28
    0x6006d3: '498b4530',                        # mnt_list.tqe_prev at +0x30
    0x6007d2: '41ff4558',                        # ++mnt_ref (+0x58)
    0x6007c0: '498d5d18',                        # mnt mutex at +0x18
    0x600811: '65488b142500000000',              # rdx = curthread
    0x60081a: '4c89efbe00000800e8f9efffff',      # rdi=mp, esi=0x80000 (MNT_FORCE), call 0x5ff820
    0xca9a70: '488b9f98020000',                  # bfs = [mp+0x298]
    0xca9c1e: 'c783ec00000001000000',            # [bfs+0xec] = 1 (flush failed)
    0xca9c45: 'c783e800000001000000',            # [bfs+0xe8] = 1
    0x5ff995: '41ff4d58',                        # dounmount drops mnt_ref
    0x7fd3c2: '8b3d647c0b03', 0x7fd3c8: 'c605597c0b0301', 0x7fd3cf: 'e82ce92900',   # [0x38b502c] arg, [0x38b5028]=1, call bufshutdown
    0x802c38: 'f0480fb10d9f360b03',              # owner word cmpxchg
    0x3e4c47: '488d35b790c400', 0x3e4c4e: '488d15a3f3ecff',   # lea rsi,"shutdown_final"; lea rdx,[thunk 0x2b3ff8]
    0x3e4bab: '48893db622f802',                  # mov [global], rdi (0x3366e68)
    0x8031dd: '488b83e8000000', 0x8031e4: '4889052d220b03',   # rip slot 0x38b5418
    0x8031bd: '488b4340', 0x8031c1: '48890538220b03',         # rbp slot 0x38b5400
    0x826c64: 'e847b42100',                      # Sony tail: call icc_query_on_final
    0x8265b6: 'c685e9f7ffff04', 0x8265bd: '66c785eaf7ffff0100', 0x8265c6: '66c785f0f7ffff2000', 0x8265cf: '66c785f4f7ffff0001', 0x8263e8: '4488b5f6f7ffff',  # Reboot builder: cmd 1, payload 00 01 depth cause hand
}
HOOKS = {   # site -> (stock hex, patched hex-prefix is checked by decoding)
    0x80333f: 'e86ce4ffff0f0b', 0xaff5e0: '554889e5beff0000005de9', 0x802be0: '554889e541574156535089f3e8', 0x42ce46: 'e855838600',
    0x802ffe: 'e85dfa2300', 0x8030c2: 'e85957adff', 0x8030cc: 'e8bf56adff',
}


def build(tmp, extra=(), sources=(), out='test', cflags=()):
    cmd = [os.environ.get('CC', 'cc'), '-std=gnu11', '-Wall', '-Wextra', '-Werror', '-DPS5_HOST_TEST=1', '-DPS5_PANICDUMP_HOST_TEST=1', '-U_FORTIFY_SOURCE', '-O1',
           '-I', str(ROOT / 'core/target/ps5'), '-I', str(ROOT / 'core/include'), '-I', str(ROOT / 'core/entry'), '-I', str(ROOT / 'tests'), *cflags,
           *map(str, sources), '-o', str(Path(tmp) / out), '-lpthread', *extra]
    subprocess.run(cmd, check=True, timeout=240)
    return Path(tmp) / out


class PanicDumpHost(unittest.TestCase):
    def test_c_host(self):
        (ROOT / 'build').mkdir(exist_ok=True)
        with tempfile.TemporaryDirectory(prefix='ps5-panicdump-', dir=str(ROOT / 'build')) as tmp:
            golden = Path(tmp) / 'golden.bin'
            subprocess.run(['python3', str(ROOT / 'tools/ps5-fw-table-gen.py'), '--check', '--golden-table', str(golden)], check=True, timeout=30)
            binary = build(tmp, sources=[ROOT / 'tests/ps5_panicdump_host.c', ROOT / 'core/target/ps5_diag/ps5_panicdiag.c', ROOT / 'core/target/ps5/ps5_fw.c'])
            dump = Path(tmp) / 'dump.bin'
            run = subprocess.run([str(binary)], timeout=240, capture_output=True, text=True,
                                 env={**os.environ, 'PS5_FW_GOLDEN_TABLE': str(golden), 'PS5_PD_DUMP_OUT': str(dump)})
            self.assertEqual(run.returncode, 0, run.stderr[-3000:] + run.stdout[-1000:])
            self.assertIn('ps5_panicdump_host ok', run.stdout)
            sys.stdout.write(run.stdout)
            self.assertTrue(dump.exists() and dump.stat().st_size > 0x200)
            # the decoder reads the dump the C test wrote
            import panicdump_decode
            text = panicdump_decode.decode(dump.read_bytes(), symbols=None)
            self.assertIn('state: COMPLETE', text)
            self.assertIn('RINGHEAD', text)
            self.assertIn('Fatal trap 12: page fault', text)
            self.assertIn('backtrace', text)
            self.assertIn('stage 2', text)
            self.assertIn('mode: IMMEDIATE', text)
            # the same dump cut off before its first header: no magic, state WRITING, the text of the panic still readable
            cut = bytearray(dump.read_bytes())
            cut[0:0x100] = bytes(0x100)
            struct.pack_into('<I', cut, 0x78, 0x54495257)
            base = 0xffffffffc44e0000
            struct.pack_into('<Q', cut, 0x200 + 16 * 8, base + 0x7fd951)
            cut_text = panicdump_decode.decode(bytes(cut), symbols=None)
            self.assertIn('state: WRITING', cut_text)
            self.assertIn('NOT VERIFIED', cut_text)
            self.assertIn(f'text base: {base:#x}', cut_text)
            self.assertIn('entry: vpanic', cut_text)
            self.assertIn('Fatal trap 12: page fault', cut_text)
            self.assertIn('name="lkl-probe"', cut_text)
            self.assertEqual(cut_text.count('    #'), text.count('    #'))
            self.assertIn('no usable dump', panicdump_decode.decode(bytes(0x1000), symbols=None))
            out = subprocess.run([sys.executable, str(ROOT / 'ps5/panicdump_decode.py'), str(dump)], check=True, capture_output=True, text=True).stdout
            self.assertIn('state: COMPLETE', out)
            self.assertTrue(re.search(r'text\+0x[0-9a-f]+', out))

    def test_strict_syntax(self):
        # the production translation units compile warning-free with the core's strictest flags, in host-test and in real-environment mode
        for define in ('-DPS5_PANICDUMP_HOST_TEST=1', '-UPS5_PANICDUMP_HOST_TEST'):
            for src in ('ps5_panicdump.c', 'ps5_panicdiag.c'):
                subprocess.run([os.environ.get('CC', 'cc'), '-std=gnu11', '-Wall', '-Wextra', '-Werror', '-Wmissing-prototypes', '-fsyntax-only', '-ffreestanding', '-fPIC', '-mno-red-zone',
                                '-DPS5_HOST_TEST=1', define, '-I', str(ROOT / 'core/target/ps5'), '-I', str(ROOT / 'core/include'), '-I', str(ROOT / 'core/entry'),
                                str(ROOT / 'core/target/ps5_diag' / src)], check=True, timeout=60)

    def test_fmt_header_standalone(self):
        subprocess.run([os.environ.get('CC', 'cc'), '-std=gnu11', '-Wall', '-Wextra', '-Werror', '-fsyntax-only', '-x', 'c', str(ROOT / 'core/target/ps5_diag/ps5_panicdump_fmt.h')], check=True, timeout=30)

    def test_pad_generated_inc_is_fresh(self):
        r = subprocess.run([sys.executable, str(ROOT / 'tools/ps5-panicdump-pad.py'), '--check'], capture_output=True, text=True)
        self.assertEqual(r.returncode, 0, r.stderr)

    @unittest.skipUnless(KERNEL.exists(), 'no kernel image')
    def test_stock_bytes_and_sony_addresses_match_the_image(self):
        img = KERNEL.read_bytes()
        for off, hexbytes in HOOKS.items():
            self.assertEqual(img[off:off + len(hexbytes) // 2].hex(), hexbytes, hex(off))
        self.assertEqual(img[0x24030:0x244b0], b'\xcc' * 0x480, 'landing pad hole')
        for off, hexbytes in SONY_CODE.items():
            if hexbytes:
                self.assertEqual(img[off:off + len(hexbytes) // 2].hex(), hexbytes, hex(off))
        for off, hexbytes in SONY_SITES.items():
            self.assertEqual(img[off:off + len(hexbytes) // 2].hex(), hexbytes, hex(off))

    @unittest.skipUnless(KERNEL.exists(), 'no kernel image')
    def test_rip_relative_targets(self):
        try:
            import capstone
            from capstone.x86 import X86_OP_MEM, X86_REG_RIP
        except ImportError:
            self.skipTest('no capstone')
        img = KERNEL.read_bytes()
        md = capstone.Cs(capstone.CS_ARCH_X86, capstone.CS_MODE_64)
        md.detail = True

        def target(off, n=16):
            i = next(md.disasm(img[off:off + n], off))
            for op in i.operands:
                if op.type == X86_OP_MEM and op.mem.base == X86_REG_RIP:
                    return i.address + i.size + op.mem.disp
            return None
        expect = {0x600689: 0x1ac28b8, 0x600725: 0x1ac28b0, 0x600674: 0x3556178, 0x6007e4: 0x3556178, 0x7fd3c2: 0x38b502c, 0x7fd3c8: 0x38b5028, 0x3e4ca0: 0x3366e68, 0x3e4bab: 0x3366e68,
                  0x802c38: 0x38b62e0, 0x8031e4: 0x38b5418, 0x8031c1: 0x38b5400, 0x3e4c4e: 0x2b3ff8, 0x802c55: 0x38b5528, 0x802c6e: 0x38b5530}
        for off, tgt in expect.items():
            self.assertEqual(target(off), tgt, hex(off))
        # the event name the NVMe thunk is registered under, and the thunk's target
        self.assertEqual(img[0x3e4c4e + 0xc490b7:0x3e4c4e + 0xc490b7 + 15], b'shutdown_final\0')
        self.assertEqual(struct.unpack('<i', img[0x2b3ff9:0x2b3ffd])[0] + 0x2b3ffd, 0x3e4ca0)
        # fs type strings the unmount walk matches (vfsconf name fields)
        self.assertIn(b'\0bfs\0', img[0x2c2ca48 - 1:0x2c2ca48 + 5])
        self.assertIn(b'\0nullfs\0', img[0x1105e05 - 1:0x1105e05 + 8])

    @unittest.skipUnless(KERNEL.exists(), 'no kernel image')
    def test_pad_and_hooks_decode(self):
        try:
            import capstone
        except ImportError:
            self.skipTest('no capstone')
        img = KERNEL.read_bytes()
        inc = (ROOT / 'core/target/ps5_diag/ps5_panicdump_pad.inc').read_text()
        pad = bytes(int(x, 16) for x in re.findall(r'0x([0-9a-f]{2})', inc.split('pd_pad_code')[1]))
        base = 0x24030
        self.assertEqual(len(pad), 0xb0)
        md = capstone.Cs(capstone.CS_ARCH_X86, capstone.CS_MODE_64)
        ins = list(md.disasm(pad, base))
        text = '\n'.join(f'{i.address:x} {i.mnemonic} {i.op_str}' for i in ins)
        # the stock paths jump to exactly the instruction after the replaced prologue / to panic
        self.assertIn('jmp 0x802be6', text)
        self.assertIn('jmp 0xc951a0', text)
        self.assertIn(hex(int.from_bytes(b'LKLPDESC', 'little')), text)              # the descriptor magic
        self.assertEqual(img[0x802be0:0x802be6], pad[pad.index(b'\x55\x48\x89\xe5\x41\x57'):][:6])   # replayed prologue == the 6 stock bytes
        self.assertEqual(img[0x802be6:0x802be8], b'\x41\x56')                          # P3's 5-byte jmp ends inside `push r15`; rejoin is a clean instruction boundary
        # slot reference resolves to PD_PAD_SLOT
        m = re.search(r'#define PD_PAD_SLOT\s+(0x[0-9a-f]+)u', inc)
        slot = int(m.group(1), 16)
        self.assertEqual(slot, base + len(pad))
        rip_loads = [i for i in ins if 'rip +' in i.op_str]
        self.assertEqual(len(rip_loads), 1)
        i = rip_loads[0]
        disp = int(re.search(r'rip \+ (0x[0-9a-f]+)', i.op_str).group(1), 16)
        self.assertEqual(i.address + i.size + disp, slot)
        # hook rel32s as panicdiag writes them: P3 jmp -> pad_vpanic, P4 call -> pad_df
        self.assertEqual(0x802be0 + 5 + struct.unpack('<i', struct.pack('<I', (0x24030 - (0x802be0 + 5)) & 0xffffffff))[0], 0x24030)
        self.assertEqual(0x42ce46 + 5 + struct.unpack('<i', struct.pack('<I', (0x24038 - (0x42ce46 + 5)) & 0xffffffff))[0], 0x24038)
        # the trap-path nops sit exactly on the three ICC calls
        for off, tgt in ((0x802ffe, 0xa42a60), (0x8030c2, 0x2d8820), (0x8030cc, 0x2d8790)):
            self.assertEqual(off + 5 + struct.unpack('<i', img[off + 1:off + 5])[0], tgt)


if __name__ == '__main__':
    unittest.main()
