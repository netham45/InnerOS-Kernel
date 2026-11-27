/* SPDX-License-Identifier: GPL-2.0 */
/*
 * ldt_desc.h - the pure part of the Linux x86-64 LDT ABI of the in-kernel core (docs/KERNEL_LKL_SEGMENT_ABI.md section 6.1): `struct user_desc`
 * validation and conversion to a hardware descriptor (the semantics of arch/x86 ldt.c write_ldt + fill_ldt), and the classification of descriptors and
 * selectors used when a selector comes back from user space (sigreturn, ptrace).  No kernel headers: tests/core_vec_ldt_host.c compiles this file.
 *
 * Differences from arch/x86, all fail-closed and documented in the KPI doc:
 *   - 16-bit segments (seg_32bit == 0) are refused (-EINVAL): a 16-bit SS would need espfix on the native side;
 *   - at most lkl_ldt_entries (FreeBSD's machdep.max_ldt_segment: 512 by default on both tiers, a boot tunable the core only reads) entries;
 *   - a present descriptor is always DPL 3, never long mode (fill_ldt does the same);
 *   - a NOT-present descriptor (contents==3 marker, seg_not_present) is stored as given for read_ldt but projected natively as a null descriptor.
 */
#ifndef LKL_LDT_DESC_H
#define LKL_LDT_DESC_H

/*
 * The native table size is FreeBSD's machdep.max_ldt_segment: 512 by DEFAULT on 11.4 and 14.4 (a read-only boot tunable, 1..8192).  The core READS it at load
 * time (kabi constant LDT_MAX, handed to this side with the LDT ops) and never changes it; lkl_ldt_entries is that value (clamped), 512 until the ops register.
 */
#define LKL_LDT_DEFAULT_ENTRIES	512u
#define LKL_LDT_MIN_ENTRIES	4u
#define LKL_LDT_MAX_ENTRIES	8192u
extern unsigned int lkl_ldt_entries;
#define LKL_LDT_ENTRIES		lkl_ldt_entries

static inline unsigned int lkl_ldt_clamp(unsigned int v)
{
	if (!v)
		return LKL_LDT_DEFAULT_ENTRIES;			/* the loader did not know it (older loader, a kernel without the tunable) */
	return v < LKL_LDT_MIN_ENTRIES ? LKL_LDT_MIN_ENTRIES : v > LKL_LDT_MAX_ENTRIES ? LKL_LDT_MAX_ENTRIES : v;
}

/*
 * Stock-Wine support (docs/KERNEL_LKL_SEGMENT_ABI.md section 11, 12).  The table is shared from both ends: index N-1 is the flat 32-bit code descriptor that Linux's selector
 * 0x23 is mapped to (one per mm); the guest's modify_ldt entries grow up from 0 (any index below N-1, so up to 8191 on a table of 8192: Linux's 8192 less the core's code alias);
 * the per-thread aliases of the TLS descriptors installed with set_thread_area (Linux's selector 0x63 is mapped to the caller's alias) are taken from N-2 downwards, never below
 * the guest's table size.  A guest write that would reach an index an alias holds is refused (-ENOMEM, `lkl_ldt_set_locked`); with an empty guest table N-1 aliases fit (511 at the default).
 */
#define LKL_LDT_USER_ENTRIES	(lkl_ldt_entries - 1u)
#define LKL_LDT_ALIAS_TLS_LAST	(lkl_ldt_entries - 2u)
#define LKL_LDT_ALIAS_CS32	(lkl_ldt_entries - 1u)
#define LKL_LINUX_SEL_CS32	0x23u	/* Linux __USER32_CS */
#define LKL_LINUX_SEL_TLS0	0x63u	/* Linux GDT_ENTRY_TLS_MIN (12) * 8 + 3 */
#define LKL_TLS_ENTRY_MIN	12u
#define LKL_TLS_ENTRIES		3u
/* Linux's TLS selectors: entry (12 + k) * 8 + RPL 3 = 0x63, 0x6b, 0x73.  They are not hardware-valid on FreeBSD (its GDT ends at entry 12), so the kernel maps them to LDT aliases or to the native
 * flat FS/GS descriptors (ELF32 tasks, flat descriptors only).  -1 = not a TLS selector. */
