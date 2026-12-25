#!/usr/bin/env python3
"""Host test of core/target/ps5/ps5_ad_fdnet.c (package fdnet): builds it with tests/ps5_ad_fdnet_host.c, runs it, then mutation-checks the test.

  baseline   gcc -O1 -std=gnu11 -Wall -Wextra -Werror, runs the scripted model of the Sony entries (exit 0 required).
  blob flags the adapter alone compiles with the blob's freestanding flags (-ffreestanding -fno-builtin -mno-sse ... -fPIC) and leaves only lkl_printf and ps5_cfi_thunk (the upcall route's thunk) undefined.
  doc        every raw offset of the header appears in docs/ps5_ad/fdnet.md.
  image      when ~/ps5_kernel/kernel_1060.bin is readable (read-only), every raw entry starts like a function, the upcall table ends in the ud2 the survey cites, and the upcall route's thunk/landing are what the core's spec says.
  mutation   each deliberate break of the adapter must make the test fail (a surviving mutant fails this script).
Usage: python3 tests/ps5_ad_fdnet_host.py [--no-mutation]
"""
import os
import json
from pathlib import Path
import re
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[1]
CC = os.environ.get('CORE_CC', 'gcc')
INC = ['-I' + str(ROOT / d) for d in ('core/include', 'core/entry', 'core/host', 'core/dev', 'core/net', 'core/target/ps5', 'kernel/arch/lkl/include')]
FLAGS = ['-O1', '-std=gnu11', '-fno-stack-protector', '-Wall', '-Wextra', '-Werror', '-DPS5_HOST_TEST=1', '-DLKL_TARGET_PS5=1', '-DLKL_DEV_TEST', *INC]    # LKL_DEV_TEST: dev_blk_file.c's test hooks (the model checks exact host-call shapes, so it turns the sub-block read cache off)
BLOB = ['-O2', '-std=gnu11', '-ffreestanding', '-fno-builtin', '-fno-tree-loop-distribute-patterns', '-fno-stack-protector', '-fvisibility=hidden', '-fPIC',
        '-mno-red-zone', '-mno-mmx', '-mno-sse', '-mno-sse2', '-mno-avx', '-msoft-float', '-fno-asynchronous-unwind-tables', '-Wall', '-Wextra', '-Werror',
        '-DLKL_TARGET_PS5=1', *INC]
SRC = ROOT / 'core/target/ps5/ps5_ad_fdnet.c'
HDR = ROOT / 'core/target/ps5/ps5_ad_fdnet.h'
DEVFILE = ROOT / 'core/dev/dev_blk_file.c'     # compiled into the test unchanged (mutants edit a COPY in the temp dir)
TEST = ROOT / 'tests/ps5_ad_fdnet_host.c'
GEN = ROOT / "tools/ps5-fw-table-gen.py"
REG = ROOT / "ps5/fw/registry.json"
DOC = ROOT / 'docs/ps5_ad/fdnet.md'
UPDOC = ROOT / 'docs/ps5_ad/upcall.md'
ROUTE_H = ROOT / 'core/target/ps5/ps5_cfi_route.h'
ASAN = ['-fsanitize=address,undefined', '-fno-sanitize-recover=undefined']
KERNEL = Path.home() / 'ps5_kernel/kernel_1060.bin'

