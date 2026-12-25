#!/usr/bin/env python3
"""Host test of core/target/ps5/ps5_netprobe.c (the console probe of the bridge/device adapters, stage 6 rung 100) plus its mutation check.

Builds tests/ps5_netprobe_host.c (a FAKE KERNEL wired into a struct lkl_kimports: shm objects with kmappings/EBUSY/exact-entry unmap, the Sony fd table with the close-on-exec byte, socketpairs with
EOF/EPIPE/SIGPIPE, SCM_RIGHTS through control mbufs, a kqueue with oneshot/user events, socket upcalls) with `gcc -O1 -std=gnu11 -Wall -Wextra -Werror -DPS5_HOST_TEST=1 -DLKL_TARGET_PS5=1` against the real
probe and runs it ONCE: the clean run, fault injection at every kernel call of the probe (alone and with a second fault in the release path), one behavioural fault of the fake per check, missing
imports / kabi fields.  The ring text of every run is dumped; this script then checks it against ps5/expected/netprobe.ring:
  * the clean run emits EXACTLY the expected lines, in order, one pattern per ring line (and ps5/ring_expect.py's own matcher agrees: `ring_expect.check`);
  * every faulty run is REJECTED by the file (its forbidden `netprobe .* FAIL` pattern).
Also: the probe compiles with the blob's freestanding flags and leaves only the core's own symbols undefined (lkl_printf, the import table, the kabi), has no initialised data, and every ring line name
appears in docs/ps5_ad/netprobe.md.  Finally every deliberate break (mutant) of the probe must make the host test fail.
Usage: tests/ps5_netprobe_host.py [--no-mutants]
"""
import importlib.util
import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[1]
CC = os.environ.get('CORE_CC', 'gcc')
INC = ['core/include', 'core/entry', 'core/host', 'core/target/ps5', 'kernel/arch/lkl/include']
FLAGS = ['-O1', '-std=gnu11', '-Wall', '-Wextra', '-Werror', '-DPS5_HOST_TEST=1', '-DLKL_TARGET_PS5=1']
BLOB = ['-O2', '-std=gnu11', '-ffreestanding', '-fno-builtin', '-fno-tree-loop-distribute-patterns', '-fno-stack-protector', '-fvisibility=hidden', '-fPIC', '-mno-red-zone', '-mno-mmx',
        '-mno-sse', '-mno-sse2', '-mno-avx', '-msoft-float', '-fno-asynchronous-unwind-tables', '-Wall', '-Wextra', '-Werror', '-DLKL_TARGET_PS5=1']
SRC = ROOT / 'core/target/ps5/ps5_netprobe.c'
HDR = ROOT / 'core/target/ps5/ps5_netprobe.h'
TEST = ROOT / 'tests/ps5_netprobe_host.c'
GEN = ROOT / 'tools/ps5-fw-table-gen.py'
REG = ROOT / 'ps5/fw/registry.json'
RING = ROOT / 'ps5/expected/netprobe.ring'
DOC = ROOT / 'docs/ps5_ad/netprobe.md'

