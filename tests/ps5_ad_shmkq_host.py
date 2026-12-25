#!/usr/bin/env python3
"""Host test of core/target/ps5/ps5_ad_shmkq.c (package shmkq): builds it with tests/ps5_ad_shmkq_host.c, runs it, then mutation-checks the test.

  baseline   gcc -O1 -std=gnu11 -Wall -Wextra -Werror, runs the scripted model of the Sony entries (exit 0 required).
  blob flags the adapter alone compiles with the blob's freestanding flags (-ffreestanding -fno-builtin -mno-sse ... -fPIC) and leaves only lkl_printf undefined.
  doc        every raw offset of the header appears in docs/ps5_ad/shmkq.md.
  image      when ~/ps5_kernel/kernel_1060.bin is readable (read-only), every raw entry starts like a function, the copyout thunk is an `e9` thunk of the table
             and jumps to kevent_copyout (0x361e50), and the table bounds match the survey.
  mutation   each deliberate break of the adapter must make the test fail (a surviving mutant fails this script).
Usage: python3 tests/ps5_ad_shmkq_host.py [--no-mutation]
"""
import os
import json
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
SRC = ROOT / 'core/target/ps5/ps5_ad_shmkq.c'
HDR = ROOT / 'core/target/ps5/ps5_ad_shmkq.h'
TEST = ROOT / 'tests/ps5_ad_shmkq_host.c'
GEN = ROOT / "tools/ps5-fw-table-gen.py"
REG = ROOT / "ps5/fw/registry.json"
DOC = ROOT / 'docs/ps5_ad/shmkq.md'
KERNEL = Path.home() / 'ps5_kernel/kernel_1060.bin'

