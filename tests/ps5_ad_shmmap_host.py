#!/usr/bin/env python3
"""Host test of core/target/ps5/ps5_ad_shmmap.c (package shmmap): builds it with tests/ps5_ad_shmmap_host.c, runs it, then mutation-checks the test.

  baseline   gcc -O1 -std=gnu11 -Wall -Wextra -Werror, runs the scripted model of the Sony entries (exit 0 required).
  blob flags the adapter alone compiles with the blob's freestanding flags (-ffreestanding -fno-builtin -mno-sse ... -fPIC) and leaves only lkl_printf undefined.
  doc        every raw offset of the header appears in docs/ps5_ad/shmmap.md.
  image      when ~/ps5_kernel/kernel_1060.bin is readable (read-only): every raw entry starts like the function the doc says, the three data/CFI addresses are re-derived
             from the rip-relative operands of the Sony code, both CFI tables are bounded by ud2 and made of `e9` thunks, and (capstone) every instruction the adapter's
             offsets and call shapes were read from still decodes to the text recorded here.
  mutation   each deliberate break of the adapter must make the test fail (a surviving mutant fails this script).
Usage: python3 tests/ps5_ad_shmmap_host.py [--no-mutation]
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
SRC = ROOT / 'core/target/ps5/ps5_ad_shmmap.c'
HDR = ROOT / 'core/target/ps5/ps5_ad_shmmap.h'
TEST = ROOT / 'tests/ps5_ad_shmmap_host.c'
GEN = ROOT / "tools/ps5-fw-table-gen.py"
REG = ROOT / "ps5/fw/registry.json"
DOC = ROOT / 'docs/ps5_ad/shmmap.md'
KERNEL = Path.home() / 'ps5_kernel/kernel_1060.bin'

# (name, old text, new text[, file]): each must make the host test fail.
MUTANTS = [
    ('file type value', '#define DTYPE_SHM ps5_fw(PS5_FW_PS5_CONST_DTYPE_SHM)', '#define DTYPE_SHM ps5_fw(PS5_FW_PS5_CONST_DTYPE_KQUEUE)'),
    ('file type offset', '#define FILE_TYPE ps5_fw(PS5_FW_PS5_OFF_FILE_F_TYPE)', '#define FILE_TYPE ps5_fw(PS5_FW_HELPERS_IFACE_CLONE_OWNER_MAGIC_OFFSET)'),
    ('file data offset', '#define FILE_DATA ps5_fw(PS5_FW_KABI_OFFSET_FILE_F_DATA)', '#define FILE_DATA ps5_fw(PS5_FW_HELPERS_IFACE_CLONE_OWNER_MAGIC_OFFSET)'),
    ('shm_size offset', '#define SHMFD_SIZE ps5_fw(PS5_FW_PS5_OFF_SHMFD_SIZE)', '#define SHMFD_SIZE ps5_fw(PS5_FW_KABI_SIZE_CALLOUT)'),
    ('shm_object offset', '#define SHMFD_OBJECT ps5_fw(PS5_FW_PS5_OFF_SHMFD_OBJECT)', '#define SHMFD_OBJECT ps5_fw(PS5_FW_HELPERS_IFACE_CLONE_OWNER_MAGIC_OFFSET)'),
    ('shm_kmappings offset', '#define SHMFD_KMAP ps5_fw(PS5_FW_PS5_OFF_SHMFD_KMAPPINGS)', '#define SHMFD_KMAP ps5_fw(PS5_FW_HELPERS_IFACE_CLONE_OWNER_MAGIC_OFFSET)'),
    ('object lock offset', '#define OBJ_LOCK ps5_fw(PS5_FW_PS5_OFF_VM_OBJECT_LOCK_WORD)', '#define OBJ_LOCK ps5_fw(PS5_FW_HELPERS_IFACE_CLONE_OWNER_MAGIC_OFFSET)'),
    ('object type offset', '#define OBJ_TYPE ps5_fw(PS5_FW_PS5_OFF_VM_OBJECT_TYPE)', '#define OBJ_TYPE ps5_fw(PS5_FW_HELPERS_IFACE_CLONE_OWNER_MAGIC_OFFSET)'),
    ('pgo_haspage offset', '#define PGO_HASPAGE ps5_fw(PS5_FW_PS5_OFF_PAGEROPS_PGO_HASPAGE)', '#define PGO_HASPAGE ps5_fw(PS5_FW_HELPERS_IFACE_CLONE_OWNER_MAGIC_OFFSET)'),
    ('pgo_pageunswapped offset', '#define PGO_UNSWAPPED ps5_fw(PS5_FW_PS5_OFF_PAGEROPS_PGO_PAGEUNSWAPPED)', '#define PGO_UNSWAPPED ps5_fw(PS5_FW_HELPERS_IFACE_CLONE_OWNER_MAGIC_OFFSET)'),
    ('page phys offset', '#define PG_PHYS ps5_fw(PS5_FW_KABI_OFFSET_VM_PAGE_PHYS_ADDR)', '#define PG_PHYS ps5_fw(PS5_FW_HELPERS_IFACE_CLONE_OWNER_MAGIC_OFFSET)'),
    ('page busy offset', '#define PG_BUSY ps5_fw(PS5_FW_PS5_OFF_VM_PAGE_BUSY)', '#define PG_BUSY ps5_fw(PS5_FW_HELPERS_IFACE_CLONE_OWNER_MAGIC_OFFSET)'),
    ('page valid offset', '#define PG_VALID ps5_fw(PS5_FW_PS5_OFF_VM_PAGE_VALID)', '#define PG_VALID ps5_fw(PS5_FW_HELPERS_IFACE_CLONE_OWNER_MAGIC_OFFSET)'),
    ('page dirty offset', '#define PG_DIRTY ps5_fw(PS5_FW_PS5_OFF_VM_PAGE_DIRTY)', '#define PG_DIRTY ps5_fw(PS5_FW_HELPERS_IFACE_CLONE_OWNER_MAGIC_OFFSET)'),
    ('exclusive busy value', '#define PG_BUSY_EXCL ps5_fw(PS5_FW_PS5_CONST_PG_BUSY_EXCL)', '#define PG_BUSY_EXCL ps5_fw(PS5_FW_HELPERS_IFACE_CLONE_OWNER_MAGIC)'),
    ('unbusied value', '#define PG_BUSY_FREE ps5_fw(PS5_FW_PS5_CONST_PG_BUSY_FREE)', '#define PG_BUSY_FREE ps5_fw(PS5_FW_HELPERS_M_WAITOK)'),
    ('valid bits', '#define PG_BITS_ALL ps5_fw(PS5_FW_PS5_CONST_PG_BITS_ALL)', '#define PG_BITS_ALL ps5_fw(PS5_FW_HELPERS_M_WAITOK)'),
    ('unwire queue', '#define PQ_INACTIVE ps5_fw(PS5_FW_PS5_CONST_PQ_INACTIVE) ', '#define PQ_INACTIVE ps5_fw(PS5_FW_PS5_CONST_FFLAG_NONBLOCK) '),
    ('page lock stripe mask', '#define LOCK_STRIPE ps5_fw(PS5_FW_PS5_CONST_LOCK_STRIPE)', '#define LOCK_STRIPE ps5_fw(PS5_FW_HELPERS_M_WAITOK)'),
    ('page lock word offset', '#define LOCK_WORD_OFF ps5_fw(PS5_FW_PS5_OFF_LOCK_WORD_OFF)', '#define LOCK_WORD_OFF ps5_fw(PS5_FW_HELPERS_IFACE_CLONE_OWNER_MAGIC_OFFSET)'),
    ('page lock stripe shift', 'phys >> ps5_fw(PS5_FW_PS5_CONST_PAGE_LOCK_STRIPE_SHIFT)', 'phys >> ps5_fw(PS5_FW_PS5_CONST_PG_BUSY_EXCL)'),
    ('qenter batch', '#define QENTER_BATCH   32u', '#define QENTER_BATCH   64u'),
    ('cfi range one too long', 'return rot < (ps5_u64)n;', 'return rot <= (ps5_u64)n;'),
    ('cfi alignment lost', 'ps5_u64 rot = (d >> 3) | (d << 61);', 'ps5_u64 rot = d >> 3;'),
    ('cfi haspage unchecked', 'if (!cfi_member(haspage, raw.cfi_haspage_lo, raw.cfi_haspage_n) ||', 'if (0 ||'),
    ('cfi unswapped unchecked', '(unswapped != 0 && !cfi_member(unswapped, raw.cfi_unswapped_lo, raw.cfi_unswapped_n))) {', '0) {'),
    ('cfi null unswapped refused', '(unswapped != 0 && !cfi_member(', '(!cfi_member('),
    ('pager ops NULL accepted', '    if (ops == 0) {\n        ring("object pager has no ops");\n        return PS5_SHMMAP_EIO;\n    }\n', ''),
    ('grab flags', 'm = raw.page_grab(obj, pindex, grab);', 'm = raw.page_grab(obj, pindex, grab | 0x20);'),
    ('grab NULL not handled', '    if (m == 0)\n        return grab != 0 ? PS5_SHMMAP_EAGAIN : PS5_SHMMAP_ENOMEM;\n    if (*(volatile ps5_u32 *)(m + PG_VALID)', '    if (*(volatile ps5_u32 *)(m + PG_VALID)'),
    ('no-wait map sleeps', 'return map_range(fp, size, offset, memp, GRAB_NOWAIT);', 'return map_range(fp, size, offset, memp, 0);'),
    ('shortage answered as out of memory', 'return grab != 0 ? PS5_SHMMAP_EAGAIN : PS5_SHMMAP_ENOMEM;', 'return PS5_SHMMAP_ENOMEM;'),
    ('valid never checked', 'if (*(volatile ps5_u32 *)(m + PG_VALID) != PG_BITS_ALL) {', 'if (0) {'),
    ('haspage sense inverted', ' == 0) {      /* dis 0x8181b2', ' != 0) {      /* dis 0x8181b2'),
    ('getpages failure ignored', '!= 0) {      /* dis 0x8181ca', '== 99) {      /* dis 0x8181ca'),
    ('failed page not freed', '                raw.page_free(m);\n', '                (void)m;\n'),
    ('dirty marking lost', '    *(volatile ps5_u32 *)(m + PG_DIRTY) = PG_BITS_ALL;\n', ''),
    ('pageunswapped not called', '        ((void (*)(void *))unswapped)(m);', '        (void)unswapped;'),
    ('page not wired', '    raw.page_wire(m);\n', ''),
    ('wire without the page lock', '    page_lock(m);\n    raw.page_wire(m);\n    page_unlock(m);', '    raw.page_wire(m);'),
    ('page left busied', '    xunbusy(m);\n    *out = m;', '    (void)xunbusy;\n    *out = m;'),
    ('kmappings never raised', '    *(volatile int *)(shmfd + SHMFD_KMAP) += 1;', '    (void)shmfd;'),
    ('kmappings never dropped', '        *(volatile int *)(shmfd + SHMFD_KMAP) -= 1;', '        (void)shmfd;'),
    ('end bound off by one', '(ps5_u64)offset + (ps5_u64)size > shm_size) {', '(ps5_u64)offset + (ps5_u64)size >= shm_size) {'),
    ('end bound lost', 'if ((ps5_u64)offset >= shm_size || (ps5_u64)offset + (ps5_u64)size > shm_size) {', 'if ((ps5_u64)offset >= shm_size) {'),
    ('wrap check lost', '    if ((ps5_u64)offset + (ps5_u64)size < (ps5_u64)size)\n        return PS5_SHMMAP_EINVAL;\n', ''),
    ('zero size accepted', 'if (shmfd == 0 || memp == 0 || size == 0 || offset < 0)', 'if (shmfd == 0 || memp == 0 || offset < 0)'),
    ('NULL result slot accepted', 'if (shmfd == 0 || memp == 0 || size == 0 || offset < 0)', 'if (shmfd == 0 || size == 0 || offset < 0)'),
    ('unaligned offset accepted', 'if (((ps5_u64)offset & (PG_SZ - 1)) != 0) {', 'if (0) {'),
    ('unaligned offset silent', '        ring("offset is not a multiple of 16 KiB");\n', ''),
    ('page index range lost', '    if (first + n16 > 0xffffffffull)\n        return PS5_SHMMAP_EINVAL;\n', ''),
    ('map rounds the size down', 'n16 = ((ps5_u64)size + PG_SZ - 1) >> PG_SHIFT;\n    first =', 'n16 = ((ps5_u64)size) >> PG_SHIFT;\n    first ='),
    ('unmap rounds the size down', 'n16 = ((ps5_u64)size + PG_SZ - 1) >> PG_SHIFT;\n    raw.qremove(kva', 'n16 = ((ps5_u64)size) >> PG_SHIFT;\n    raw.qremove(kva'),
    ('first page index shift', 'first = (ps5_u64)offset >> PG_SHIFT;', 'first = (ps5_u64)offset >> 12;'),
    ('no guard page', 'base = raw.kva_alloc(n16 * PG_SZ + PG_SZ);', 'base = raw.kva_alloc(n16 * PG_SZ);'),
    ('window starts at the guard', '    kva = base + PG_SZ;', '    kva = base;'),
    ('guard left as it came', '    raw.qremove(base, 1);', '    (void)base;'),
    ('kva_alloc failure ignored', '    if (base == 0) {', '    if (0) {'),
    ('kva_free exact size (unmap)', 'raw.kva_free(kva - PG_SZ, n16 * PG_SZ + PG_SZ);', 'raw.kva_free(kva, n16 * PG_SZ);'),
    ('kva_free exact size (rollback)', 'raw.kva_free(base, n16 * PG_SZ + PG_SZ);', 'raw.kva_free(base, n16 * PG_SZ);'),
    ('rollback keeps the first batch mapped', '            if (done != 0)\n                raw.qremove(kva, (int)done);\n', ''),
    ('rollback unwires too few pages', 'pages_unwire(obj, shmfd, first, done + i, 1);', 'pages_unwire(obj, shmfd, first, done, 1);'),
    ('failure returns success', '            slot_release(slot);\n            return e;', '            slot_release(slot);\n            return 0;'),
    ('map result not stored', '    *memp = (void *)kva;\n', ''),
    ('table slot leaked on a bound error', '        obj_unlock(obj);\n        slot_release(slot);\n        return PS5_SHMMAP_EINVAL;', '        obj_unlock(obj);\n        return PS5_SHMMAP_EINVAL;'),
    ('table slot leaked by unmap', '    slot_release(slot);\n    return 0;\n}', '    return 0;\n}'),
    ('entry never published', '__atomic_store_n(&tab[slot].state, ST_USED, __ATOMIC_RELEASE);', '__atomic_store_n(&tab[slot].state, ST_FREE, __ATOMIC_RELEASE);'),
    ('entry forgets the first page', '    tab[slot].first = (ps5_u32)first;', '    tab[slot].first = 0;'),
    ('unmap ignores the address', ' || tab[i].kva != kva', ' || (tab[i].kva != kva && 0)'),
    ('unmap ignores the object', ' || tab[i].shmfd != shmfd', ' || (tab[i].shmfd != shmfd && 0)'),
    ('unmap ignores the size', ' || tab[i].size != size)', ' || (tab[i].size != size && 0))'),
    ('unmap without qremove', '    raw.qremove(kva, (int)n16);                                       /* dis 0x560ac7', '    /* dis 0x560ac7'),
    ('unmap without unwire', '    pages_unwire(obj, shmfd, first, n16, 1);\n    raw.kva_free(kva - PG_SZ', '    (void)first;\n    (void)obj;\n    raw.kva_free(kva - PG_SZ'),
    ('unwire without the page lock', '        page_lock(m);\n        (void)raw.page_unwire(m, PQ_INACTIVE);\n        page_unlock(m);', '        (void)raw.page_unwire(m, PQ_INACTIVE);'),
    ('unwire looks up the wrong page', 'raw.page_lookup(obj, first + i)', 'raw.page_lookup(obj, first * 0 + i)'),
    ('lost page not reported', '            lost = 1;\n', ''),
    ('object lock never released', '    raw.rw_wunlock(obj + OBJ_LOCK, 0, 0);', '    (void)obj;'),
    ('pages taken without the object lock', '        obj_lock(obj);\n        for (i = 0; i < k; i++) {', '        for (i = 0; i < k; i++) {'),
    ('qenter under the object lock', '        obj_unlock(obj);\n        if (e != 0) {', '        if (e != 0) {\n            obj_unlock(obj);'),
    ('statistics: live', '    PS5_STAT_INC(stats.live);\n', ''),
    ('statistics: maps', '    PS5_STAT_INC(stats.maps);\n', ''),
    ('install forgets shm_unmap', 'U64(imp->shm_unmap) = (ps5_u64)ps5_ki_shm_unmap;', '(void)imp;'),
    ('install forgets shm_map', 'U64(imp->shm_map) = (ps5_u64)ps5_ki_shm_map;', '(void)imp;'),
    ('install forgets pmap_kextract', 'U64(imp->pmap_kextract) = (ps5_u64)ps5_ki_pmap_kextract;', '(void)imp;'),
    ('kextract alters the address', 'return raw.pmap_kextract(va);', 'return raw.pmap_kextract(va & ~0xfffull);'),
    ('kextract alters the result', 'return raw.pmap_kextract(va);', 'return raw.pmap_kextract(va) & ~0xfffull;'),
]
# every raw offset of the header: a wrong one must fail the bind check of the test
for _m in re.finditer(r'#define\s+(PS5_SHMMAP_(?:RAW|DATA|CFI)_\w+)\s+(0x[0-9a-f]+)ull', HDR.read_text()):
    _line = re.search(r'^#define\s+' + _m.group(1) + r'\s+0x[0-9a-f]+ull', HDR.read_text(), re.M).group(0)
    MUTANTS.append(('bind offset ' + _m.group(1), _line, _line.replace(_m.group(2) + 'ull', hex(int(_m.group(2), 16) + 0x10) + 'ull'), HDR))
for _m in re.finditer(r'#define\s+(PS5_SHMMAP_CFI_\w+_N)\s+(0x[0-9a-f]+|\d+)u', HDR.read_text()):
    _line = re.search(r'^#define\s+' + _m.group(1) + r'\s+\S+u', HDR.read_text(), re.M).group(0)
    MUTANTS.append(('bind count ' + _m.group(1), _line, _line[:_line.rindex(_m.group(2))] + str(int(_m.group(2), 0) + 1) + 'u', HDR))

# (raw offset, bytes that start the function), from the image
PROLOGUES = {
    'RW_WLOCK': '554889e541574156', 'RW_WUNLOCK': '554889e541574156', 'MTX_LOCK': '554889e541574156', 'MTX_UNLOCK': '554889e541574156',
    'PAGE_LOOKUP': '554889e54883c778', 'PAGE_GRAB': '554889e541574156', 'PAGE_WIRE': 'f647620475498b47', 'PAGE_UNWIRE': '554889e541574156',
    'PAGE_FREE': '554889e5806762f7', 'PAGE_XUNBUSY': '554889e54156538b', 'PAGE_ZERO_INV': '554889e541574156', 'PAGER_GETPAGES': '554889e541574156',
    'KVA_ALLOC': '554889e5534883ec', 'KVA_FREE': '554889e5488d0d45', 'PMAP_QENTER': '554889e541574156', 'PMAP_QREMOVE': '4889f84889fa85f6',
    'PMAP_KEXTRACT': '8b353edd0c038b0d',
}
# (address, decoded text): the instructions the offsets / flags / call shapes of the adapter were read from (docs/ps5_ad/shmmap.md names each)
ANCHORS = [
    (0x818024, 'lea r13, [rdi + 0x18]'), (0x8180c0, 'call 0x7ecec0'), (0x8180db, 'movzx eax, byte ptr [r14 + 0x9d]'), (0x8180fc, 'mov r14, qword ptr [rax + 0x38]'),
    (0x818117, 'cmp rax, 0xd'), (0x818146, 'xor edx, edx'), (0x81814c, 'call 0xb851f0'), (0x81815b, 'cmp dword ptr [rax + 0x6c], -1'), (0x8181b2, 'call r13'),
    (0x8181bc, 'lea rsi, [rbp - 0x38]'), (0x8181c0, 'mov edx, 1'), (0x8181c5, 'xor ecx, ecx'), (0x8181c7, 'xor r8d, r8d'), (0x8181ca, 'call 0x49bcb0'),
    (0x8181e3, 'mov esi, 1'), (0x8181e8, 'call 0xb85760'), (0x8181f6, 'mov ecx, 1'), (0x8181fb, 'lock cmpxchg dword ptr [r14 + 0x5c], ecx'), (0x818207, 'call 0xb80e60'),
    (0x81821d, 'mov eax, dword ptr [rax + 0x30]'), (0x818220, 'shr eax, 0xf'), (0x818223, 'and eax, 0x3fc0'), (0x818228, 'lea rdi, [rax + r14 + 0x18]'),
    (0x8182c2, 'mov dword ptr [rdi + 0x70], 0xffffffff'), (0x8182d8, 'mov r14, qword ptr [rax + 0x40]'), (0x818303, 'cmp rax, 0x889'),
    (0x818429, 'mov ecx, dword ptr [r14 + 0x6c]'), (0x818470, 'call 0xb812d0'), (0x8184a0, 'mov ebx, 5'),
    (0x818519, 'lea r15, [rcx + 0x18]'), (0x818524, 'call 0x7ecec0'), (0x818563, 'cmp dword ptr [rax + 0x20], 0'), (0x818575, 'mov ebx, 0x10'),
    (0x81794b, 'mov rdi, qword ptr [rbx + 8]'), (0x818ab6, 'mov qword ptr [rax + 8], r13'),
    (0xb85267, 'mov edx, r14d'), (0xb8526a, 'call 0xb820f0'), (0xb85278, 'test r14w, r14w'), (0xb85312, 'test r14b, 0x20'), (0xb853a0, 'test r14d, 0x4200'),
    (0xb853b3, 'lock cmpxchg dword ptr [rbx + 0x5c], ecx'),
    (0xb84a2a, 'inc eax'), (0xb84a2c, 'mov dword ptr [rdi + 0x58], eax'), (0xb84a55, 'dec ecx'), (0xb84a57, 'mov dword ptr [rdi + 0x58], ecx'), (0xb84a8c, 'cmp sil, 0xff'),
    (0xb84a9d, 'test sil, sil'), (0xb84aa2, 'and byte ptr [rdi + 0x62], 0xbf'),
    (0xb81464, 'xor esi, esi'), (0xb81467, 'jmp 0xb84b60'), (0xb84c01, 'mov byte ptr [r13 + 0x66], 0'),
    (0x560901, 'movsxd rdi, r15d'), (0x560904, 'call 0x52a8b0'), (0x56091d, 'mov esi, 1'), (0x560925, 'call 0x8e3ed0'), (0x560976, 'mov edx, 0x220'),
    (0x56097b, 'call 0xb851f0'), (0x5609b3, 'call 0x8e3da0'), (0x560ac7, 'call 0x8e3ed0'), (0x560b06, 'call 0xb81750'), (0x560b35, 'mov esi, 0xff'), (0x560b3a, 'call 0xb84a30'),
    (0x560b8b, 'add rdi, -0x4000'), (0x560ba8, 'jmp 0x52a910'),
    (0x52a8c0, 'lea rsi, [rdi + 0x3fff]'), (0x52a8cb, 'mov edx, 0x2001'), (0x8e3dd8, 'lea ecx, [rdx*4]'),
    (0x3218d6, 'call 0x4eec40'), (0x3218df, 'call 0xb849e0'), (0x3218fe, 'call 0x4ef1d0'),
    (0x49bd1c, 'cmp dword ptr [rdi + 0x6c], -1'), (0x49bd27, 'call 0xb85760'),
    # pmap_kextract 0x8e3450: DMAP test, kernel page-table walk (16 KiB leaf and 2 MiB leaf), and the four consecutive 4 KiB PTEs pmap_qenter writes per group
    (0x8e3450, 'mov esi, dword ptr [rip + 0x30cdd3e]'), (0x8e3456, 'mov ecx, dword ptr [rip + 0x30cdd3c]'), (0x8e345c, 'movabs rdx, 0xffff800000000000'),
    (0x8e3469, 'shl rcx, 0x1e'), (0x8e346d, 'shl rax, 0x27'), (0x8e347a, 'sub rax, rcx'), (0x8e347d, 'jb 0x8e348d'), (0x8e3488, 'cmp rsi, rdi'), (0x8e348b, 'ja 0x8e34fe'),
    (0x8e3491, 'movsxd rsi, dword ptr [rip + 0x30cc8b4]'), (0x8e3498, 'movabs rax, 0xffffffffff000'), (0x8e34b6, 'shr rdx, 0x15'), (0x8e34c0, 'mov rdx, qword ptr [rsi + rdx*8]'),
    (0x8e34c4, 'test dl, dl'), (0x8e34c6, 'js 0x8e34e8'), (0x8e34cb, 'add rdx, rcx'), (0x8e34d0, 'and edi, 0x3fff'), (0x8e34d9, 'and ecx, 0xfe0'),
    (0x8e34df, 'and rax, qword ptr [rcx + rdx]'), (0x8e34e3, 'or rdi, rax'), (0x8e34e8, 'add rax, -0x1ff000'), (0x8e34ee, 'and edi, 0x1fffff'), (0x8e34fe, 'ret'),
    (0x8e3e63, 'mov qword ptr [r13], rax'), (0x8e3e67, 'lea rcx, [rax + 0x1000]'), (0x8e3e6e, 'lea rdx, [rax + 0x2000]'), (0x8e3e75, 'add rax, 0x3000'),
]
def registry_value(record_id):
    record = next(row for row in json.loads(REG.read_text())["records"] if row["id"] == record_id)
    return int(record["value"], 16)

# (address, expected target): rip-relative lea operands re-derived from the image bytes
LEA_TARGETS = [(0x8180e3, registry_value("ps5.data.shmmap_data_pager_ops"), 'pager table (uiomove_object)'), (0x49bcc8, registry_value("ps5.data.shmmap_data_pager_ops"), 'pager table (vm_pager_get_pages)'),
               (0x818210, registry_value("symbol.pa_lock"), 'page locks (uiomove_object)'), (0xb852c9, registry_value("symbol.pa_lock"), 'page locks (vm_page_grab)'), (0x560aeb, registry_value("symbol.pa_lock"), 'page locks (vm_thread_dispose)'),
               (0x8180f5, registry_value("ps5.cfi.table.shmmap_cfi_haspage"), 'haspage CFI base'), (0x8182e8, registry_value("ps5.cfi.table.shmmap_cfi_unswapped"), 'pageunswapped CFI base')]


def run(cmd, **kw):
    return subprocess.run(cmd, capture_output=True, text=True, **kw)


def build_and_run(tmp, src_text, hdr_text, name, *flags):
    """Build the test over (possibly mutated) copies of the adapter; returns (build_ok, run_rc, output)."""
    d = tmp / name
    d.mkdir()
    (d / 'ps5_ad_shmmap.c').write_text(src_text)
    (d / 'ps5_ad_shmmap.h').write_text(hdr_text)
    exe = d / 'test'
    cmd = [CC, '-I' + str(d), *FLAGS, *flags, str(d / 'ps5_ad_shmmap.c'), str(TEST), str(ROOT / "core/target/ps5/ps5_fw.c"), '-o', str(exe)]
    b = run(cmd)
    if b.returncode:
        return False, None, b.stderr
    r = run([str(exe), str(tmp / 'golden.bin')], timeout=120)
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
    prefix = "core/target/ps5/ps5_ad_shmmap."
    return {r["id"]: int(r["value"], 16) for r in rows
            if r["kind"] in ("func", "data", "cfi_table") and
            any(c["path"].startswith(prefix) for c in r["consumers"])}

def check_doc():
    errs = []
    doc = DOC.read_text() if DOC.exists() else ''
    for name, off in bound_records().items():
        if hex(off).lower() not in doc.lower():
            errs.append('%s %s not in docs/ps5_ad/shmmap.md' % (name, off))
    return errs


def check_image():
    if not KERNEL.exists():
        return [], 'skipped (no kernel image)'
    errs = []
    img = KERNEL.read_bytes()
    for key, want in PROLOGUES.items():
        name = {"MTX_LOCK": "kimports.mtx_lock_flags_", "MTX_UNLOCK": "kimports.mtx_unlock_flags_",
                "KVA_ALLOC": "kimports.kva_alloc", "KVA_FREE": "kimports.kva_free",
                "PMAP_QENTER": "kimports.pmap_qenter", "PMAP_QREMOVE": "kimports.pmap_qremove"}.get(key, "ps5.func.shmmap_" + key.lower())
        m = bound_records().get(name)
        if not m:
            errs.append('no raw offset %s in the header' % key)
            continue
        o = m
        if img[o:o + 8].hex() != want:
            errs.append('%s at %#x starts %s, expected %s' % (key, o, img[o:o + 8].hex(), want))
    try:
        import capstone
    except ImportError:
        return errs, 'prologues only (no capstone)'
    md = capstone.Cs(capstone.CS_ARCH_X86, capstone.CS_MODE_64)

    def at(a):
        for i in md.disasm(img[a:a + 16], a):
            return i
        return None

    for a, want in ANCHORS:
        i = at(a)
        got = ('%s %s' % (i.mnemonic, i.op_str)).strip() if i else None
        if got != want:
            errs.append('%#x decodes to %r, expected %r' % (a, got, want))
    for a, want, what in LEA_TARGETS:
        i = at(a)
        if i is None or i.mnemonic != 'lea' or 'rip' not in i.op_str:
            errs.append('%#x (%s) is not a rip-relative lea' % (a, what))
            continue
        disp = struct.unpack_from('<i', img, a + i.size - 4)[0]
        if a + i.size + disp != want:
            errs.append('%#x (%s) resolves to %#x, expected %#x' % (a, what, a + i.size + disp, want))
    for name, lo_id, n_id in (("haspage", "ps5.cfi.table.shmmap_cfi_haspage", "ps5.const.shmmap_cfi_haspage_n"),
                              ("pageunswapped", "ps5.cfi.table.shmmap_cfi_unswapped", "ps5.const.shmmap_cfi_unswapped_n")):
        values = {r["id"]: int(r["value"], 16) for r in json.loads(REG.read_text())["records"] if isinstance(r["value"], str)}
        lo, n = values[lo_id], values[n_id]
        if img[lo + n * 8:lo + n * 8 + 2] != b'\x0f\x0b' or img[lo - 8:lo - 6] not in (b'\x0f\x0b', b'\x90\x90'):
            errs.append('%s CFI table is not bounded by ud2 / padding' % name)
        thunks = sum(1 for k in range(n) if img[lo + k * 8] == 0xe9)
        if thunks != n:
            errs.append('%s CFI table has %d thunks of %d' % (name, thunks, n))
    return errs, 'checked %d prologues, %d instructions, %d rip-relative operands, 2 CFI tables' % (len(PROLOGUES), len(ANCHORS), len(LEA_TARGETS))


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
        ok, rc, out = build_and_run(tmp, src, hdr, 'smp', '-DLKL_SMP=1')
        print(out.strip())
        if not ok or rc != 0:
            errors.append('SMP baseline failed (build_ok=%s rc=%s)' % (ok, rc))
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
