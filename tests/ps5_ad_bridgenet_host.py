#!/usr/bin/env python3
"""Host test of core/target/ps5/ps5_ad_bridgenet.c (package bridgenet): builds it with tests/ps5_ad_bridgenet_host.c, runs it, then mutation-checks the test.

  baseline   gcc -O1 -std=gnu11 -Wall -Wextra -Werror, runs the scripted model of the Sony entries (exit 0 required).
  blob flags the adapter alone compiles with the blob's freestanding flags (-ffreestanding -fno-builtin -mno-sse ... -fPIC) and leaves only lkl_printf undefined.
  doc        every raw offset of the header appears in docs/ps5_ad/bridgenet.md.
  image      when ~/ps5_kernel/kernel_1060.bin is readable (read-only): every raw entry starts like a function, the sysent slots of readv / writev / socketpair
             lead to the syscall bodies the document analyses, the cited call sites call the entries the adapters call, the socket fileops table holds CFI thunks.
  mutation   each deliberate break of the adapter must make the test fail (a surviving mutant fails this script).
Usage: python3 tests/ps5_ad_bridgenet_host.py [--no-mutation]
"""
import os
from pathlib import Path
import re
import struct
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[1]
CC = os.environ.get('CORE_CC', 'gcc')
INC = ['-I' + str(ROOT / d) for d in ('core/include', 'core/entry', 'core/host', 'core/target/ps5', 'kernel/arch/lkl/include')]
FLAGS = ['-O1', '-std=gnu11', '-Wall', '-Wextra', '-Werror', '-DPS5_HOST_TEST=1', '-DLKL_TARGET_PS5=1', *INC]
BLOB = ['-O2', '-std=gnu11', '-ffreestanding', '-fno-builtin', '-fno-tree-loop-distribute-patterns', '-fno-stack-protector', '-fvisibility=hidden', '-fPIC',
        '-mno-red-zone', '-mno-mmx', '-mno-sse', '-mno-sse2', '-mno-avx', '-msoft-float', '-fno-asynchronous-unwind-tables', '-Wall', '-Wextra', '-Werror',
        '-DLKL_TARGET_PS5=1', *INC]
SRC = ROOT / 'core/target/ps5/ps5_ad_bridgenet.c'
HDR = ROOT / 'core/target/ps5/ps5_ad_bridgenet.h'
TEST = ROOT / 'tests/ps5_ad_bridgenet_host.c'
DOC = ROOT / 'docs/ps5_ad/bridgenet.md'
KERNEL = Path.home() / 'ps5_kernel/kernel_1060.bin'
KBASE = 0xffffffff9bc50000