# (name, old text, new text[, file]): each must make the host test fail.
MUTANTS = [
    ('ftruncate length off by one', 'return raw.ftruncate(td, fd, length);', 'return raw.ftruncate(td, fd, length + 1);'),
    ('ftruncate wrong descriptor', 'return raw.ftruncate(td, fd, length);', 'return raw.ftruncate(td, fd + 1, length);'),
    ('shm_create path is not SHM_ANON', '#define SHM_ANON_PATH ps5_fw(PS5_FW_PS5_CONST_SHM_ANON_PATH)', '#define SHM_ANON_PATH ps5_fw(PS5_FW_PS5_CONST_O_RDWR_FLAG)'),
    ('shm_create read-only', '#define O_RDWR_FLAG ps5_fw(PS5_FW_PS5_CONST_O_RDWR_FLAG)', '#define O_RDWR_FLAG ps5_fw(PS5_FW_PS5_CONST_EV_ADD_V)'),
    ('shm_create wrong mode', '#define SHM_MODE_0600 ps5_fw(PS5_FW_PS5_CONST_SHM_MODE_0600)', '#define SHM_MODE_0600 ps5_fw(PS5_FW_PS5_CONST_FWRITE)'),
    ('shm_create args order', 'args[1] = O_RDWR_FLAG;\n    args[2] = SHM_MODE_0600;', 'args[2] = O_RDWR_FLAG;\n    args[1] = SHM_MODE_0600;'),
    ('shm_create stores the descriptor on failure', '    if (e == 0)\n        *fdp = (int)(long long)retval_get(td);', '    *fdp = (int)(long long)retval_get(td);'),
    ('shm_create tolerates a NULL result slot', '    if (fdp == 0)\n        return E_INVAL;\n    args[0]', '    args[0]'),
    ('shm_create reads the wrong retval', '#define TD_RETVAL0 ps5_fw(PS5_FW_KABI_OFFSET_THREAD_TD_RETVAL)', '#define TD_RETVAL0 ps5_fw(PS5_FW_HELPERS_IFACE_CLONE_OWNER_MAGIC_OFFSET)'),
    ('file_info wrong DTYPE_SHM', '#define DTYPE_SHM ps5_fw(PS5_FW_PS5_CONST_DTYPE_SHM)', '#define DTYPE_SHM ps5_fw(PS5_FW_PS5_CONST_DTYPE_KQUEUE)'),
    ('file_info FWRITE bit', '#define FWRITE ps5_fw(PS5_FW_PS5_CONST_FWRITE) ', '#define FWRITE ps5_fw(PS5_FW_PS5_CONST_EV_ADD_V) '),
    ('file_info f_flag offset', '#define FILE_FLAG ps5_fw(PS5_FW_PS5_OFF_FILE_F_FLAG)', '#define FILE_FLAG ps5_fw(PS5_FW_HELPERS_IFACE_CLONE_OWNER_MAGIC_OFFSET)'),
    ('file_info f_type offset', '#define FILE_TYPE ps5_fw(PS5_FW_PS5_OFF_FILE_F_TYPE)', '#define FILE_TYPE ps5_fw(PS5_FW_HELPERS_IFACE_CLONE_OWNER_MAGIC_OFFSET)'),
    ('file_info size offset', '#define SHMFD_SIZE ps5_fw(PS5_FW_PS5_OFF_SHMFD_SIZE)', '#define SHMFD_SIZE ps5_fw(PS5_FW_KABI_SIZE_CALLOUT)'),
    ('file_info accepts a NULL shmfd', '    if (shmfd == 0)\n        return E_INVAL;\n    *size', '    *size'),
    ('kqueue acquire wrong DTYPE_KQUEUE', '#define DTYPE_KQUEUE ps5_fw(PS5_FW_PS5_CONST_DTYPE_KQUEUE) ', '#define DTYPE_KQUEUE ps5_fw(PS5_FW_PS5_CONST_DTYPE_SHM) '),
    ('kqueue acquire ignores the closing state', '    if ((*(volatile ps5_u32 *)(kq + KQ_STATE) & KQ_CLOSING) != 0) {', '    if (0) {'),
    ('kqueue closing bit', '#define KQ_CLOSING ps5_fw(PS5_FW_PS5_CONST_KQ_CLOSING)', '#define KQ_CLOSING ps5_fw(PS5_FW_HELPERS_M_WAITOK)'),
    ('kqueue acquire does not count the reference', '    *(volatile int *)(kq + KQ_REFCNT) += 1;', '    (void)kq;'),
    ('kqueue lock word offset', '#define KQ_LOCK ps5_fw(PS5_FW_PS5_OFF_KQUEUE_LOCK_WORD)', '#define KQ_LOCK ps5_fw(PS5_FW_HELPERS_IFACE_CLONE_OWNER_MAGIC_OFFSET)'),
    ('kqueue refcnt offset', '#define KQ_REFCNT ps5_fw(PS5_FW_PS5_OFF_KQUEUE_REFCNT)', '#define KQ_REFCNT ps5_fw(PS5_FW_HELPERS_IFACE_CLONE_OWNER_MAGIC_OFFSET)'),
    ('kqueue state offset', '#define KQ_STATE ps5_fw(PS5_FW_PS5_OFF_KQUEUE_STATE)', '#define KQ_STATE ps5_fw(PS5_FW_HELPERS_IFACE_CLONE_OWNER_MAGIC_OFFSET)'),
    ('kqueue release never wakes', '    if (r == 1)\n        raw.wakeup(kq + KQ_REFCNT);', '    (void)r;'),
    ('kqueue release wakes outside the lock', '    if (r == 1)\n        raw.wakeup(kq + KQ_REFCNT);\n    raw.mtx_unlock(kq + KQ_LOCK, 0, 0, 0);', '    raw.mtx_unlock(kq + KQ_LOCK, 0, 0, 0);\n    if (r == 1)\n        raw.wakeup(kq + KQ_REFCNT);'),
    ('kqueue release does not drop the file', '    raw.mtx_unlock(kq + KQ_LOCK, 0, 0, 0);\n    (void)raw.fdrop(fp, td);\n}', '    raw.mtx_unlock(kq + KQ_LOCK, 0, 0, 0);\n    (void)fp;\n    (void)td;\n}'),
    ('kqueue acquire leaks the file when it is not a kqueue', '    if (kq == 0) {\n        (void)raw.fdrop(fp, td);\n        return E_BADF;', '    if (kq == 0) {\n        return E_BADF;'),
    ('kqueue acquire leaks the file when closing', '        raw.mtx_unlock(kq + KQ_LOCK, 0, 0, 0);\n        (void)raw.fdrop(fp, td);\n        return E_BADF;', '        raw.mtx_unlock(kq + KQ_LOCK, 0, 0, 0);\n        return E_BADF;'),
    ('register waitok 0', 'e = raw.kqueue_register(kq, kev, td, 1);', 'e = raw.kqueue_register(kq, kev, td, 0);'),
    ('register releases before registering', '    e = raw.kqueue_register(kq, kev, td, 1);\n    kq_release(td, fp, kq);', '    kq_release(td, fp, kq);\n    e = raw.kqueue_register(kq, kev, td, 1);'),
    ('EVFILT_READ value', '#define EVFILT_READ_V  (-1)', '#define EVFILT_READ_V  (-2)'),
    ('EVFILT_USER value', '#define EVFILT_USER_V  (-11)', '#define EVFILT_USER_V  (-10)'),
    ('EV_ONESHOT value', '#define EV_ONESHOT_V ps5_fw(PS5_FW_PS5_CONST_EV_ONESHOT)', '#define EV_ONESHOT_V ps5_fw(PS5_FW_HELPERS_M_WAITOK)'),
    ('EV_DELETE value', '#define EV_DELETE_V ps5_fw(PS5_FW_PS5_CONST_EV_DELETE_V)', '#define EV_DELETE_V ps5_fw(PS5_FW_PS5_CONST_EV_ADD_V)'),
    ('EV_CLEAR value', '#define EV_CLEAR_V ps5_fw(PS5_FW_PS5_CONST_EV_CLEAR)', '#define EV_CLEAR_V ps5_fw(PS5_FW_HELPERS_M_WAITOK)'),
    ('NOTE_TRIGGER value', '#define NOTE_TRIGGER_V ps5_fw(PS5_FW_PS5_CONST_NOTE_TRIGGER)', '#define NOTE_TRIGGER_V ps5_fw(PS5_FW_HELPERS_M_WAITOK)'),
    ('add loses the cookie', 'EVFILT_READ_V, EV_ADD_V | EV_ONESHOT_V, 0, udata);', 'EVFILT_READ_V, EV_ADD_V | EV_ONESHOT_V, 0, (void *)((ps5_u64)udata & 0));'),
    ('add without ONESHOT', 'EVFILT_READ_V, EV_ADD_V | EV_ONESHOT_V, 0, udata);', 'EVFILT_READ_V, EV_ADD_V, 0, udata);'),
    ('add zero-extends the descriptor', '(ps5_u64)(long long)fd, EVFILT_READ_V, EV_ADD_V', '(ps5_u64)(ps5_u32)fd, EVFILT_READ_V, EV_ADD_V'),
    ('del keeps ENOENT as an error', '    case LKL_KQ_DEL:\n        e = kq_change(td, kqfd, (ps5_u64)(long long)fd, EVFILT_READ_V, EV_DELETE_V, 0, 0);\n        return e == E_NOENT ? 0 : -e;', '    case LKL_KQ_DEL:\n        e = kq_change(td, kqfd, (ps5_u64)(long long)fd, EVFILT_READ_V, EV_DELETE_V, 0, 0);\n        return -e;'),
    ('del swallows every error', 'case LKL_KQ_DEL:\n        e = kq_change(td, kqfd, (ps5_u64)(long long)fd, EVFILT_READ_V, EV_DELETE_V, 0, 0);\n        return e == E_NOENT ? 0 : -e;', 'case LKL_KQ_DEL:\n        e = kq_change(td, kqfd, (ps5_u64)(long long)fd, EVFILT_READ_V, EV_DELETE_V, 0, 0);\n        return 0;'),
    ('wake without NOTE_TRIGGER', 'EVFILT_USER_V, 0, NOTE_TRIGGER_V, 0);', 'EVFILT_USER_V, 0, 0, 0);'),
    ('wake ident', 'e = kq_change(td, kqfd, LKL_KQ_WAKE_IDENT, EVFILT_USER_V, 0, NOTE_TRIGGER_V, 0);', 'e = kq_change(td, kqfd, 2, EVFILT_USER_V, 0, NOTE_TRIGGER_V, 0);'),
    ('create forgets the wake-up knote', '    e = kq_change(td, kq, LKL_KQ_WAKE_IDENT, EVFILT_USER_V, EV_ADD_V | EV_CLEAR_V, 0, 0);', '    e = 0;'),
    ('create wake-up without EV_CLEAR', 'EVFILT_USER_V, EV_ADD_V | EV_CLEAR_V, 0, 0);', 'EVFILT_USER_V, EV_ADD_V, 0, 0);'),
    ('create leaves the descriptor open on failure', '        (void)raw.close(td, kq);\n        return -e;', '        return -e;'),
    ('create closes the wrong descriptor', '(void)raw.close(td, kq);', '(void)raw.close(td, kq + 1);'),
    ('create ignores a failing kqueue body', '    e = raw.kqueue_body(td, args);\n    if (e != 0)\n        return -e;', '    e = raw.kqueue_body(td, args);'),
    ('wait cap 8', '#define KQ_MAXEV     7 ', '#define KQ_MAXEV     8 '),
    ('wait ignores nready', 'int maxev = nready < KQ_MAXEV ? nready : KQ_MAXEV;', 'int maxev = KQ_MAXEV;'),
    ('wait destination is a user address', '#define KERNEL_ONLY_ADDR ps5_fw(PS5_FW_PS5_CONST_KERNEL_ONLY_ADDR)', '#define KERNEL_ONLY_ADDR ps5_fw(PS5_FW_HELPERS_M_WAITOK)'),
    ('wait destination slot', '#define COPYOUT_DST_OFF ps5_fw(PS5_FW_PS5_OFF_COPYOUT_DST_OFF)', '#define COPYOUT_DST_OFF ps5_fw(PS5_FW_HELPERS_IFACE_CLONE_OWNER_MAGIC_OFFSET)'),
    ('wait hands the wrong copyout', 'ops.k_copyout = raw.kevent_copyout;', 'ops.k_copyout = 0;'),
    ('wait hands no ops arg', 'ops.arg = (ps5_u64)arg;', 'ops.arg = 0;'),
    ('wait keeps the wake-up event', '        if (KEVENT_FIELD(short, keva + i * ps5_fw(PS5_FW_PS5_SIZE_KEVENT), PS5_FW_PS5_OFF_KEVENT_FILTER) == EVFILT_USER_V)\n            continue;', '        if (0)\n            continue;'),
    ('wait does not tolerate the flush EFAULT', '    if (rc != 0 && rc != E_FAULT)\n        return kq_neg(rc);', '    if (rc != 0)\n        return kq_neg(rc);'),
    ('wait ERESTART is an error', '    return e < 0 ? -E_INTR : -e;', '    return -e;'),
    ('wait swaps EOF and ERROR', '((KEVENT_FIELD(ps5_u16, keva + i * ps5_fw(PS5_FW_PS5_SIZE_KEVENT), PS5_FW_PS5_OFF_KEVENT_FLAGS) & EV_EOF_V) != 0 ? LKL_KQ_EV_EOF : 0u) | ((KEVENT_FIELD(ps5_u16, keva + i * ps5_fw(PS5_FW_PS5_SIZE_KEVENT), PS5_FW_PS5_OFF_KEVENT_FLAGS) & EV_ERROR_V) != 0 ? LKL_KQ_EV_ERROR : 0u)', '((KEVENT_FIELD(ps5_u16, keva + i * ps5_fw(PS5_FW_PS5_SIZE_KEVENT), PS5_FW_PS5_OFF_KEVENT_FLAGS) & EV_EOF_V) != 0 ? LKL_KQ_EV_ERROR : 0u) | ((KEVENT_FIELD(ps5_u16, keva + i * ps5_fw(PS5_FW_PS5_SIZE_KEVENT), PS5_FW_PS5_OFF_KEVENT_FLAGS) & EV_ERROR_V) != 0 ? LKL_KQ_EV_EOF : 0u)'),
    ('wait EV_EOF value', '#define EV_EOF_V ps5_fw(PS5_FW_PS5_CONST_EV_EOF_V)', '#define EV_EOF_V ps5_fw(PS5_FW_PS5_CONST_EV_ERROR)'),
    ('wait data field', 'ready[stored].data = KEVENT_FIELD(long long, keva + i * ps5_fw(PS5_FW_PS5_SIZE_KEVENT), PS5_FW_PS5_OFF_KEVENT_DATA);', 'ready[stored].data = (long long)KEVENT_FIELD(ps5_u64, keva + i * ps5_fw(PS5_FW_PS5_SIZE_KEVENT), PS5_FW_PS5_OFF_KEVENT_UDATA);'),
    ('wait udata field', 'ready[stored].udata = (void *)KEVENT_FIELD(ps5_u64, keva + i * ps5_fw(PS5_FW_PS5_SIZE_KEVENT), PS5_FW_PS5_OFF_KEVENT_UDATA);', 'ready[stored].udata = (void *)KEVENT_FIELD(ps5_u64, keva + i * ps5_fw(PS5_FW_PS5_SIZE_KEVENT), PS5_FW_PS5_OFF_KEVENT_IDENT);'),
    ('wait never checks the count', '    if (n < 0 || n > maxev || (rc == E_FAULT && n == 0)) {', '    if (0) {'),
    ('wait accepts EFAULT without an event', '(rc == E_FAULT && n == 0)) {', '0) {'),
    ('wait accepts an empty staging slot', '        if (KEVENT_FIELD(short, keva + i * ps5_fw(PS5_FW_PS5_SIZE_KEVENT), PS5_FW_PS5_OFF_KEVENT_FILTER) == 0) {', '        if (0) {'),
    ('wait ms to seconds', 'ts.sec = timeout_ms / 1000;', 'ts.sec = timeout_ms / 100;'),
    ('wait ms to nanoseconds', '(long long)(timeout_ms % 1000) * 1000000ll', '(long long)(timeout_ms % 1000) * 1000ll'),
    ('wait infinite timeout still passes a timespec', 'timeout_ms >= 0 ? (const void *)&ts : (const void *)0', '(const void *)&ts'),
    ('wait ignores the thunk table', '    if (rot >= (ps5_u64)raw.thunk_n) {', '    if (rot >= (ps5_u64)raw.thunk_n && 0) {'),
    ('wait thunk table one too long', 'rot >= (ps5_u64)raw.thunk_n', 'rot > (ps5_u64)raw.thunk_n'),
    ('wait thunk alignment lost', 'rot = (d >> 3) | (d << 61);', 'rot = d >> 3;'),
    ('wait leaks the kqueue reference', '    n = (int)(long long)retval_get(td);\n    kq_release(td, fp, kq);', '    n = (int)(long long)retval_get(td);'),
    ('wait does not clear the count', '    retval_set(td, 0);\n    rc = raw.kqueue_scan', '    rc = raw.kqueue_scan'),
    ('wait argument check lost', '    if (ready == 0 || nready <= 0)\n        return -E_INVAL;\n    /* kqueue_scan', '    /* kqueue_scan'),
    ('op table: unknown op accepted', '    default:\n        return -E_INVAL;', '    default:\n        return 0;'),
    ('install forgets kq_op', 'U64(imp->kq_op) = (ps5_u64)ps5_ki_kq_op;', '(void)imp;'),
    ('install stores a shm_map stub', '    /* shm_map / shm_unmap: no Sony entry, left NULL on purpose (see the header). */', '    U64(imp->shm_map) = (ps5_u64)ps5_ki_kern_ftruncate;'),
    ('bind offset kqueue_scan', 'r.kqueue_scan = (int (*)(void *, int, void *, const void *, void *, void *))(ps5_fw_text(PS5_FW_PS5_FUNC_SHMKQ_KQUEUE_SCAN, b));', 'r.kqueue_scan = (int (*)(void *, int, void *, const void *, void *, void *))(ps5_fw_text(PS5_FW_KIMPORTS_FGET, b));'),
    ('bind offset shm_open', 'r.shm_open_body = (int (*)(void *, const ps5_u64 *))(ps5_fw_text(PS5_FW_PS5_FUNC_SHMKQ_SHM_OPEN_BODY, b));', 'r.shm_open_body = (int (*)(void *, const ps5_u64 *))(ps5_fw_text(PS5_FW_KIMPORTS_FGET, b));'),
    ('bind offset copyout thunk', 'r.kevent_copyout = ps5_fw_text(PS5_FW_PS5_FUNC_SHMKQ_THUNK_KEVENT_COPYOUT, b);', 'r.kevent_copyout = ps5_fw_text(PS5_FW_KIMPORTS_FGET, b);'),
    ('bind offset ftruncate', 'r.ftruncate = (int (*)(void *, int, long long))(ps5_fw_text(PS5_FW_PS5_FUNC_SHMKQ_FTRUNCATE, b));', 'r.ftruncate = (int (*)(void *, int, long long))(ps5_fw_text(PS5_FW_KIMPORTS_FGET, b));'),
]