# (name, old text, new text): each must make the host test fail.
MUTANTS = [
    ('fget passes a non-zero mode', 'return raw.fget(td, fd, fpp, 0);', 'return raw.fget(td, fd, fpp, 1);'),
    ('fget accepts any rights', 'if (w[0] != RIGHTS_EMPTY0 || w[1] != RIGHTS_W1) {', 'if (0) {'),
    ('fget does not guard a NULL out pointer', 'if (fpp == 0)\n        return E_INVAL;', 'if (0)\n        return E_INVAL;'),
    ('openat swaps path and mode order', 'return raw.openat(td, fd, path, pathseg, flags, mode, 0);', 'return raw.openat(td, fd, path, flags, pathseg, mode, 0);'),
    ('openat 7th argument 1', 'return raw.openat(td, fd, path, pathseg, flags, mode, 0);', 'return raw.openat(td, fd, path, pathseg, flags, mode, 1);'),
    ('fsync passes the raw bool', 'return raw.fsync(td, fd, fullsync ? 1 : 0);', 'return raw.fsync(td, fd, fullsync ? 7 : 0);'),
    ('socket drops the CLOEXEC refusal', 'if (((ps5_u32)type & SOCK_CLOEXEC_BIT) != 0) {', 'if (0) {'),
    ('socket record order', 'args[0] = (ps5_u32)domain;\n    args[1] = (ps5_u32)type;', 'args[0] = (ps5_u32)type;\n    args[1] = (ps5_u32)domain;'),
    ('socket sign-extends the arguments', 'args[2] = (ps5_u32)protocol;', 'args[2] = (ps5_u64)(long long)protocol;'),
    ('listen record order', 'args[0] = (ps5_u32)s;\n    args[1] = (ps5_u32)backlog;', 'args[0] = (ps5_u32)backlog;\n    args[1] = (ps5_u32)s;'),
    ('accept passes flags 0', 'return raw.accept4(td, s, name, namelen, ACCEPT4_INHERIT, fp);', 'return raw.accept4(td, s, name, namelen, 0, fp);'),
    ('accept loses the fp pointer', 'return raw.accept4(td, s, name, namelen, ACCEPT4_INHERIT, fp);', 'return raw.accept4(td, s, name, namelen, ACCEPT4_INHERIT, fp ? (void **)0 : (void **)0);'),
    ('shutdown swallows ENOTCONN', '    e = raw.soshutdown(file_so(fp), how);\n    (void)raw.fdrop(fp, td);\n    return e;', '    e = raw.soshutdown(file_so(fp), how);\n    (void)raw.fdrop(fp, td);\n    return e == 57 ? 0 : e;'),
    ('shutdown leaks the file', '    e = raw.soshutdown(file_so(fp), how);\n    (void)raw.fdrop(fp, td);', '    e = raw.soshutdown(file_so(fp), how);'),
    ('shutdown passes the file, not the socket', 'e = raw.soshutdown(file_so(fp), how);', 'e = raw.soshutdown(fp, how);'),
    ('setsockopt uses the user segment for kernel data', 'e = fdnet_sopt(file_so(fp), 1, level, name, val, &valsize, valseg == UIO_USER ? td : 0, td);', 'e = fdnet_sopt(file_so(fp), 1, level, name, val, &valsize, td, td);'),
    ('setsockopt direction', 'e = fdnet_sopt(file_so(fp), 1, level, name, val, &valsize, valseg == UIO_USER ? td : 0, td);', 'e = fdnet_sopt(file_so(fp), 0, level, name, val, &valsize, valseg == UIO_USER ? td : 0, td);'),
    ('setsockopt valsize sign check', 'if ((int)valsize < 0)\n        return E_INVAL;                 /* dis 0x558b40-0x558be4 */', 'if (0)\n        return E_INVAL;'),
    ('setsockopt engine third argument', 'return raw.sosetopt(so, sopt, td);', '{ (void)td; return raw.sosetopt(so, sopt, 0); }'),
    ('getsockopt never writes the length back', 'if (e == 0 && valsize != 0)\n        *valsize = in;', 'if (0)\n        *valsize = in;'),
    ('getsockopt uses the setter direction', 'e = fdnet_sopt(file_so(fp), 0, level, name, val, &in, valseg == UIO_USER ? td : 0, td);', 'e = fdnet_sopt(file_so(fp), 1, level, name, val, &in, valseg == UIO_USER ? td : 0, td);'),
    ('getsockopt leaks the file', 'e = fdnet_sopt(file_so(fp), 0, level, name, val, &in, valseg == UIO_USER ? td : 0, td);\n    (void)raw.fdrop(fp, td);', 'e = fdnet_sopt(file_so(fp), 0, level, name, val, &in, valseg == UIO_USER ? td : 0, td);'),
    ('sendit builds a user uio', 'FIELD32(uio, PS5_FW_KABI_OFFSET_UIO_UIO_SEGFLG) = (ps5_u32)segflg;', 'FIELD32(uio, PS5_FW_KABI_OFFSET_UIO_UIO_SEGFLG) = UIO_USER;'),
    ('sendit wrong uio direction', 'FIELD32(uio, PS5_FW_KABI_OFFSET_UIO_UIO_RW) = UIO_WRITE_RW;', 'FIELD32(uio, PS5_FW_KABI_OFFSET_UIO_UIO_RW) = 0;'),
    ('sendit ignores SO_NOSIGPIPE', '(*(volatile ps5_u32 *)((char *)so + SO_OPTIONS) & SO_NOSIGPIPE_BIT) == 0 &&', '1 &&'),
    ('sendit keeps the so+0x12 bit', '*(volatile ps5_u8 *)((char *)so + SO_FLAGS12) &= ps5_fw(PS5_FW_PS5_CONST_SOCKET_SEND_CLEAR_MASK);', '(void)so;'),
    ('sendit forgets the control mbuf', 'err = fdnet_send(so, (void *)mp->name, uio, control, flags, td, FB_M_NOWAIT | FB_M_USE_RESERVE);', 'err = fdnet_send(so, (void *)mp->name, uio, 0, flags, td, FB_M_NOWAIT | FB_M_USE_RESERVE);'),
    ('channel send loses its reserve', 'err = fdnet_send(so, (void *)mp->name, uio, control, flags, td, FB_M_NOWAIT | FB_M_USE_RESERVE);', 'err = fdnet_send(so, (void *)mp->name, uio, control, flags, td, FB_M_NOWAIT);'),
    ('guest send may sleep for memory', 'return fdnet_send(so, to, uio, control, flags, td, FB_M_NOWAIT);', 'return fdnet_send(so, to, uio, control, flags, td, 2u);'),
    ('channel send spins without pausing', '        (void)fdnet_pause("lklsnd", (lki_sbt)SEND_RETRY_TICK, 0, 0);\n', ''),
    ('channel nonblocking send keeps trying', '(flags & FB_MSG_DONTWAIT) != 0 || tries', 'tries'),
    ('refused chain not given back to the uio', '        FIELD64(uio, PS5_FW_KABI_OFFSET_UIO_UIO_RESID) = before;', '        (void)before;'),
    ('stream send ignores the buffer space', '    if (space > SEND_CHUNK_MAX)\n', '    space = SEND_CHUNK_MAX;\n    if (space > SEND_CHUNK_MAX)\n'),
    ('atomic send is cut', '    if (*atomic)\n        return resid;', '    if (0)\n        return resid;'),
    ('sendit no SIGPIPE lock', '        raw.mtx_lock(proc + PROC_MTX, 0, 0, 0);\n        raw.tdsignal', '        raw.tdsignal'),
    ('sendit ignores MSG_NOSIGNAL', '(flags & MSG_NOSIGNAL_BIT) == 0) {\n        char *proc', '1) {\n        char *proc'),
    ('sendit loses the result count', 'retval_set(td, len - FIELD64(uio, PS5_FW_KABI_OFFSET_UIO_UIO_RESID));', 'retval_set(td, len);'),
    ('sendit does not free control on a failed lookup', '    if (e != 0) {\n        if (control != 0)\n            raw.m_freem(control);\n        return e;', '    if (e != 0) {\n        return e;'),
    ('sendit drops the Sony-flag refusal', 'if ((flags & MSG_SONY_BIT) != 0 ||', 'if (0 ||'),
    ('sendit does not drop the file', '    (void)raw.fdrop(fp, td);\n    return err;', '    return err;'),
    ('sendit accepts a negative iov sum', 'if ((long long)len < 0) {', 'if (0) {'),
    ('recvit stops refusing', '    PS5_STAT_INC(stats.refused);\n    lkl_printf("ps5: fdnet kern_recvit refused (receive through soreceive)\\n");\n    return PS5_FDNET_ENOSYS;', '    return 0;'),
    # ---- socket upcalls: the routed thunk, the record table, the dispatcher ----
    ('upcall route check lost', 'thunk == 0 || !ps5_ad_fdnet_upcall_ok(thunk)', '0'),
    ('upcall thunk outside the table accepted', '|| thunk == 0 || !ps5_ad_fdnet_upcall_ok(thunk)) {', '|| thunk == 0) {'),
    ('upcall table too long', 'r < (ps5_u64)raw.upcall_n;', 'r <= (ps5_u64)raw.upcall_n;'),
    ('upcall alignment check lost', 'ps5_u64 r = (d >> 3) | (d << 61);', 'ps5_u64 r = d >> 3;'),
    ('send buffer lock word', '#define SB_SND_OFF ps5_fw(PS5_FW_PS5_OFF_SB_SND_OFF)', '#define SB_SND_OFF ps5_fw(PS5_FW_HELPERS_IFACE_CLONE_OWNER_MAGIC_OFFSET)'),
    ('upcall callback offset', '#define SB_UPCALL_FN ps5_fw(PS5_FW_PS5_OFF_SOCKBUF_UPCALL_FN)', '#define SB_UPCALL_FN ps5_fw(PS5_FW_HELPERS_IFACE_CLONE_OWNER_MAGIC_OFFSET)'),
    ('upcall flag bit', '#define SB_UPCALL_BIT ps5_fw(PS5_FW_PS5_CONST_SB_UPCALL_BIT)', '#define SB_UPCALL_BIT ps5_fw(PS5_FW_HELPERS_M_WAITOK)'),
    ('upcall set takes no lock', '    raw.mtx_lock(lock, 0, 0, 0);\n    rec = upc_claim();', '    rec = upc_claim();'),
    ('upcall clear takes no lock', '    raw.mtx_lock(lock, 0, 0, 0);\n    rec = upc_owned(', '    rec = upc_owned('),
    ('upcall clear lock word offset', '#define SB_LOCK ps5_fw(PS5_FW_PS5_OFF_SOCKBUF_LOCK_WORD)', '#define SB_LOCK ps5_fw(PS5_FW_HELPERS_IFACE_CLONE_OWNER_MAGIC_OFFSET)'),
    ('upcall set overwrites the flag byte', '*(volatile ps5_u8 *)(sb + SB_FLAGS) |= SB_UPCALL_BIT;', '*(volatile ps5_u8 *)(sb + SB_FLAGS) = SB_UPCALL_BIT;'),
    ('upcall wrong argument stored (the caller\'s, not the record)', '(sb + SB_UPCALL_AR) = (ps5_u64)(unsigned long)rec;', '(sb + SB_UPCALL_AR) = (ps5_u64)(unsigned long)arg;'),
    ('upcall handler stored instead of the thunk', '(sb + SB_UPCALL_FN) = thunk;', '(sb + SB_UPCALL_FN) = (ps5_u64)(unsigned long)func;'),
    ('upcall full table stores anyway', '    if (rec == 0) {\n        raw.mtx_unlock(lock, 0, 0, 0);\n        PS5_STAT_INC(stats.refused);', '    if (0) {\n        raw.mtx_unlock(lock, 0, 0, 0);\n        PS5_STAT_INC(stats.refused);'),
    ('upcall full refusal keeps the lock', '    if (rec == 0) {\n        raw.mtx_unlock(lock, 0, 0, 0);\n        PS5_STAT_INC(stats.refused);', '    if (rec == 0) {\n        PS5_STAT_INC(stats.refused);'),
    ('upcall full refusal not counted', '        __atomic_add_fetch(&stats.upcall_full, 1u, __ATOMIC_RELAXED);\n', ''),
    ('upcall full refusal silent', 'lkl_printf("ps5: fdnet soupcall_set refused: which %d, all %d upcall records are armed\\n", which, (int)PS5_FDNET_UPCALL_RECORDS);', '(void)which;'),
    ('upcall claim misses the last record', 'for (i = 0; i < PS5_FDNET_UPCALL_RECORDS; i++) {\n        const ps5_u32 k', 'for (i = 0; i + 1 < PS5_FDNET_UPCALL_RECORDS; i++) {\n        const ps5_u32 k'),
    ('upcall claim ignores the state', 'if (UPC_STATE(g) == UPC_FREE && __atomic_compare_exchange_n(&r->gen, &g, g + 1u,', 'if (__atomic_compare_exchange_n(&r->gen, &g, g + 1u,'),
    ('[asan] upcall record bound off by one', 'if (d >= sizeof(upc) ||', 'if (d > sizeof(upc) ||'),
    ('upcall record boundary check lost', '(d & (sizeof(struct upc_rec) - 1)) != 0)', '0)'),
    ('upcall publish forgets the socket', '    __atomic_store_n(&r->so, (ps5_u64)(unsigned long)so, __ATOMIC_RELEASE);\n', '    (void)so;\n'),
    ('upcall publish forgets the selector', '    PS5_STAT_SET(r->which, (ps5_u32)which);\n', '    (void)which;\n'),
    ('upcall release leaves the record busy', '__atomic_store_n(&r->gen, g + 3u, __ATOMIC_RELEASE);', '__atomic_store_n(&r->gen, g + 2u, __ATOMIC_RELEASE);'),
    ('upcall dispatch accepts another socket\'s record', 'if (UPC_STATE(g) != UPC_ARMED || __atomic_load_n(&r->so, __ATOMIC_ACQUIRE) != (ps5_u64)(unsigned long)so)\n        goto stale;', 'if (UPC_STATE(g) != UPC_ARMED)\n        goto stale;'),
    ('upcall dispatch skips the generation re-check', 'if (fn == 0 || __atomic_load_n(&r->gen, __ATOMIC_RELAXED) != g)', 'if (fn == 0)'),
    ('upcall dispatch passes the record, not the argument', '(so, (void *)(unsigned long)arg, waitflag);', '(so, (void *)(unsigned long)(arg ? (ps5_u64)(unsigned long)recp : 0), waitflag);'),
    ('upcall dispatch passes waitflag 0', '(so, (void *)(unsigned long)arg, waitflag);', '(so, (void *)(unsigned long)arg, waitflag & 0);'),
    ('upcall dispatch answers a stale record with SU_ISCONNECTED', 'stale:\n    __atomic_add_fetch(&stats.upcall_stale, 1u, __ATOMIC_RELAXED);\n    return 0;', 'stale:\n    __atomic_add_fetch(&stats.upcall_stale, 1u, __ATOMIC_RELAXED);\n    return 1;'),
    ('upcall dispatch does not count stale records', '    __atomic_add_fetch(&stats.upcall_stale, 1u, __ATOMIC_RELAXED);\n    return 0;', '    return 0;'),
    ('upcall SU_ISCONNECTED keeps the record', '    if (ret == 1) {\n        /* SU_ISCONNECTED', '    if (0) {\n        /* SU_ISCONNECTED'),
    ('upcall SU_ISCONNECTED releases the send record too', ' && upc[i].which == (ps5_u32)SO_SEL_RCV)', ')'),
    ('upcall re-arm keeps the old record', '    if (old != 0)\n        upc_release(old);', '    if (old != 0)\n        (void)old;'),
    ('upcall re-arm does not look for the old record', 'old = *(volatile ps5_u64 *)(sb + SB_UPCALL_FN) == thunk ? upc_owned(*(volatile ps5_u64 *)(sb + SB_UPCALL_AR), so, which) : 0;', 'old = 0;'),
    ('upcall clear leaks the record', '    raw.soupcall_clear(so, which);\n    if (rec != 0)\n        upc_release(rec);\n    else\n        upc_release_stale(so, which);', '    raw.soupcall_clear(so, which);\n    (void)rec;\n    if (0)\n        upc_release_stale(so, which);'),
    ('upcall clear releases after the unlock', '    if (rec != 0)\n        upc_release(rec);\n    else\n        upc_release_stale(so, which);                       /* the sockbuf does not name a record any more */\n    raw.mtx_unlock(lock, 0, 0, 0);\n}', '    raw.mtx_unlock(lock, 0, 0, 0);\n    if (rec != 0)\n        upc_release(rec);\n    else\n        upc_release_stale(so, which);\n}'),
    ('stale clear leaves the orphaned record (R29: FINI refused for good)', '        upc_release_stale(so, which);                       /* the sockbuf does not name a record any more */', '        if (so == 0)\n            upc_release_stale(so, which);'),
    ('stale release ignores the socket (releases every armed record)', 'if (__atomic_load_n(&upc[i].so, __ATOMIC_RELAXED) == (ps5_u64)(unsigned long)so && upc[i].which == (ps5_u32)which && UPC_STATE', 'if (__atomic_load_n(&upc[i].so, __ATOMIC_RELAXED) != 0 && (ps5_u64)(unsigned long)so != 1 && upc[i].which == (ps5_u32)which && UPC_STATE'),
    ('stale release ignores the selector', ' == (ps5_u64)(unsigned long)so && upc[i].which == (ps5_u32)which && UPC_STATE', ' == (ps5_u64)(unsigned long)so && (ps5_u32)which != 99u && UPC_STATE'),
    ('upcall clear releases a record that is not the socket\'s', 'rec = upc_owned(*(volatile ps5_u64 *)(sb + SB_UPCALL_AR), so, which);', 'rec = upc_at(*(volatile ps5_u64 *)(sb + SB_UPCALL_AR));'),
    ('upcall owner check ignores the socket', '        __atomic_load_n(&r->so, __ATOMIC_RELAXED) != (ps5_u64)(unsigned long)so || PS5_STAT_GET(r->which)', '        (so == 0 && 0) || PS5_STAT_GET(r->which)'),
    ('listener set uses the send buffer', 'ps5_ki_soupcall_set(so, SO_SEL_RCV, func, arg);', 'ps5_ki_soupcall_set(so, SO_SEL_SND, func, arg);'),
    ('listener NULL does not clear', '        ps5_ki_soupcall_clear(so, SO_SEL_RCV);\n}', '        (void)so;\n}'),
    # ---- block path (core/dev/dev_blk_file.c over the Sony file model) ----
    ('fget adapter drops its own reference (double drop later)', 'return raw.fget(td, fd, fpp, 0);', '{\n        int e = raw.fget(td, fd, fpp, 0);\n\n        if (e == 0)\n            (void)raw.fdrop(*fpp, td);\n        return e;\n    }'),
    ('fget adapter takes a second reference', 'return raw.fget(td, fd, fpp, 0);', '{\n        void *x;\n        int e = raw.fget(td, fd, fpp, 0);\n\n        if (e == 0)\n            (void)raw.fget(td, fd, &x, 0);\n        return e;\n    }'),
    ('core uio segment is the user value', 'uio_put_i32(uio, k->uio_uio_segflg, (int)k->k_UIO_SYSSPACE);', 'uio_put_i32(uio, k->uio_uio_segflg, 0);', DEVFILE),
    ('core uio resid not set', 'uio_put_i64(uio, k->uio_uio_resid, (lkl_s64)length);', '(void)length;', DEVFILE),
    ('core retries a no-progress EINTR forever-stop', '            if (resid == before)\n                continue;               /* interrupted, nothing moved: retry */', '            if (resid == before)\n                return error;', DEVFILE),
    ('core ignores the end-of-file zero transfer', '        if (resid == before) {\n            error = 5;                  /* EIO: zero-length transfer = end of file */\n            goto fail;\n        }', '        if (resid == before)\n            continue;', DEVFILE),
    ('core does not count a failed host call', '    const u32 n = __atomic_fetch_add(&h->errors, 1, __ATOMIC_SEQ_CST) + 1;', '    const u32 n = 1;', DEVFILE),
    ('core drops the capacity check', '    if (offset > c->capacity || length > c->capacity - offset) {', '    if (0) {', DEVFILE),
    ('bind offset fget', 'r.fget = (int (*)(void *, int, void **, int))(ps5_fw_text(PS5_FW_KIMPORTS_FGET, b));', 'r.fget = (int (*)(void *, int, void **, int))(ps5_fw_text(PS5_FW_KIMPORTS_FDROP, b));'),
    ('bind offset sosend', 'r.sosend = (int (*)(void *, void *, void *, void *, void *, int, void *))(ps5_fw_text(PS5_FW_PS5_FUNC_FDNET_SOSEND, b));', 'r.sosend = (int (*)(void *, void *, void *, void *, void *, int, void *))(ps5_fw_text(PS5_FW_KIMPORTS_FGET, b));'),
]