# (name, old text, new text[, file]): each must make the host test fail.
MUTANTS = [
    ('readv looks the file up for writing', 'e = raw.fget(td, fd, &fp, FGET_READ);', 'e = raw.fget(td, fd, &fp, FGET_WRITE);'),
    ('writev looks the file up for reading', 'e = raw.fget(td, fd, &fp, FGET_WRITE);', 'e = raw.fget(td, fd, &fp, FGET_READ);'),
    ('readv uses offset 0', 'e = raw.dofileread(td, fd, fp, uio, -1, 0);', 'e = raw.dofileread(td, fd, fp, uio, 0, 0);'),
    ('readv passes flags 1', 'e = raw.dofileread(td, fd, fp, uio, -1, 0);', 'e = raw.dofileread(td, fd, fp, uio, -1, 1);'),
    ('writev uses offset 0', 'e = raw.dofilewrite(td, fd, fp, uio, -1, 0);', 'e = raw.dofilewrite(td, fd, fp, uio, 0, 0);'),
    ('writev passes flags 1', 'e = raw.dofilewrite(td, fd, fp, uio, -1, 0);', 'e = raw.dofilewrite(td, fd, fp, uio, -1, 1);'),
    ('writev calls the read dispatcher', 'e = raw.dofilewrite(td, fd, fp, uio, -1, 0);', 'e = raw.dofileread(td, fd, fp, uio, -1, 0);'),
    ('readv leaks the file', '    e = raw.dofileread(td, fd, fp, uio, -1, 0);\n    file_drop(td, fp);', '    e = raw.dofileread(td, fd, fp, uio, -1, 0);'),
    ('writev leaks the file', '    e = raw.dofilewrite(td, fd, fp, uio, -1, 0);\n    file_drop(td, fp);', '    e = raw.dofilewrite(td, fd, fp, uio, -1, 0);'),
    ('drop runs the destructor on a non-last reference', '__ATOMIC_SEQ_CST) == 1)', '__ATOMIC_SEQ_CST) >= 1)'),
    ('drop never runs the destructor', '__ATOMIC_SEQ_CST) == 1)', '__ATOMIC_SEQ_CST) == 99)'),
    ('readv without the NULL uio guard', 'if (uio == 0)\n        return E_INVAL;                 /* the dispatcher stores through it first (dis 0x513a21) */', 'if (0)\n        return E_INVAL;'),
    ('writev without the NULL uio guard', 'if (uio == 0)\n        return E_INVAL;                 /* the dispatcher stores through it first (dis 0x51405f) */', 'if (0)\n        return E_INVAL;'),
    ('socketpair does not pass O_CLOEXEC', 'int oflag = (t & SOCK_CLOEXEC_BIT) != 0 ? O_CLOEXEC_FLAG : 0;', 'int oflag = 0;'),
    ('socketpair always passes O_CLOEXEC', 'int oflag = (t & SOCK_CLOEXEC_BIT) != 0 ? O_CLOEXEC_FLAG : 0;', 'int oflag = O_CLOEXEC_FLAG;'),
    ('socketpair passes the type flags to socreate', 'int st = (int)(t & ~(SOCK_CLOEXEC_BIT | SOCK_NONBLOCK_BIT));', 'int st = (int)t;'),
    ('socketpair strips only CLOEXEC', 'int st = (int)(t & ~(SOCK_CLOEXEC_BIT | SOCK_NONBLOCK_BIT));', 'int st = (int)(t & ~SOCK_CLOEXEC_BIT);'),
    ('socketpair non-blocking file flag', '#define FFLAG_NONBLOCK     4 ', '#define FFLAG_NONBLOCK     2 '),
    ('socketpair read/write file flags', '#define FFLAG_RW           3 ', '#define FFLAG_RW           1 '),
    ('socketpair falloc tag', '#define FALLOC_TAG         0xb ', '#define FALLOC_TAG         0x6 '),
    ('socketpair file type', '#define DTYPE_UNIX         0xf ', '#define DTYPE_UNIX         0x2 '),
    ('socketpair accepts other domains', 'if (domain != AF_UNIX_DOMAIN) {', 'if (0) {'),
    ('socketpair without the rsv guard', 'if (rsv == 0)\n        return E_FAULT;', 'if (0)\n        return E_FAULT;'),
    ('socketpair without credentials', 'cred = *(void *volatile *)((char *)td + TD_UCRED);', 'cred = 0;'),
    ('socketpair td_ucred offset', '#define TD_UCRED     0x140 ', '#define TD_UCRED     0x138 '),
    ('socketpair drops the protocol', 'e = raw.socreate(domain, &so1, st, protocol, cred, td);', 'e = raw.socreate(domain, &so1, st, 0, cred, td);'),
    ('socketpair writes rsv before success', 'cred = *(void *volatile *)((char *)td + TD_UCRED);', 'cred = *(void *volatile *)((char *)td + TD_UCRED);\n    rsv[0] = 0;'),
    ('second socreate failure leaks the first socket', '    if (e != 0) {\n        (void)raw.soclose(so1);\n        return e;\n    }', '    if (e != 0) {\n        return e;\n    }'),
    ('falloc failure leaks the first socket', '    (void)raw.soclose(so2);\n    (void)raw.soclose(so1);\n    return e;\n}', '    (void)raw.soclose(so2);\n    return e;\n}'),
    ('falloc failure leaks the second socket', '    (void)raw.soclose(so2);\n    (void)raw.soclose(so1);\n    return e;\n}', '    (void)raw.soclose(so1);\n    return e;\n}'),
    ('unwind keeps the first descriptor', 'close_file1:\n    (void)raw.fdclose(td, fp1, fd1);\n    file_drop(td, fp1);', 'close_file1:\n    file_drop(td, fp1);'),
    ('unwind keeps the first file reference', 'close_file1:\n    (void)raw.fdclose(td, fp1, fd1);\n    file_drop(td, fp1);', 'close_file1:\n    (void)raw.fdclose(td, fp1, fd1);'),
    ('connect failure keeps the second file', '        (void)raw.fdclose(td, fp2, fd2);\n        file_drop(td, fp2);\n        goto close_file1;', '        goto close_file1;'),
    ('connect failure keeps the second file reference', '        (void)raw.fdclose(td, fp2, fd2);\n        file_drop(td, fp2);\n        goto close_file1;', '        (void)raw.fdclose(td, fp2, fd2);\n        goto close_file1;'),
    ('connect order', 'e = raw.soconnect2(so1, so2);', 'e = raw.soconnect2(so2, so1);'),
    ('datagram pair is not connected back', 'e = raw.soconnect2(so2, so1);', 'e = 0;'),
    ('datagram reverse connect order', 'e = raw.soconnect2(so2, so1);', 'e = raw.soconnect2(so1, so2);'),
    ('datagram test lost', 'if (st == SOCK_DGRAM_TYPE) {', 'if (0) {'),
    ('stream credential copy skipped', 'raw.unp_peercred(td, unp1, unp2, unp1);', '(void)unp1; (void)unp2;'),
    ('credential copy argument order', 'raw.unp_peercred(td, unp1, unp2, unp1);', 'raw.unp_peercred(td, unp2, unp1, unp1);'),
    ('credential copy gate bit', '#define PR_CONNREQUIRED    4 ', '#define PR_CONNREQUIRED    8 '),
    ('f_data not stored after falloc', '*(void *volatile *)((char *)fp1 + FILE_DATA) = so1;', '(void)so1;'),
    ('finit of the first file gets the second socket', 'raw.finit(fp1, fflag, DTYPE_UNIX, so1, (void *)raw.socketops);', 'raw.finit(fp1, fflag, DTYPE_UNIX, so2, (void *)raw.socketops);'),
    ('finit without the socket ops', 'raw.finit(fp2, fflag, DTYPE_UNIX, so2, (void *)raw.socketops);', 'raw.finit(fp2, fflag, DTYPE_UNIX, so2, (void *)0);'),
    ('FIONBIO skipped', '    if (nb) {\n        e = raw.kern_ioctl(td, fd1, FIONBIO_COM, &one);', '    if (0) {\n        e = raw.kern_ioctl(td, fd1, FIONBIO_COM, &one);'),
    ('FIONBIO on the first descriptor only', '        if (e == 0)\n            e = raw.kern_ioctl(td, fd2, FIONBIO_COM, &one);', '        (void)fd2;'),
    ('FIONBIO value 0', 'int fd1 = -1, fd2 = -1, e, one = 1;', 'int fd1 = -1, fd2 = -1, e, one = 0;'),
    ('FIONBIO command', '#define FIONBIO_COM        0x8004667eul', '#define FIONBIO_COM        0x8004667dul'),
    ('caller references not dropped', '    file_drop(td, fp1);\n    file_drop(td, fp2);\n    if (e != 0) {', '    if (e != 0) {'),
    ('FIONBIO failure keeps the descriptors', '        (void)raw.kern_close(td, fd1);\n        (void)raw.kern_close(td, fd2);', '        (void)fd1;'),
    ('rsv order', '    rsv[0] = fd1;\n    rsv[1] = fd2;', '    rsv[0] = fd2;\n    rsv[1] = fd1;'),
    ('m_get2 argument order', 'return raw.m_get2(size, how, type, flags);', 'return raw.m_get2(size, flags, type, how);'),
    ('m_get2 size', 'return raw.m_get2(size, how, type, flags);', 'return raw.m_get2(size + 8, how, type, flags);'),
    ('install skips readv', 'U64(imp->kern_readv) = (ps5_u64)ps5_ki_kern_readv;', '(void)imp;'),
    ('install skips m_get2', 'U64(imp->m_get2) = (ps5_u64)ps5_ki_m_get2;', '(void)imp;'),
    ('bind offset dofileread', '#define PS5_BRIDGENET_RAW_DOFILEREAD  0x513a10ull', '#define PS5_BRIDGENET_RAW_DOFILEREAD  0x513a20ull', HDR),
    ('bind offset dofilewrite', '#define PS5_BRIDGENET_RAW_DOFILEWRITE 0x514030ull', '#define PS5_BRIDGENET_RAW_DOFILEWRITE 0x514040ull', HDR),
    ('bind offset falloc', '#define PS5_BRIDGENET_RAW_FALLOC      0x7482b0ull', '#define PS5_BRIDGENET_RAW_FALLOC      0x7482c0ull', HDR),
    ('bind offset socketops', '#define PS5_BRIDGENET_SOCKETOPS       0x1a96688ull', '#define PS5_BRIDGENET_SOCKETOPS       0x1a96690ull', HDR),
    ('bind offset m_get2', '#define PS5_BRIDGENET_RAW_M_GET2      0x4683d0ull', '#define PS5_BRIDGENET_RAW_M_GET2      0x4683e0ull', HDR),
    ('bind offset finit', '#define PS5_BRIDGENET_RAW_FINIT       0x749730ull', '#define PS5_BRIDGENET_RAW_FINIT       0x749740ull', HDR),
]

