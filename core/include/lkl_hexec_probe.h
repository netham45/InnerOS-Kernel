/*
 * lkl_hexec_probe.h - which ELF headers are host programs, per platform (lkl_host_exec.h `probe`).  Pure functions over the first bytes of a file: the FreeBSD backend
 * (kmod/lkl_loader/lkl_hostfs.c), the PS5 backend (core/target/ps5/ps5_hostfs.c) and the host tests (tests/core_host_fs_host.c) all call these, so what the tests
 * check is what runs.
 *
 *   FreeBSD  a 64-bit little-endian x86-64 ELF executable or shared object whose EI_OSABI is ELFOSABI_FREEBSD (9): what the FreeBSD toolchain stamps on native programs.
 *   PS5      the same, or an ELF whose e_type is one of Sony's ET_SCE_* values (0xfe00 EXEC, 0xfe10 EXEC_ASLR, 0xfe18 DYNAMIC ... the 0xfe00-0xfeff range): a PS5 program
 *            is either built for the FreeBSD ABI the console's kernel speaks or signed in Sony's own type space.
 * A Linux ELF (EI_OSABI 0 / 3) is neither: the guest runs it as its own.  The exception is a PS5 payload on the guest's own disk, which the SDK emits as an ordinary OSABI 0
 * ELF: lkl_hexec_probe_ps5_dyn recognises it by its Sony `*.sprx` DT_NEEDED entries (below).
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

/* Does the NUL separated DT_NEEDED list name a Sony module (`*.sprx`: libkernel_web.sprx, libSceLibcInternal.sprx, libSceNet.sprx ...)? */
static inline int
lkl_hx_needed_has_sprx(const char *needed, lkl_u32 len)
{
    lkl_u32 i = 0;

    while (i < len) {
        lkl_u32 n = 0;

        while (i + n < len && needed[i + n])
            n++;
        if (n > 5 && needed[i + n - 5] == '.' && needed[i + n - 4] == 's' && needed[i + n - 3] == 'p' && needed[i + n - 2] == 'r' && needed[i + n - 1] == 'x')
            return 1;
        i += n + 1;
    }
    return 0;
}

/*
 * A PS5 payload the guest holds on its own disk (ps5-payload-sdk: ftpsrv-ps5.elf and the like).  The SDK emits an ordinary x86-64 ELF, EI_OSABI 0 (System V), ET_DYN
 * with no PT_INTERP: the dynamic section is the only thing that tells it from a Linux static-pie, and it does: its DT_NEEDED entries are Sony modules (libkernel_web.sprx,
 * libSceLibcInternal.sprx, libSceNet.sprx for ftpsrv-ps5), which no Linux program has.  The caller (binfmt_host) has already established ET_EXEC / ET_DYN, x86-64 and NO PT_INTERP
 * (a Linux dynamic program, and a FreeBSD one, names its interpreter); `needed` is its DT_NEEDED list.  A FreeBSD OSABI file without an interpreter (a static FreeBSD program) is
 * claimed too, like on the host's tree.
 */
static inline int
lkl_hexec_probe_ps5_dyn(const lkl_u8 *hdr, lkl_u32 len, const char *needed, lkl_u32 needed_len)
{
    lkl_u32 type, osabi;

    if (!lkl_hx_elf64_x86(hdr, len, &type, &osabi))
        return 0;
    if (type != LKL_HX_ET_EXEC && type != LKL_HX_ET_DYN)
        return 0;
    if (osabi == LKL_HEXEC_ELFOSABI_FREEBSD)
        return 1;
    return needed != 0 && lkl_hx_needed_has_sprx(needed, needed_len);
}

#endif /* LKL_HEXEC_PROBE_H */