#define LKL_LINUX_SEL_TLS(k)	(LKL_LINUX_SEL_TLS0 + 8u * (k))
static inline int lkl_tls_slot_of_sel(unsigned int sel)
{
	return sel >= LKL_LINUX_SEL_TLS0 && sel < LKL_LINUX_SEL_TLS0 + 8u * LKL_TLS_ENTRIES && (sel & 7u) == 3u ? (int)((sel - LKL_LINUX_SEL_TLS0) >> 3) : -1;
}
/* FreeBSD amd64's per-thread flat user FS / GS descriptors (GUFS32_SEL / GUGS32_SEL, identical on 11.4 and 14.4); their bases follow pcb_fsbase / pcb_gsbase on every switch. */
#define LKL_NATIVE_UFSSEL	0x13u
#define LKL_NATIVE_UGSSEL	0x1bu
/*
 * rflags popped by an emulated user iretq: at CPL 3 only the arithmetic/direction/trap/alignment bits change (CF PF AF ZF SF TF DF OF AC); IF, IOPL, NT, RF, VM, VIF,
 * VIP and ID keep the task's values, bit 1 stays set (the same mask as the core's write-back, core/vec/lkl_vec.h LKL_VEC_RFLAGS_USER, and arch/x86 FIX_EFLAGS).
 */
#define LKL_IRET_FLAGS_USER	0x00040dd5ULL
static inline unsigned long long lkl_iret_flags(unsigned long long old, unsigned long long popped)
{
	return (old & ~LKL_IRET_FLAGS_USER) | (popped & LKL_IRET_FLAGS_USER) | 2ULL;
}

/* the hardware descriptor of the flat 32-bit code alias: base 0, limit 4 GiB, execute/read accessed, DPL 3, present, D=1, G=1 */
#define LKL_LDT_CS32_DESC	0x00cffb000000ffffULL

/* struct user_desc (uapi/asm/ldt.h), flags word = bit 0 seg_32bit, 1-2 contents, 3 read_exec_only, 4 limit_in_pages, 5 seg_not_present, 6 useable, 7 lm. */
struct lkl_user_desc {
	unsigned int entry_number;
	unsigned int base_addr;
	unsigned int limit;
	unsigned int flags;
};
#define LKL_UD_SEG32	(1u << 0)
#define LKL_UD_CONTENTS(f)	(((f) >> 1) & 3u)
#define LKL_UD_RO(f)	(((f) >> 3) & 1u)
#define LKL_UD_PAGES	(1u << 4)
#define LKL_UD_NOTPRES	(1u << 5)
#define LKL_UD_USEABLE	(1u << 6)

enum { LKL_LDT_OK = 0, LKL_LDT_EINVAL = 22 };

/* LDT_empty(): the "clear this entry" encoding. */
static inline int lkl_ldt_user_desc_empty(const struct lkl_user_desc *ud)
{
	return ud->base_addr == 0 && ud->limit == 0 && (ud->flags & ~(1u << 7)) == (1u << 3 | LKL_UD_NOTPRES);
}

/* write_ldt()'s argument checks without the entry number (oldmode = func 1).  Returns 0 or the positive errno. */
static inline int lkl_ldt_user_desc_body_check(const struct lkl_user_desc *ud, int oldmode)
{
	if (LKL_UD_CONTENTS(ud->flags) == 3) {
		if (oldmode)
			return LKL_LDT_EINVAL;
		if (!(ud->flags & LKL_UD_NOTPRES))
			return LKL_LDT_EINVAL;
	}
	if ((oldmode && !ud->base_addr && !ud->limit) || lkl_ldt_user_desc_empty(ud))
		return LKL_LDT_OK;	/* a clear request: the segment kind is irrelevant */
	if (!(ud->flags & LKL_UD_SEG32))
		return LKL_LDT_EINVAL;	/* no 16-bit segments */
	return LKL_LDT_OK;
}