# (call-site raw offset, called raw entry): the sites the adapters' comments cite
CALLS = [
    (0x51398b, 0x7498b0), (0x5139ae, 0x513a10), (0x513fab, 0x7498d0), (0x513fce, 0x514030),
    (0x5576dd, 0x52e500), (0x557700, 0x52e500), (0x557723, 0x7482b0), (0x557753, 0x7482b0), (0x5577ed, 0x52ffa0), (0x557842, 0x52ffa0),
    (0x55786e, 0x98e3b0), (0x557890, 0x749730), (0x5578a7, 0x749730), (0x557768, 0x749440), (0x557807, 0x749440), (0x55779a, 0x52f6f0),
    (0x557787, 0x746b00), (0x55782a, 0x746b00), (0x5579c5, 0x7476a0), (0x5579d0, 0x7476a0), (0x5579ae, 0x28e420), (0x557bb6, 0x4683d0),
]
SYSENT = 0xe64bd0
SYSCALLS = {120: 0x513920, 121: 0x513f40, 135: 0x557650}


def run(cmd, **kw):
    return subprocess.run(cmd, capture_output=True, text=True, **kw)


def build_and_run(tmp, src_text, hdr_text, name):
    """Build the test over (possibly mutated) copies of the adapter; returns (build_ok, run_rc, output)."""
    d = tmp / name
    d.mkdir()
    (d / 'ps5_ad_bridgenet.c').write_text(src_text)
    (d / 'ps5_ad_bridgenet.h').write_text(hdr_text)
    exe = d / 'test'
    cmd = [CC, '-I' + str(d), *FLAGS, str(d / 'ps5_ad_bridgenet.c'), str(TEST), '-o', str(exe)]
    b = run(cmd)
    if b.returncode:
        return False, None, b.stderr
    r = run([str(exe)])
    return True, r.returncode, r.stdout + r.stderr


