/* SPDX-License-Identifier: GPL-2.0 */
/*
 * wine_patch.h - the pure part of the stock-Wine transition patch (docs/KERNEL_LKL_SEGMENT_ABI.md section 14; user ruling 2026-12-04, AGENTS.md).
 * No kernel headers: tests/core_wine_patch_host.c compiles this file.
 *
 * When the kernel completes a decoded user #GP for Wine (ext_user/ldt.c lkl_segemu_apply) and the boot parameter lkl_wine_patch=1 is set, it may make the
 * NEXT transitions of the same code not fault.  Only two byte-exact templates of Wine 11.0 qualify, compared at fixed offsets before the instruction the
 * core already decoded (a comparison, never a scan or a backwards decode):
 *
 *  FS  the 13 bytes before `8e e2` / `8e e0` (movw %dx|%ax,%fs) are
 *          66 41 8b 95|85 <disp32>   movw disp32(%r13),%dx|%ax
 *          66 85 d2|c0               testw %dx,%dx | %ax,%ax
 *          74 02                     jz over the load
 *      (dlls/ntdll/unix/signal_x86_64.c:3176-3180 __wine_syscall_dispatcher return, :3444-3448 __wine_unix_call_dispatcher return, :1805-1809
 *      call_user_mode_callback).  The source is the DWORD amd64_thread_data()->fs of the thread's own TEB (r13 = TEB = GS base, disp32 inside GdiTebBatch);
 *      the kernel rewrites that DWORD from Linux's 0x63 to the thread's own TLS alias selector (data, per thread).
 *  CS  the 31 bytes before `41 ff 2e` (ljmp *(%r14), m16:32) are the far-jump tail of syscall_32to64 / unix_call_32to64 (dlls/wow64cpu/cpu.c:208-214, :268-274):
 *          41 8b 95 b8 00 00 00      movl 0xb8(%r13),%edx      context->Eip
 *          89 14 24                  movl %edx,(%rsp)
 *          41 8b 95 bc 00 00 00      movl 0xbc(%r13),%edx      context->SegCs   <- the one instruction replaced
 *          89 54 24 04               movl %edx,4(%rsp)
 *          45 8b b5 c4 00 00 00      movl 0xc4(%r13),%r14d     context->Esp
 *          4c 87 f4 | 49 87 e6       xchgq %r14,%rsp           (the two encodings of the same instruction)
 *      The CPU-area SegCs is rewritten from wow64cpu's cs32_sel (0x23) at every entry, so neither the far pointer nor the CPU area can carry the fix; the
 *      7-byte load becomes `mov $alias,%edx` + a 2-byte nop (`ba imm32 66 90`, same length, same instruction boundaries at both ends).
 */
#ifndef LKL_WINE_PATCH_H
#define LKL_WINE_PATCH_H

#define LKL_WP_FS_BEFORE	13u	/* template bytes before the faulting movw %dx|%ax,%fs */
#define LKL_WP_FS_INSN		2u	/* 8e e2 / 8e e0 */
#define LKL_WP_CS_BEFORE	31u	/* template bytes before the faulting ljmp *(%r14) */
#define LKL_WP_CS_INSN		3u	/* 41 ff 2e */
#define LKL_WP_CS_LOAD_OFF	21u	/* the movl 0xbc(%r13),%edx starts at rip - 21 */
#define LKL_WP_CS_LOAD_LEN	7u
#define LKL_WP_TEB_SELF		0x30u	/* NT_TIB.Self */
#define LKL_WP_TEB_DATA_LO	0x2f0u	/* TEB64 GdiTebBatch, where Wine keeps amd64_thread_data (fs is at 0x338 in Wine 11.0) */
#define LKL_WP_TEB_DATA_HI	0x7d8u
#define LKL_WP_TEB_CPURESERVED	0x1488u	/* TlsSlots[WOW64_TLS_CPURESERVED]; the CPU context is at that pointer + 4 (cpu.c:293-294) */
#define LKL_WP_CPU_SEGCS	0xbcu	/* context->SegCs relative to r13 */

/*
 * `b` holds the LKL_WP_FS_BEFORE bytes before the faulting instruction followed by its LKL_WP_FS_INSN bytes.  The disp32 of a matching FS template
 * (0 <= disp32, inside GdiTebBatch, 4-aligned), -1 otherwise.
 */
static inline long lkl_wp_match_fs(const unsigned char *b)
{
	unsigned int reg;
	unsigned long d;

	if (b[13] != 0x8e || (b[14] != 0xe2 && b[14] != 0xe0))
		return -1;
	reg = b[14] == 0xe2 ? 2u : 0u;					/* %dx / %ax */
	if (b[0] != 0x66 || b[1] != 0x41 || b[2] != 0x8b || b[3] != (0x85u | (reg << 3)) ||
	    b[8] != 0x66 || b[9] != 0x85 || b[10] != (0xc0u | (reg << 3) | reg) || b[11] != 0x74 || b[12] != 0x02)
		return -1;
	d = (unsigned long)b[4] | ((unsigned long)b[5] << 8) | ((unsigned long)b[6] << 16) | ((unsigned long)b[7] << 24);
	if (d < LKL_WP_TEB_DATA_LO || d >= LKL_WP_TEB_DATA_HI || (d & 3u))
		return -1;
	return (long)d;
}

/* `b` holds the LKL_WP_CS_BEFORE bytes before the faulting instruction followed by its LKL_WP_CS_INSN bytes.  1 = the CS template, 0 = not. */
static inline int lkl_wp_match_cs(const unsigned char *b)
{
	static const unsigned char head[28] = {
		0x41, 0x8b, 0x95, 0xb8, 0x00, 0x00, 0x00,	/* movl 0xb8(%r13),%edx */
		0x89, 0x14, 0x24,				/* movl %edx,(%rsp) */
		0x41, 0x8b, 0x95, 0xbc, 0x00, 0x00, 0x00,	/* movl 0xbc(%r13),%edx */
		0x89, 0x54, 0x24, 0x04,				/* movl %edx,4(%rsp) */
		0x45, 0x8b, 0xb5, 0xc4, 0x00, 0x00, 0x00,	/* movl 0xc4(%r13),%r14d */
	};
	unsigned int i;

	for (i = 0; i < sizeof(head); i++)
		if (b[i] != head[i])
			return 0;
	if (!((b[28] == 0x4c && b[29] == 0x87 && b[30] == 0xf4) || (b[28] == 0x49 && b[29] == 0x87 && b[30] == 0xe6)))
		return 0;
	return b[31] == 0x41 && b[32] == 0xff && b[33] == 0x2e;
}

/* The 7 bytes at rip - LKL_WP_CS_LOAD_OFF before (`old`) and after (`out`) the CS patch: movl 0xbc(%r13),%edx -> mov $sel,%edx; xchg %ax,%ax. */
static inline const unsigned char *lkl_wp_cs_original(void)
{
	static const unsigned char old[LKL_WP_CS_LOAD_LEN] = { 0x41, 0x8b, 0x95, 0xbc, 0x00, 0x00, 0x00 };

	return old;
}

static inline void lkl_wp_cs_replacement(unsigned int sel, unsigned char out[LKL_WP_CS_LOAD_LEN])
{
	out[0] = 0xba;
	out[1] = (unsigned char)sel;
	out[2] = (unsigned char)(sel >> 8);
	out[3] = 0;
	out[4] = 0;
	out[5] = 0x66;
	out[6] = 0x90;
}

#endif