# (name, file 'c'|'h', old text, new text): each must change the source exactly once and make the host test fail
MUTANTS = [
    # ---- the descriptor table (Sony layout of fget / finstall) ----
    ('flag byte offset +0x31', 'c', '#define NP_FDT_FLAGS ps5_fw(PS5_FW_PS5_OFF_FILEDESC_TABLE_FLAGS)', '#define NP_FDT_FLAGS (ps5_fw(PS5_FW_PS5_OFF_FILEDESC_TABLE_FLAGS) + 1)'),
    ('flag byte offset +0x2f', 'c', '#define NP_FDT_FLAGS ps5_fw(PS5_FW_PS5_OFF_FILEDESC_TABLE_FLAGS)', '#define NP_FDT_FLAGS (ps5_fw(PS5_FW_PS5_OFF_FILEDESC_TABLE_FLAGS) - 1)'),
    ('entry stride 0x38', 'c', '#define NP_FDT_STRIDE ps5_fw(PS5_FW_PS5_SIZE_NP_FDT_STRIDE)', '#define NP_FDT_STRIDE (ps5_fw(PS5_FW_PS5_SIZE_NP_FDT_STRIDE) + 8)'),
    ('p_fd offset', 'c', '#define NP_PROC_P_FD ps5_fw(PS5_FW_PS5_OFF_NP_PROC_P_FD)', '#define NP_PROC_P_FD ps5_fw(PS5_FW_PS5_OFF_FILEDESC_TABLE_FLAGS)'),
    ('nfiles bound dropped', 'c', 'if (fdt == NULL || fd < 0 || (lkl_u32)fd >= *(const lkl_u32 *)fdt)', 'if (fdt == NULL || fd < 0)'),
    ('no table: not refused', 'c', '    if (fdp == NULL)\n        return -1;', ''),
    ('cloexec of one end only is enough', 'c', 'if (c0 != 1 || c1 != 1)', 'if (c0 != 1 && c1 != 1)'),
    ('cloexec not judged', 'c', 'if (c0 != 1 || c1 != 1)', 'if (0)'),
    # ---- shm ----
    ('shm object size 128 KiB', 'c', '#define NP_OBJ           (16 * NP_PAGE)', '#define NP_OBJ           (8 * NP_PAGE)'),
    ('shrink to the same size', 'c', '#define NP_OBJ_SHRUNK    (8 * NP_PAGE)', '#define NP_OBJ_SHRUNK    (16 * NP_PAGE)'),
    ('EBUSY value', 'c', '#define NP_EBUSY         16', '#define NP_EBUSY         17'),
    ('EINVAL value', 'c', '#define NP_EINVAL        22', '#define NP_EINVAL        21'),
    ('initial size not judged', 'c', 'if (e != 0 || size != 0 || (flags & 1u) == 0)', 'if (e != 0)'),
    ('writable flag not judged', 'c', 'if (e != 0 || size != 0 || (flags & 1u) == 0)', 'if (e != 0 || size != 0)'),
    ('size after truncate not judged', 'c', 'if (e != 0 || size != NP_OBJ)\n        return BAD(1, PS5_NETPROBE_SHM, "shm.info"', 'if (e != 0)\n        return BAD(1, PS5_NETPROBE_SHM, "shm.info"'),
    ('second mapping not distinct', 'c', 'if (e != 0 || mem == NULL || mem == np.s1_map[0])', 'if (e != 0 || mem == NULL)'),
    ('coherence read through the first mapping', 'c', 'bad = pat_check((const volatile lkl_u64 *)np.s1_map[1]);', 'bad = pat_check((const volatile lkl_u64 *)np.s1_map[0]);'),
    ('pattern never written', 'c', '    pat_fill((volatile lkl_u64 *)np.s1_map[0]);\n', ''),
    ('pattern covers 15 pages', 'c', 'for (p = 0; p < NP_OBJ / NP_PAGE; p++)\n        for (w = 0; w < NP_WORDS; w++)\n            if (m[', 'for (p = 0; p < NP_OBJ / NP_PAGE - 1; p++)\n        for (w = 0; w < NP_WORDS; w++)\n            if (m['),
    ('pattern ignores the page number', 'c', '((lkl_u64)(page + 1) * 0x0101010101010101ull) ^ ', '(lkl_u64)0 ^ '),
    ('shrink under mapping not judged', 'c', 'if (e != NP_EBUSY)\n        return BAD(1, PS5_NETPROBE_SHM, "shm.shrink_busy",', 'if (0)\n        return BAD(1, PS5_NETPROBE_SHM, "shm.shrink_busy",'),
    ('wrong-size unmap: any non-zero accepted', 'c', 'if (e != NP_EINVAL) {\n        if (e == 0)\n            np.s1_map[0] = NULL;', 'if (e == 0) {\n        if (e == 0)\n            np.s1_map[0] = NULL;'),
    ('wrong-size unmap uses the exact size', 'c', 'lki->shm_unmap(np.s1_fp, np.s1_map[0], NP_OBJ - NP_PAGE);', 'lki->shm_unmap(np.s1_fp, np.s1_map[0], NP_OBJ);'),
    ('second exact unmap not judged', 'c', 'if (e != NP_EINVAL)\n        return BAD(1, PS5_NETPROBE_SHM, "shm.unmap_twice"', 'if (0)\n        return BAD(1, PS5_NETPROBE_SHM, "shm.unmap_twice"'),
    ('second shrink check dropped', 'c', 'if (e != NP_EBUSY)\n        return BAD(1, PS5_NETPROBE_SHM, "shm.shrink_busy2"', 'if (0)\n        return BAD(1, PS5_NETPROBE_SHM, "shm.shrink_busy2"'),
    ('final shrink size not judged', 'c', 'if (e != 0 || size != NP_OBJ_SHRUNK)', 'if (e != 0)'),
    ('release does not unmap', 'c', '        e = lki->shm_unmap(np.s1_fp, np.s1_map[k], NP_OBJ);\n        if (e != 0)\n            e = lki->shm_unmap', '        e = 0;\n        if (e != 0)\n            e = lki->shm_unmap'),
    ('release does not retry the unmap', 'c', '        if (e != 0)\n            e = lki->shm_unmap(np.s1_fp, np.s1_map[k], NP_OBJ);        /* once more', '        if (0)\n            e = lki->shm_unmap(np.s1_fp, np.s1_map[k], NP_OBJ);        /* once more'),
    ('release drops the file under a failed unmap', 'c', '    if (eu == 0)\n        rel_drop(td, &np.s1_fp);', '    rel_drop(td, &np.s1_fp);'),
    ('release never drops the file', 'c', '    if (eu == 0)\n        rel_drop(td, &np.s1_fp);', '    (void)eu;'),
    ('release never closes the object descriptor', 'c', '    ec = rel_close(td, &np.s1_fd);\n    if (eu != 0 || ec != 0)', '    ec = 0;\n    if (eu != 0 || ec != 0)'),
    ('release ignores an unmap failure', 'c', 'if (eu != 0 || ec != 0)\n        return BAD(1, PS5_NETPROBE_SHM, "shm.release"', 'if (ec != 0)\n        return BAD(1, PS5_NETPROBE_SHM, "shm.release"'),
    # ---- pair ----
    ('socketpair without CLOEXEC', 'c', 'NP_SOCK_STREAM | NP_SOCK_NONBLOCK | NP_SOCK_CLOEXEC, 0, rsv)', 'NP_SOCK_STREAM | NP_SOCK_NONBLOCK, 0, rsv)'),
    ('SO_NOSIGPIPE value', 'c', '#define NP_SO_NOSIGPIPE ps5_fw(PS5_FW_PS5_CONST_SO_NOSIGPIPE_BIT)', '#define NP_SO_NOSIGPIPE ps5_fw(PS5_FW_PS5_CONST_MSG_NOSIGNAL_BIT)'),
    ('SO_NOSIGPIPE on one end only', 'c', 'for (k = 0; k < 2; k++) {\n        e = lki->kern_setsockopt', 'for (k = 0; k < 1; k++) {\n        e = lki->kern_setsockopt'),
    ('writev resid not judged', 'c', 'if (e != 0 || resid != 0)\n        return BAD(2, PS5_NETPROBE_PAIR, "pair.write"', 'if (e != 0)\n        return BAD(2, PS5_NETPROBE_PAIR, "pair.write"'),
    ('read data not compared', 'c', 'if (e != 0 || resid != 0 || !lkl_equal(buf, msg, sizeof(msg)))', 'if (e != 0 || resid != 0)'),
    ('EOF read not judged', 'c', 'if (e != 0 || resid != (long)sizeof(buf))', 'if (0)'),
    ('EOF: the peer is not closed', 'c', '    e = rel_close(td, &np.s2_fd[0]);\n    if (e != 0)\n        return BAD(2, PS5_NETPROBE_PAIR, "pair.eof", e, " close rc=%d\\n", e);', '    e = 0;'),
    ('EPIPE value', 'c', '#define NP_EPIPE         32', '#define NP_EPIPE         31'),
    ('SIGPIPE bit', 'c', '>> (NP_SIGPIPE - 1)) & 1u', '>> (NP_SIGPIPE - 2)) & 1u'),
    ('pending SIGPIPE ignored', 'c', 'if (e != NP_EPIPE || (before == 0 && after != 0))', 'if (e != NP_EPIPE)'),
    ('pending before is blamed', 'c', 'if (e != NP_EPIPE || (before == 0 && after != 0))', 'if (e != NP_EPIPE || after != 0)'),
    ('siglist offset ignored', 'c', 'if (kab->thread_td_siglist == LKL_KABI_ABSENT)\n        return -1;\n    return (int)((__atomic_load_n((const lkl_u32 *)((const lkl_u8 *)td + kab->thread_td_siglist)', 'if (kab->thread_td_siglist == LKL_KABI_ABSENT)\n        return -1;\n    return (int)((__atomic_load_n((const lkl_u32 *)((const lkl_u8 *)td + 0xa8)'),
    ('release leaves the second end open', 'c', '    const int e1 = rel_close(td, &np.s2_fd[1]);\n\n    if (e0 != 0 || e1 != 0)\n        return BAD(2', '    const int e1 = 0;\n\n    if (e0 != 0 || e1 != 0)\n        return BAD(2'),
    # ---- rights ----
    ('control mbuf size', 'c', 'void *m = lki->m_get2((int)space, NP_M_WAITOK, NP_MT_CONTROL, 0);', 'void *m = lki->m_get2((int)space - 8, NP_M_WAITOK, NP_MT_CONTROL, 0);'),
    ('control type MT_DATA', 'c', '#define NP_MT_CONTROL    14', '#define NP_MT_CONTROL    1'),
    ('cmsg_len 16', 'c', 'lkl_u32 len = (lkl_u32)ps5_fw(PS5_FW_PS5_SIZE_CMSGHDR_RIGHTS), level', 'lkl_u32 len = (lkl_u32)ps5_fw(PS5_FW_PS5_OFF_CMSGHDR_DATA), level'),
    ('cmsg level 0', 'c', 'level = NP_SOL_SOCKET, type = NP_SCM_RIGHTS;\n    void *m', 'level = 0, type = NP_SCM_RIGHTS;\n    void *m'),
    ('fd at offset 12', 'c', 'copy_out(d + ps5_fw(PS5_FW_PS5_OFF_CMSGHDR_DATA), &fd, sizeof(fd));', 'copy_out(d + ps5_fw(PS5_FW_PS5_SIZE_CMSGHDR_HEADER), &fd, sizeof(fd));'),
    ('sendit flags without NOSIGNAL', 'c', 'NP_MSG_DONTWAIT | NP_MSG_NOSIGNAL, ctl,', 'NP_MSG_DONTWAIT, ctl,'),
    ('sendit send retval not judged', 'c', 'if (e != 0 || retval0(td) != 1)\n        return BAD(3, PS5_NETPROBE_RIGHTS, "rights.send"', 'if (e != 0)\n        return BAD(3, PS5_NETPROBE_RIGHTS, "rights.send"'),
    ('sent byte not compared', 'c', 'if (e != 0 || resid != 0 || got != data || control == NULL)', 'if (e != 0 || resid != 0 || control == NULL)'),
    ('control NULL accepted', 'c', 'if (e != 0 || resid != 0 || got != data || control == NULL)', 'if (e != 0 || resid != 0 || got != data)'),
    ('receive does not start with a NULL control', 'c', '    control = NULL;\n    e = lki->soreceive', '    e = lki->soreceive'),
    ('received descriptors collected only after the checks', 'c', '    nfd = rights_walk(td, control, &ncmsg, &nrights);   /* soreceive', '    nfd = 1, ncmsg = 1, nrights = 1;   /* soreceive'),
    ('chain: two descriptors accepted', 'c', 'if (nfd != 1 || ncmsg != 1 || nrights != 1 || np.s3_rfd[0] < 0)', 'if (nfd < 1 || ncmsg != 1 || nrights != 1 || np.s3_rfd[0] < 0)'),
    ('chain: foreign level accepted', 'c', 'if (level == NP_SOL_SOCKET && type == NP_SCM_RIGHTS && clen > data_off)', 'if (type == NP_SCM_RIGHTS && clen > data_off)'),
    ('chain: only the first mbuf is walked', 'c', '        next = *(void *const *)((const lkl_u8 *)m + kab->mbuf_m_next);', '        next = NULL;'),
    ('chain: extra descriptors not closed', 'c', '                    else\n                        (void)lki->kern_close(td, fd);\n                    nfd++;', '                    nfd++;'),
    ('received file not checked for DTYPE_SHM', 'c', '        e = lki->shm_file_info(np.s3_fpr, &size, &flags);\n    if (e != 0)\n        return BAD(3, PS5_NETPROBE_RIGHTS, "rights.file", e,', '        e = 0;\n    if (e != 0)\n        return BAD(3, PS5_NETPROBE_RIGHTS, "rights.file", e,'),
    ('received file identity not checked', 'c', 'if (np.s3_fpr != np.s3_fps)', 'if (0)'),
    ('release leaks the control chain', 'c', '    if (np.s3_recv != NULL) {\n        lki->m_freem(np.s3_recv);\n        np.s3_recv = NULL;\n    }', ''),
    ('release leaks the unsent control mbuf', 'c', '    if (np.s3_ctl != NULL) {\n        lki->m_freem(np.s3_ctl);\n        np.s3_ctl = NULL;\n    }', ''),
    ('release never closes the received descriptor', 'c', 'if (np.s3_rfd[i] >= 0 && rel_close(td, &np.s3_rfd[i]) != 0)', 'if (0)'),
    ('release drops the received file twice', 'c', '    rel_drop(td, &np.s3_fpr);\n    for (i = 0; i < NP_MAXFD; i++)', '    rel_drop(td, &np.s3_fpr);\n    (void)lki->fdrop(np.s3_fps, td);\n    for (i = 0; i < NP_MAXFD; i++)'),
    ('release never drops the sent file reference', 'c', '    rel_drop(td, &np.s3_fps);\n    e[1]', '    e[1]'),
    ('release never drops the receiving socket reference', 'c', '    rel_drop(td, &np.s3_fpb);\n', ''),
    ('release never closes the object descriptor (step 3)', 'c', '    e[1] = rel_close(td, &np.s3_obj);', '    e[1] = 0;'),
    # ---- kq ----
    ('kq cookie', 'c', '#define NP_KQ_COOKIE     0x5a17ul', '#define NP_KQ_COOKIE     0x5a18ul'),
    ('first poll with the data already there', 'c', '    lkl_zero(ev, sizeof(ev));\n    n = lki->kq_op(td, LKL_KQ_WAIT, np.s4_kq, -1, NULL, ev, 8, 0);', '    e = io_write(td, np.s4_pair[1], &byte, 1, &resid);\n    lkl_zero(ev, sizeof(ev));\n    n = lki->kq_op(td, LKL_KQ_WAIT, np.s4_kq, -1, NULL, ev, 8, 0);'),
    ('poll with a 1 s timeout', 'c', 'np.s4_kq, -1, NULL, ev, 8, 0);\n    if (n != 0)', 'np.s4_kq, -1, NULL, ev, 8, 1000);\n    if (n != 0)'),
    ('event count not judged', 'c', 'if (n != 1 || (unsigned long)ev[0].udata != NP_KQ_COOKIE', 'if (n < 1 || (unsigned long)ev[0].udata != NP_KQ_COOKIE'),
    ('event cookie not judged', 'c', '|| (unsigned long)ev[0].udata != NP_KQ_COOKIE ||', '||'),
    ('event error flag not judged', 'c', '(ev[0].flags & LKL_KQ_EV_ERROR) != 0 || ev[0].data < 1', 'ev[0].data < 1'),
    ('event data not judged', 'c', '(ev[0].flags & LKL_KQ_EV_ERROR) != 0 || ev[0].data < 1', '(ev[0].flags & LKL_KQ_EV_ERROR) != 0'),
    ('wake not triggered', 'c', '    e = lki->kq_op(td, LKL_KQ_WAKE, np.s4_kq, -1, NULL, NULL, 0, 0);\n    if (e != 0)', '    e = 0;\n    if (e != 0)'),
    ('wake time not judged', 'c', 'if (n != 0 || ms >= NP_WAKE_MAX_MS)', 'if (n != 0)'),
    ('wake wait timeout 3 s', 'c', 'np.s4_kq, -1, NULL, ev, 8, 1000);\n    ms = now_ms() - t0;', 'np.s4_kq, -1, NULL, ev, 8, 3000);\n    ms = now_ms() - t0;'),
    ('wake wait without a timeout', 'c', 'np.s4_kq, -1, NULL, ev, 8, 1000);\n    ms = now_ms() - t0;', 'np.s4_kq, -1, NULL, ev, 8, -1);\n    ms = now_ms() - t0;'),
    ('del not issued', 'c', '    e = lki->kq_op(td, LKL_KQ_DEL, np.s4_kq, np.s4_pair[0], NULL, NULL, 0, 0);\n    if (e != 0)', '    e = 0;\n    if (e != 0)'),
    ('release never closes the kqueue', 'c', '    const int ek = rel_close(td, &np.s4_kq);', '    const int ek = 0;'),
    ('release never closes the socketpair (step 4)', 'c', '    const int e0 = rel_close(td, &np.s4_pair[0]);\n    const int e1 = rel_close(td, &np.s4_pair[1]);\n\n    if (ek', '    const int e0 = 0;\n    const int e1 = 0;\n\n    if (ek'),
    # ---- upcall ----
    ('upcall waitflag not judged', 'c', 'np.up_calls != 1 || np.up_wait != 1 ||', 'np.up_calls != 1 ||'),
    ('upcall argument not judged', 'c', ' || np.up_arg != (void *)NP_UP_COOKIE || np.up_so != np.s5_so', ' || np.up_so != np.s5_so'),
    ('upcall socket not judged', 'c', ' || np.up_so != np.s5_so)\n        return BAD(5', ')\n        return BAD(5'),
    ('upcall call count not judged', 'c', 'if (np.up_calls != 1 || np.up_wait != 1', 'if (np.up_calls < 1 || np.up_wait != 1'),
    ('upcall armed on the send buffer', 'c', 'lki->soupcall_set(np.s5_so, (int)kab->k_SO_RCV, np_upcall, (void *)NP_UP_COOKIE);', 'lki->soupcall_set(np.s5_so, (int)kab->k_SO_SND, np_upcall, (void *)NP_UP_COOKIE);'),
    ('upcall never cleared in flow', 'c', '    np.s5_armed = 0;\n    lki->soupcall_clear(np.s5_so, (int)kab->k_SO_RCV);\n    e = io_write', '    e = io_write'),
    ('second write not judged', 'c', 'if (e != 0 || resid != 0 || np.up_calls != 1)\n        return BAD(5, PS5_NETPROBE_UPCALL, "upcall.clear"', 'if (e != 0 || resid != 0)\n        return BAD(5, PS5_NETPROBE_UPCALL, "upcall.clear"'),
    ('upcall write comes from the armed end', 'c', 'e = io_write(td, np.s5_pair[1], &byte, 1, &resid);\n    if (e != 0 || resid != 0)\n        return BAD(5, PS5_NETPROBE_UPCALL, "upcall.fire"', 'e = io_write(td, np.s5_pair[0], &byte, 1, &resid);\n    if (e != 0 || resid != 0)\n        return BAD(5, PS5_NETPROBE_UPCALL, "upcall.fire"'),
    ('release does not disarm a failed step', 'c', '    if (np.s5_armed) {\n        np.s5_armed = 0;\n        lki->soupcall_clear(np.s5_so, (int)kab->k_SO_RCV);', '    if (0) {\n        np.s5_armed = 0;\n        lki->soupcall_clear(np.s5_so, (int)kab->k_SO_RCV);'),
    ('release closes before it disarms', 'c', '    if (np.s5_armed) {\n        np.s5_armed = 0;\n        lki->soupcall_clear(np.s5_so, (int)kab->k_SO_RCV);        /* before any descriptor goes: a close would wake the handler (EOF) */\n    }\n    rel_drop(td, &np.s5_fp);\n    e0 = rel_close(td, &np.s5_pair[0]);\n    e1 = rel_close(td, &np.s5_pair[1]);', '    rel_drop(td, &np.s5_fp);\n    e0 = rel_close(td, &np.s5_pair[0]);\n    e1 = rel_close(td, &np.s5_pair[1]);\n    if (np.s5_armed) {\n        np.s5_armed = 0;\n        lki->soupcall_clear(np.s5_so, (int)kab->k_SO_RCV);\n    }'),
    ('release never drops the upcall socket file', 'c', '    rel_drop(td, &np.s5_fp);\n    e0 = rel_close(td, &np.s5_pair[0]);', '    e0 = rel_close(td, &np.s5_pair[0]);'),
    # ---- the probe's frame ----
    ('a failed step does not stop the probe', 'c', '        if (r != 0) \\\n            goto done; \\', '        if (0) \\\n            goto done; \\'),
    ('release error swallowed', 'c', '            if (r == 0) \\\n                r = rr; \\', '            (void)rr; \\'),
    ('step order: upcall before kq', 'c', '    STEP(4, s4_body, s4_release);\n    STEP(5, s5_body, s5_release);', '    STEP(5, s5_body, s5_release);\n    STEP(4, s4_body, s4_release);'),
    ('imports step skipped', 'c', '    r = step_imports();\n    if (r != 0)\n        goto done;', '    r = 0;'),
    ('a missing import is not named', 'c', '    if (!lki->kq_op) return "kq_op";', ''),
    ('nanouptime not required', 'c', '    if (!lki->nanouptime) return "nanouptime";', ''),
    ('kabi mbuf not required', 'c', 'kab->mbuf_m_next == LKL_KABI_ABSENT ||', 'kab->mbuf_m_next == 0x12345u ||'),
    ('fail word: step code', 'c', 'return code | ((chk & 0xff) << 8) | ((detail & 0xffff) << 16);', 'return code | ((detail & 0xffff) << 16);'),
    ('fail word: ordinal', 'c', 'return code | ((chk & 0xff) << 8) |', 'return code | ((chk & 0x7f) << 9) |'),
    ('done line missing', 'c', '        lkl_printf("ps5: netprobe done ok\\n");', '        (void)0;'),
    ('stale state across runs', 'c', '    np_reset();\n    r = step_imports();', '    r = step_imports();'),
    ('result codes: UPCALL', 'h', '#define PS5_NETPROBE_UPCALL  6 ', '#define PS5_NETPROBE_UPCALL  7 '),
]