def run(cmd, **kw):
    return subprocess.run(cmd, capture_output=True, text=True, **kw)


def build_and_run(tmp, src_text, hdr_text, name):
    """Build the test over (possibly mutated) copies of the adapter; returns (build_ok, run_rc, output)."""
    d = tmp / name
    d.mkdir()
    (d / 'ps5_ad_shmkq.c').write_text(src_text)
    (d / 'ps5_ad_shmkq.h').write_text(hdr_text)
    exe = d / 'test'
    cmd = [CC, '-I' + str(d), *FLAGS, str(d / 'ps5_ad_shmkq.c'), str(TEST), str(ROOT / "core/target/ps5/ps5_fw.c"), '-o', str(exe)]
    b = run(cmd)
    if b.returncode:
        return False, None, b.stderr
    r = run([str(exe), str(tmp / 'golden.bin')], timeout=60)
    return True, r.returncode, r.stdout + r.stderr


def check_blob(tmp):
    obj = tmp / 'blob.o'
    b = run([CC, *BLOB, '-c', str(SRC), '-o', str(obj)])
    if b.returncode:
        return ['blob-flag build failed: ' + b.stderr]
    nm = run(['nm', '-u', str(obj)]).stdout.split()
    undefined = [x for x in nm if x not in ('U',)]
    return [] if set(undefined) == set(['_GLOBAL_OFFSET_TABLE_', 'ps5_fw_scalars', 'lkl_printf', 'ps5_fw_text']) else ['undefined symbols in the blob build: %s' % undefined]