def run(cmd, **kw):
    return subprocess.run(cmd, capture_output=True, text=True, **kw)


def build_and_run(tmp, src_text, hdr_text, name, dev_text=None, extra=()):
    """Build the test over (possibly mutated) copies of the adapter and of core/dev/dev_blk_file.c; returns (build_ok, run_rc, output)."""
    d = tmp / name
    d.mkdir()
    (d / 'ps5_ad_fdnet.c').write_text(src_text)
    (d / 'ps5_ad_fdnet.h').write_text(hdr_text)
    (d / 'dev_blk_file.c').write_text(dev_text if dev_text is not None else DEVFILE.read_text())
    exe = d / 'test'
    # the mutated header must shadow the real one for every translation unit
    cmd = [CC, '-I' + str(d), *FLAGS, *extra, str(d / 'ps5_ad_fdnet.c'), str(d / 'dev_blk_file.c'), str(TEST), str(ROOT / "core/target/ps5/ps5_fw.c"), '-o', str(exe)]
    b = run(cmd)
    if b.returncode:
        return False, None, b.stderr
    try:
        r = run([str(exe), str(tmp / 'golden.bin')], timeout=60, env={**os.environ, 'ASAN_OPTIONS': 'detect_leaks=0'})        # a mutant may loop forever (a retry loop that no longer ends): a timeout is a kill
    except subprocess.TimeoutExpired:
        return True, 124, 'timeout'
    return True, r.returncode, r.stdout + r.stderr