def run(cmd, **kw):
    return subprocess.run(cmd, capture_output=True, text=True, **kw)


def build(workdir, out, src_text, hdr_text, strict=True):
    flags = FLAGS if strict else [f for f in FLAGS if f != '-Werror']      # a mutant that only breaks the warning-free build is not a kill
    d = Path(workdir)
    (d / 'ps5_netprobe.c').write_text(src_text)
    (d / 'ps5_netprobe.h').write_text(hdr_text)
    cmd = [CC, *flags, '-I' + str(d), *['-I' + str(ROOT / i) for i in INC], str(d / 'ps5_netprobe.c'), str(TEST), str(ROOT / 'core/target/ps5/ps5_fw.c'), '-o', str(out)]
    return run(cmd)


def load_ring_expect():
    try:
        spec = importlib.util.spec_from_file_location('ring_expect', ROOT / 'ps5/ring_expect.py')
        mod = importlib.util.module_from_spec(spec)
        sys.path.insert(0, str(ROOT / 'ps5'))
        spec.loader.exec_module(mod)
        return mod.check
    except Exception:                                    # core_ring unimportable: the same rules, reimplemented (ps5/ring_expect.py check())
        def check(lines, expected_text):
            expected, forbidden = [], []
            for raw in expected_text.splitlines():
                text = raw.rstrip()
                if not text or text.lstrip().startswith('#'):
                    continue
                (forbidden if text.startswith('!') else expected).append(re.compile(text[1:] if text.startswith('!') else text))
            problems, position = [], 0
            for pattern in expected:
                for index in range(position, len(lines)):
                    if pattern.search(lines[index]):
                        position = index + 1
                        break
                else:
                    problems.append(f'missing (in order): /{pattern.pattern}/')
            for pattern in forbidden:
                for line in lines:
                    if pattern.search(line):
                        problems.append(f'forbidden /{pattern.pattern}/ matched: {line[:160]}')
                        break
            return problems
        return check