def check_blob(tmp):
    obj = tmp / 'blob.o'
    b = run([CC, *BLOB, '-c', str(SRC), '-o', str(obj)])
    if b.returncode:
        return ['blob-flag build failed: ' + b.stderr]
    nm = run(['nm', '-u', str(obj)]).stdout.split()
    undefined = [x for x in nm if x not in ('U',)]
    return [] if undefined == ['lkl_printf'] else ['undefined symbols in the blob build: %s' % undefined]


def check_doc():
    errs = []
    doc = DOC.read_text() if DOC.exists() else ''
    for name, off in re.findall(r'#define\s+(PS5_BRIDGENET_(?:RAW_\w+|SOCKETOPS))\s+(0x[0-9a-f]+)ull', HDR.read_text()):
        if off.lower() not in doc.lower():
            errs.append('%s %s not in docs/ps5_ad/bridgenet.md' % (name, off))
    return errs


def check_image():
    if not KERNEL.exists():
        return [], 'skipped (no kernel image)'
    errs = []
    img = KERNEL.read_bytes()
    n = 0
    for name, off in re.findall(r'#define\s+(PS5_BRIDGENET_RAW_\w+)\s+(0x[0-9a-f]+)ull', HDR.read_text()):
        o = int(off, 16)
        head = img[o:o + 4]
        # push rbp; mov rbp,rsp | mov rax,[rdi+0x28] (soconnect2)
        if not (head == bytes.fromhex('554889e5') or head == bytes.fromhex('488b4728')):
            errs.append('%s at %s does not start like a function: %s' % (name, off, head.hex()))
        n += 1
    for site, target in CALLS:
        if img[site] != 0xe8:
            errs.append('call site 0x%x is not a call' % site)
            continue
        rel, = struct.unpack('<i', img[site + 1:site + 5])
        if site + 5 + rel != target:
            errs.append('call at 0x%x goes to 0x%x, not 0x%x' % (site, site + 5 + rel, target))
        n += 1
    for nr, body in SYSCALLS.items():
        call, = struct.unpack('<Q', img[SYSENT + 0x30 * nr + 8:SYSENT + 0x30 * nr + 16])
        thunk = call - KBASE
        if img[thunk] != 0xe9:
            errs.append('sysent %d slot 0x%x is not a thunk' % (nr, thunk))
            continue
        rel, = struct.unpack('<i', img[thunk + 1:thunk + 5])
        if thunk + 5 + rel != body:
            errs.append('sysent %d leads to 0x%x, not the analysed body 0x%x' % (nr, thunk + 5 + rel, body))
        n += 1
    # fget_read / fget_write wrappers: mov rdx,rcx; mov ecx,1|2; pop rbp; jmp 0x749750
    for w, mode in ((0x7498b0, 1), (0x7498d0, 2)):
        if img[w + 4:w + 7] != bytes.fromhex('4889ca') or img[w + 7:w + 12] != bytes([0xb9, mode, 0, 0, 0]) or img[w + 13] != 0xe9:
            errs.append('fget wrapper 0x%x is not mode %d' % (w, mode))
        else:
            rel, = struct.unpack('<i', img[w + 14:w + 18])
            if w + 18 + rel != 0x749750:
                errs.append('fget wrapper 0x%x does not jump to 0x749750' % w)
        n += 1
    # the socket fileops table: eleven CFI thunks (`e9 rel32`), slot 1 = the write op the SO_NOSIGPIPE claim is about
    ops = 0x1a96688
    for i in range(11):
        v, = struct.unpack('<Q', img[ops + 8 * i:ops + 8 * i + 8])
        t = v - KBASE
        if not (0 < t < 0x1000000 and img[t] == 0xe9):
            errs.append('socketops slot %d is not a thunk' % i)
    n += 11
    # the file allocator's initial f_ops (0x748438) and fget's bad-file test (0x749fb) name the same table
    if 0x74843f + struct.unpack('<i', img[0x74843b:0x74843f])[0] != 0x749802 + struct.unpack('<i', img[0x7497fe:0x749802])[0]:
        errs.append('allocator f_ops and fget bad-file table differ')
    return errs, 'checked %d facts' % n