def check_blob(tmp):
    obj = tmp / 'blob.o'
    b = run([CC, *BLOB, '-c', str(SRC), '-o', str(obj)])
    if b.returncode:
        return ['blob-flag build failed: ' + b.stderr]
    nm = run(['nm', '-u', str(obj)]).stdout.split()
    undefined = sorted(x for x in nm if x not in ('U',))
    return [] if set(undefined) == set(['lkl_core_kabi', 'lkl_printf', '_GLOBAL_OFFSET_TABLE_', 'ps5_fw_scalars', 'ps5_cfi_thunk', 'ps5_fw_text']) else ['undefined symbols in the blob build: %s' % undefined]


def route_spec():
    row = next(r for r in json.loads(REG.read_text())["records"] if r["id"] == "ps5.cfi.route.core.upcall")
    return tuple(int(row["value"][key], 16) for key in ("thunk", "landing"))


def bound_records():
    rows = json.loads(REG.read_text())["records"]
    prefix = "core/target/ps5/ps5_ad_fdnet."
    return {r["id"]: int(r["value"], 16) for r in rows
            if r["kind"] in ("func", "data", "cfi_table") and
            any(c["path"].startswith(prefix) for c in r["consumers"])}

def check_doc():
    errs = []
    doc = DOC.read_text() if DOC.exists() else ''
    for name, off in bound_records().items():
        if hex(off).lower() not in doc.lower():
            errs.append('%s %s not in docs/ps5_ad/fdnet.md' % (name, off))
    spec = route_spec()
    updoc = UPDOC.read_text().lower() if UPDOC.exists() else ''
    if spec is None:
        errs.append('ps5_cfi_route.h has no unique spec of the soupcall table')
    else:
        for v in spec:
            if '%#x' % v not in updoc:
                errs.append('route thunk/landing %#x not in docs/ps5_ad/upcall.md' % v)
    return errs