def parse_dump(text):
    sections, name = {}, None
    for line in text.splitlines():
        if line.startswith('== '):
            name = line[3:]
            sections[name] = []
        elif name is not None:
            sections[name].append(line)
    return sections


def clean_ring_errors(dump_text):
    """The clean run against ps5/expected/netprobe.ring: one pattern per ring line, in order, and ring_expect's own matcher agrees."""
    errs = []
    expected = RING.read_text()
    check = load_ring_expect()
    patterns = [re.compile(l.rstrip()) for l in expected.splitlines() if l.strip() and not l.lstrip().startswith('#') and not l.startswith('!')]
    forbidden = [l for l in expected.splitlines() if l.startswith('!')]
    if forbidden != ['!netprobe .* FAIL']:
        errs.append('ps5/expected/netprobe.ring must end with the single forbidden pattern !netprobe .* FAIL')
    sections = parse_dump(dump_text)
    clean = [k for k in sections if k.startswith('clean ')]
    if len(clean) != 1:
        return errs + ['no clean section in the host test dump']
    lines = [l for l in sections[clean[0]] if l.strip()]
    if len(lines) != len(patterns):
        errs.append(f'clean run: {len(lines)} ring lines, {len(patterns)} expected patterns')
    for i, (line, pat) in enumerate(zip(lines, patterns)):
        if not pat.search(line):
            errs.append(f'clean run line {i + 1}: /{pat.pattern}/ does not match: {line}')
    for p in check(lines, expected):
        errs.append('clean run rejected by ring_expect.check: ' + p)
    return errs


