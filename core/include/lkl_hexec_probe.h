/*
 * lkl_hexec_probe.h - which ELF headers are host programs, per platform (lkl_host_exec.h `probe`).  Pure functions over the first bytes of a file: the FreeBSD backend
 * (kmod/lkl_loader/lkl_hostfs.c), the PS5 backend (core/target/ps5/ps5_hostfs.c) and the host tests (tests/core_host_fs_host.c) all call these, so what the tests
 * check is what runs.
 *
 *   FreeBSD  a 64-bit little-endian x86-64 ELF executable or shared object whose EI_OSABI is ELFOSABI_FREEBSD (9): what the FreeBSD toolchain stamps on native programs.
 *   PS5      the same, or an ELF whose e_type is one of Sony's ET_SCE_* values (0xfe00 EXEC, 0xfe10 EXEC_ASLR, 0xfe18 DYNAMIC ... the 0xfe00-0xfeff range): a PS5 program
 *            is either built for the FreeBSD ABI the console's kernel speaks or signed in Sony's own type space.
 * A Linux ELF (EI_OSABI 0 / 3) is neither: the guest runs it as its own.
 */
#ifndef LKL_HEXEC_PROBE_H
#define LKL_HEXEC_PROBE_H

#include "lkl_host_exec.h"

#define LKL_HX_EI_CLASS   4u
#define LKL_HX_EI_DATA    5u
#define LKL_HX_EI_OSABI   7u
#define LKL_HX_ET_EXEC    2u
#define LKL_HX_ET_DYN     3u
#define LKL_HX_EM_X86_64  62u

/* 1 when hdr[0..len) is the start of a 64-bit LE x86-64 ELF; *type = e_type, *osabi = EI_OSABI. */
static inline int
lkl_hx_elf64_x86(const lkl_u8 *hdr, lkl_u32 len, lkl_u32 *type, lkl_u32 *osabi)
{
    if (len < 20 || hdr[0] != 0x7f || hdr[1] != 'E' || hdr[2] != 'L' || hdr[3] != 'F')
        return 0;
    if (hdr[LKL_HX_EI_CLASS] != 2 || hdr[LKL_HX_EI_DATA] != 1)
        return 0;
    if ((lkl_u32)(hdr[18] | hdr[19] << 8) != LKL_HX_EM_X86_64)
        return 0;
    *type = (lkl_u32)(hdr[16] | hdr[17] << 8);
    *osabi = hdr[LKL_HX_EI_OSABI];
    return 1;
}

static inline int
lkl_hexec_probe_freebsd(const lkl_u8 *hdr, lkl_u32 len)
{
    lkl_u32 type, osabi;

    if (!lkl_hx_elf64_x86(hdr, len, &type, &osabi))
        return 0;
    return osabi == LKL_HEXEC_ELFOSABI_FREEBSD && (type == LKL_HX_ET_EXEC || type == LKL_HX_ET_DYN);
}

static inline int
lkl_hexec_probe_ps5(const lkl_u8 *hdr, lkl_u32 len)
{
    lkl_u32 type, osabi;

    if (!lkl_hx_elf64_x86(hdr, len, &type, &osabi))
        return 0;
    if (type >= LKL_HEXEC_ET_SCE_FIRST && type <= LKL_HEXEC_ET_SCE_LAST)
        return 1;
    return osabi == LKL_HEXEC_ELFOSABI_FREEBSD && (type == LKL_HX_ET_EXEC || type == LKL_HX_ET_DYN);
}

#endif /* LKL_HEXEC_PROBE_H */