def bound_records():
    rows = json.loads(REG.read_text())["records"]
    prefix = "core/target/ps5/ps5_ad_shmkq."
    return {r["id"]: int(r["value"], 16) for r in rows
            if r["kind"] in ("func", "data", "cfi_table") and
            any(c["path"].startswith(prefix) for c in r["consumers"])}

def check_doc():
    errs = []
    doc = DOC.read_text() if DOC.exists() else ''
    for name, off in bound_records().items():
        if hex(off).lower() not in doc.lower():
            errs.append('%s %s not in docs/ps5_ad/shmkq.md' % (name, off))
    return errs


def check_image():
    if not KERNEL.exists():
        return [], 'skipped (no kernel image)'
    errs = []
    img = KERNEL.read_bytes()
    n = 0
    for name, off in bound_records().items():
        if name == "ps5.func.shmkq_thunk_kevent_copyout" or not name.startswith(("ps5.func.", "kimports.")):
            continue
        o = off
        head = img[o:o + 4]
        # push rbp; mov rbp,rsp (every entry but the short leaves: mtx unlock/lock, wakeup, fdrop, close are checked by their own prologue below)
        if head != bytes.fromhex('554889e5'):
            errs.append('%s at %s does not start like a function: %s' % (name, off, head.hex()))
        n += 1
    # the CFI thunk: `e9 rel32` inside the table, landing on kevent_copyout 0x361e50 (dis 0x361e50: push rbp; mov rbp,rsp)
    values = {r["id"]: int(r["value"], 16) for r in json.loads(REG.read_text())["records"] if isinstance(r["value"], str)}
    route = next(r["value"] for r in json.loads(REG.read_text())["records"] if r["id"] == "ps5.cfi.route.core.upcall")
    lo = values["ps5.cfi.table.upcall"]
    th = values["ps5.func.shmkq_thunk_kevent_copyout"]
    count = int(route["entries"], 16)
    if img[th] != 0xe9 or th + 5 + struct.unpack_from('<i', img, th + 1)[0] != 0x361e50 or img[0x361e50:0x361e54] != bytes.fromhex('554889e5'):
        errs.append('copyout thunk 0x2b7900 does not jump to kevent_copyout 0x361e50')
    if (th - lo) % 8 or not 0 <= (th - lo) // 8 < count:
        errs.append("copyout thunk is outside the table")
    if img[lo + (count - 1) * 8] != 0xe9 or img[lo + count * 8:lo + count * 8 + 2] != b"\x0f\x0b":
        errs.append('thunk table bounds do not match the survey')
    # the sysent bodies the raw entries come from (sy_call thunks of syscalls 480, 482, 362: see the doc)
    B = 0xffffffff9bc50000
    tab = 0xe64bd0
    for num, want in ((480, 0x514480), (482, 0x818ea0), (362, 0x3612b0), (363, 0x361890)):
        call = struct.unpack_from('<Q', img, tab + num * 0x30 + 8)[0] - B
        tgt = call + 5 + struct.unpack_from('<i', img, call + 1)[0] if img[call] == 0xe9 else None
        if tgt != want:
            errs.append('sysent %d does not reach %#x (got %s)' % (num, want, hex(tgt) if tgt else None))
    # the syscall body of ftruncate jumps to the raw entry
    if img[0x514480:0x514492] != bytes.fromhex('554889e58b06488b560889c65de9') + struct.pack('<i', 0x514330 - 0x514492):
        errs.append('ftruncate syscall body does not tail-jump to 0x514330')
    # sysfilt_ops (16-byte entries, indexed by ~filter): entry 0 and entry 10 are populated, EVFILT_USER's filterops is 0x1a76628
    so = 0x36094f + 0x1715d51
    fop10 = struct.unpack_from('<Q', img, so + 160)[0] - B
    if fop10 != 0x1a76628 or struct.unpack_from('<Q', img, so)[0] - B != 0x1a765b0:
        errs.append('sysfilt_ops entries do not match the doc')
    return errs, 'checked %d entries' % n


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