def check_ring_file(dump_text):
    errs = clean_ring_errors(dump_text)
    expected = RING.read_text()
    check = load_ring_expect()
    sections = parse_dump(dump_text)
    faulty = [k for k in sections if not k.startswith('clean ')]
    if len(faulty) < 100:
        errs.append(f'only {len(faulty)} faulty runs dumped')
    for k in faulty:
        if not check([l for l in sections[k] if l.strip()], expected):
            errs.append(f'faulty run accepted by the .ring file: {k}')
    return errs


def check_blob(tmp):
    obj = tmp / 'blob.o'
    b = run([CC, *BLOB, *['-I' + str(ROOT / i) for i in INC], '-c', str(SRC), '-o', str(obj)])
    if b.returncode:
        return ['blob-flag build failed: ' + b.stderr]
    nm = run(['nm', '-u', str(obj)]).stdout.split()
    undefined = sorted(x for x in nm if x != 'U')
    errs = [] if undefined == ['_GLOBAL_OFFSET_TABLE_', 'lkl_core_imports', 'lkl_core_kabi', 'lkl_printf', 'ps5_fw_scalars'] else ['undefined symbols in the blob build: %s' % undefined]
    size = run(['size', '-A', str(obj)]).stdout
    for name, nbytes in re.findall(r'^(\.\S+)\s+(\d+)\s+\d+\s*$', size, re.M):
        if name.startswith(('.data', '.init_array')) and int(nbytes):
            errs.append(f'initialised data in the probe: {name} {nbytes}')
    section = ''
    for line in run(['objdump', '-r', str(obj)]).stdout.splitlines():
        m = re.match(r'RELOCATION RECORDS FOR \[(\S+)\]', line)
        if m:
            section = m.group(1)
        elif re.match(r'[0-9a-f]+ R_X86_64', line) and section.startswith(('.data', '.rodata', '.init_array')):
            errs.append(f'relocation in {section} (the blob is relocated at first entry: none allowed): {line}')
    return errs