def check_image():
    if not KERNEL.exists():
        return [], 'skipped (no kernel image)'
    errs = []
    img = KERNEL.read_bytes()
    starts = {}
    for name, off in bound_records().items():
        if not name.startswith(("ps5.func.", "kimports.")):
            continue
        o = off
        head = img[o:o + 4]
        # push rbp; mov rbp,rsp | mov eax,imm (soshutdown) | mov rax,[rdi+0x28] (sosend) | cmp esi,2 (soupcall_clear)
        ok = head == bytes.fromhex('554889e5') or head[:1] == b'\xb8' or head == bytes.fromhex('488b4728') or head[:3] == bytes.fromhex('83fe02')
        if not ok:
            errs.append('%s at %s does not start like a function: %s' % (name, off, head.hex()))
        starts[name] = o
    # the CFI table: eight-byte thunks `jmp rel32; int3 x3`, the 0xa5th at +0xa4*8 and a ud2 right behind
    table = next(r for r in json.loads(REG.read_text())["records"] if r["id"] == "ps5.cfi.route.core.upcall")["value"]
    lo, count = int(table["table"], 16), int(table["entries"], 16)
    if img[lo + (count - 1) * 8] != 0xe9 or img[lo + count * 8:lo + count * 8 + 2] != b"\x0f\x0b" or img[lo] != 0xe9:
        errs.append('upcall table bounds do not match the survey')
    # the route's thunk: inside the table, `e9 rel32 cc cc cc` to a landing of 32 x int3 (the same landing as the spec says)
    spec = route_spec()
    if spec is None:
        errs.append('no route spec to check')
    else:
        th, ld = spec
        rel = int.from_bytes(img[th + 1:th + 5], 'little', signed=True)
        if not (lo <= th < lo + count * 8 and (th - lo) % 8 == 0):
            errs.append('route thunk %#x is not an entry of the upcall table' % th)
        if img[th] != 0xe9 or img[th + 5:th + 8] != b'\xcc\xcc\xcc' or th + 5 + rel != ld:
            errs.append('route thunk %#x is not `jmp %#x; int3 x3`' % (th, ld))
        if img[ld:ld + 32] != b'\xcc' * 32:
            errs.append('route landing %#x is not 32 x int3' % ld)
    return errs, 'checked %d entries and the route thunk' % len(starts)