/* modify_ldt's check: the entry must be one the user may write, then the body. */
static inline int lkl_ldt_user_desc_check(const struct lkl_user_desc *ud, int oldmode)
{
	if (ud->entry_number >= LKL_LDT_USER_ENTRIES)
		return LKL_LDT_EINVAL;
	return lkl_ldt_user_desc_body_check(ud, oldmode);
}

/*
 * set_thread_area's checks (arch/x86 tls.c do_set_thread_area + tls_desc_okay): entry_number -1 asks for a free TLS slot, otherwise it must be one of the three TLS slots; the
 * empty form (LDT_empty) and the all-zero form clear the slot; everything else must be a PRESENT 32-bit DATA descriptor (contents 0 or 1).  `empty` is set for both clearing forms.
 * Returns 0 or the positive errno.
 */
static inline int lkl_tls_user_desc_check(const struct lkl_user_desc *ud, int *empty)
{
	*empty = lkl_ldt_user_desc_empty(ud) || (ud->base_addr == 0 && ud->limit == 0 && (ud->flags & ~(1u << 7)) == 0);
	if (ud->entry_number != 0xffffffffu && (ud->entry_number < LKL_TLS_ENTRY_MIN || ud->entry_number >= LKL_TLS_ENTRY_MIN + LKL_TLS_ENTRIES))
		return LKL_LDT_EINVAL;
	if (*empty)
		return LKL_LDT_OK;
	if (!(ud->flags & LKL_UD_SEG32) || LKL_UD_CONTENTS(ud->flags) > 1 || (ud->flags & LKL_UD_NOTPRES))
		return LKL_LDT_EINVAL;
	return LKL_LDT_OK;
}

/* fill_user_desc(): the user_desc of an 8-byte hardware descriptor (entry_number is the caller's). */
static inline void lkl_ldt_unfill(unsigned long long d, struct lkl_user_desc *ud)
{
	unsigned int type = (unsigned int)(d >> 40) & 0xfu;

	ud->base_addr = (unsigned int)(((d >> 16) & 0xffffffu) | (((d >> 56) & 0xffu) << 24));
	ud->limit = (unsigned int)((d & 0xffffu) | (((d >> 48) & 0xfu) << 16));
	ud->flags = (((d >> 54) & 1u) ? LKL_UD_SEG32 : 0) | (((type >> 2) & 3u) << 1) | ((((type >> 1) & 1u) ^ 1u) << 3) | (((d >> 55) & 1u) ? LKL_UD_PAGES : 0) |
		(((d >> 47) & 1u) ? 0 : LKL_UD_NOTPRES) | (((d >> 52) & 1u) ? LKL_UD_USEABLE : 0) | (((d >> 53) & 1u) << 7);
}

/* A TLS descriptor FreeBSD's per-thread flat FS/GS descriptor can stand in for: present, DPL 3, writable expand-up 32-bit data, limit 0xfffff in pages (what glibc sets). */
static inline int lkl_tls_desc_flat(unsigned long long d)
{
	return (d >> 47 & 1u) && ((d >> 45) & 3u) == 3u && ((d >> 44) & 1u) && ((d >> 40) & 0xeu) == 0x2u &&		/* present, DPL 3, S, data, expand-up, writable */
		(d >> 54 & 1u) && (d >> 55 & 1u) && (d & 0xffffu) == 0xffffu && ((d >> 48) & 0xfu) == 0xfu;		/* D = 1, G = 1, limit 0xfffff */
}