def check_doc(dump_text):
    doc = DOC.read_text() if DOC.exists() else ''
    errs = []
    names = set(re.findall(r'^ps5: netprobe \d (\S+) ok', dump_text.split('== ')[1], re.M)) if dump_text else set()
    for name in sorted(names):
        if '`' + name + '`' not in doc:
            errs.append(f'docs/ps5_ad/netprobe.md has no row for the check `{name}`')
    for need in ('PS5_E_NETPROBE', '30', 'ram_arg == PS5_NETPROBE_RUNG', 'ps5_netprobe(td)', 'ps5/expected/netprobe.ring'):
        if need not in doc:
            errs.append(f'docs/ps5_ad/netprobe.md lacks `{need}`')
    return errs


def main():
    mutants = '--no-mutants' not in sys.argv
    src, hdr = SRC.read_text(), HDR.read_text()
    with tempfile.TemporaryDirectory(prefix='ps5-netprobe-') as t:
        tmp = Path(t)
        golden = tmp / 'golden.bin'
        generated = run([sys.executable, str(GEN), '--check', '--registry', str(REG), '--golden-table', str(golden)])
        if generated.returncode:
            print('GOLDEN TABLE FAILED\n' + generated.stderr)
            return 1
        (tmp / 'base').mkdir()
        b = build(tmp / 'base', tmp / 'test', src, hdr)
        if b.returncode:
            print('BUILD FAILED\n' + b.stderr)
            return 1
        dump = tmp / 'ring.dump'
        r = run([str(tmp / 'test'), str(dump), str(golden)], timeout=300)
        print(r.stdout + r.stderr, end='')
        if r.returncode:
            print('host test FAILED')
            return 1
        dump_text = dump.read_text()
        errs = check_ring_file(dump_text) + check_blob(tmp) + check_doc(dump_text)
        for e in errs:
            print('FAIL', e)
        if errs:
            return 1
        print('ring file, blob build and doc: OK')
        if mutants:
            survivors = []
            for i, (name, which, old, new) in enumerate(MUTANTS):
                text = src if which == 'c' else hdr
                if text.count(old) != 1:
                    print(f'MUTANT NOT APPLICABLE ({text.count(old)} matches): {name}')
                    survivors.append(name)
                    continue
                d = tmp / f'm{i}'
                d.mkdir()
                s2, h2 = (text.replace(old, new), hdr) if which == 'c' else (src, text.replace(old, new))
                bm = build(d, d / 'test', s2, h2, strict=False)
                if bm.returncode:
                    continue                                                  # a build error kills the mutant
                try:
                    dumpfile = d / 'ring.dump'
                    rm = run([str(d / 'test'), str(dumpfile), str(golden)], timeout=120)
                    killed = rm.returncode != 0 or (dumpfile.exists() and bool(clean_ring_errors(dumpfile.read_text())))     # a changed clean ring is a kill too
                except subprocess.TimeoutExpired:
                    killed = True
                if not killed:
                    print('MUTANT SURVIVED:', name)
                    survivors.append(name)
            print(f'{len(MUTANTS)} mutants, {len(survivors)} survivors')
            if survivors:
                return 1
    print('ps5_netprobe_host: OK')
    return 0


if __name__ == '__main__':
    sys.exit(main())