def main():
    mutate = '--no-mutation' not in sys.argv[1:]
    src = SRC.read_text()
    hdr = HDR.read_text()
    errors = []
    with tempfile.TemporaryDirectory() as t:
        golden = Path(t) / "golden.bin"
        generated = run([sys.executable, str(GEN), "--check", "--registry", str(REG), "--golden-table", str(golden)])
        if generated.returncode:
            raise AssertionError(generated.stderr)
        tmp = Path(t)
        ok, rc, out = build_and_run(tmp, src, hdr, 'base')
        print(out.strip())
        if not ok or rc != 0:
            errors.append('baseline failed (build_ok=%s rc=%s)' % (ok, rc))
        ok, rc, out = build_and_run(tmp, src, hdr, 'base_asan', extra=ASAN)       # the same run under AddressSanitizer + UBSan: the record table is never read out of bounds
        if not ok or rc != 0:
            errors.append('asan baseline failed (build_ok=%s rc=%s): %s' % (ok, rc, out.strip()[-400:]))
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
                md = None
                if target == HDR:
                    ms, mh = src, mutated
                elif target == DEVFILE:
                    ms, mh, md = src, hdr, mutated
                else:
                    ms, mh = mutated, hdr
                asan = name.startswith('[asan] ')
                name = name[len('[asan] '):] if asan else name
                ok, rc, out = build_and_run(tmp, ms, mh, 'm%d' % i, md, extra=ASAN if asan else ())
                killed = ok and rc != 0          # a mutant that merely fails to compile proves nothing about the test
                print('mutant %-58s %s' % (name + (' (asan)' if asan else ''), 'killed' if killed else ('BUILD ERROR' if not ok else 'SURVIVED')))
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