def main():
    mutate = '--no-mutation' not in sys.argv[1:]
    src = SRC.read_text()
    hdr = HDR.read_text()
    errors = []
    with tempfile.TemporaryDirectory() as t:
        tmp = Path(t)
        ok, rc, out = build_and_run(tmp, src, hdr, 'base')
        print(out.strip())
        if not ok or rc != 0:
            errors.append('baseline failed (build_ok=%s rc=%s)' % (ok, rc))
        errors += check_blob(tmp)
        errors += check_doc()
        ierr, note = check_image()
        errors += ierr
        print('image cross-check: ' + note)
        if mutate and not errors:
            survived = []
            for i, m in enumerate(MUTANTS):
                name, old, new = m[0], m[1], m[2]
                target = m[3] if len(m) > 3 else SRC
                text = target.read_text()
                if text.count(old) != 1:
                    errors.append('mutant %r: pattern occurs %d times' % (name, text.count(old)))
                    continue
                mutated = text.replace(old, new)
                if target == HDR:
                    ms, mh = src, mutated
                else:
                    ms, mh = mutated, hdr
                ok, rc, out = build_and_run(tmp, ms, mh, 'm%d' % i)
                killed = ok and rc != 0          # a mutant that merely fails to compile proves nothing about the test
                print('mutant %-58s %s' % (name, 'killed' if killed else ('BUILD ERROR' if not ok else 'SURVIVED')))
                if not killed:
                    survived.append(name)
            if survived:
                errors.append('surviving mutants: %s' % survived)
            else:
                print('%d/%d mutants killed' % (len(MUTANTS), len(MUTANTS)))
    for e in errors:
        print('ERROR: ' + e)
    print('PASS' if not errors else 'FAIL')
    return 1 if errors else 0


if __name__ == '__main__':
    sys.exit(main())