/* fill_ldt(): the 8-byte hardware descriptor (all-zero for a clear request). */
static inline unsigned long long lkl_ldt_fill(const struct lkl_user_desc *ud, int oldmode)
{
	unsigned long long d;
	unsigned int type;

	if ((oldmode && !ud->base_addr && !ud->limit) || lkl_ldt_user_desc_empty(ud))
		return 0;
	type = (LKL_UD_RO(ud->flags) ^ 1u) << 1;
	type |= LKL_UD_CONTENTS(ud->flags) << 2;
	type |= 1u;				/* accessed, so the page can stay read-only */
	d = (unsigned long long)(ud->limit & 0xffffu);
	d |= (unsigned long long)(ud->base_addr & 0xffffffu) << 16;
	d |= (unsigned long long)type << 40;
	d |= 1ull << 44;			/* S: code/data */
	d |= 3ull << 45;			/* DPL 3 */
	d |= (unsigned long long)((ud->flags & LKL_UD_NOTPRES) ? 0 : 1) << 47;
	d |= (unsigned long long)((ud->limit >> 16) & 0xfu) << 48;
	d |= (unsigned long long)((ud->flags & LKL_UD_USEABLE) ? 1 : 0) << 52;
	/* bit 53 (L) stays 0 */
	d |= (unsigned long long)((ud->flags & LKL_UD_SEG32) ? 1 : 0) << 54;
	d |= (unsigned long long)((ud->flags & LKL_UD_PAGES) ? 1 : 0) << 55;
	d |= (unsigned long long)((ud->base_addr >> 24) & 0xffu) << 56;
	if (oldmode)
		d &= ~(1ull << 52);
	return d;
}

/* The descriptor handed to the native side: a not-present descriptor is projected as null (conforming code that is not present would be refused). */
static inline unsigned long long lkl_ldt_native(unsigned long long d)
{
	return (d >> 47) & 1u ? d : 0ull;
}

static inline unsigned int lkl_ldt_desc_base(unsigned long long d)
{
	return (unsigned int)(((d >> 16) & 0xffffffull) | (((d >> 56) & 0xffull) << 24));
}

static inline int lkl_ldt_desc_present(unsigned long long d) { return (int)((d >> 47) & 1u); }
static inline int lkl_ldt_desc_dpl(unsigned long long d) { return (int)((d >> 45) & 3u); }
static inline int lkl_ldt_desc_is_mem(unsigned long long d) { return (int)((d >> 44) & 1u); }
static inline int lkl_ldt_desc_is_code(unsigned long long d) { return (int)((d >> 43) & 1u); }
static inline int lkl_ldt_desc_long(unsigned long long d) { return (int)((d >> 53) & 1u); }

enum lkl_seg_use { LKL_SEG_CS = 0, LKL_SEG_SS = 1, LKL_SEG_DATA = 2 };

/* May a descriptor be loaded into a segment register of this kind from user mode (what the hardware would check, before the native side runs the
 * real check at iretq)?  Present, S=1, DPL 3, never long mode; CS needs code, SS needs writable data, a data register needs data or readable code. */
static inline int lkl_ldt_desc_usable(unsigned long long d, enum lkl_seg_use use)
{
	if (!lkl_ldt_desc_present(d) || !lkl_ldt_desc_is_mem(d) || lkl_ldt_desc_dpl(d) != 3 || lkl_ldt_desc_long(d))
		return 0;
	switch (use) {
	case LKL_SEG_CS:
		return lkl_ldt_desc_is_code(d);						/* executable (readable or not) */
	case LKL_SEG_SS:
		return !lkl_ldt_desc_is_code(d) && ((d >> 41) & 1u);			/* writable data */
	default:
		return !lkl_ldt_desc_is_code(d) || ((d >> 41) & 1u);			/* data, or readable code */
	}
}

/* A selector that names an LDT slot of user privilege: TI = 1, RPL = 3. */
static inline int lkl_sel_is_ldt(unsigned int sel)
{
	return (sel & 7u) == 7u && (sel >> 3) < LKL_LDT_ENTRIES;
}

static inline unsigned int lkl_sel_ldt_index(unsigned int sel) { return sel >> 3; }
static inline unsigned int lkl_ldt_sel_of(unsigned int index) { return (index << 3) | 7u; }

#endif
