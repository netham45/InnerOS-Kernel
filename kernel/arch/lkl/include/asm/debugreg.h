/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_LKL_DEBUGREG_H
#define _ASM_LKL_DEBUGREG_H
/*
 * A thread's hardware debug registers as ptrace shows and sets them (arch/x86/kernel/ptrace.c, hw_breakpoint.c, traps.c).  Linux keeps the values and
 * decides what a debug exception was; the core loads them into the CPU for the thread (struct lkl_native_traps).  The writer is a debugger while the
 * thread is stopped, or the thread itself.
 */
#include <linux/errno.h>
#include <linux/types.h>

#define LKL_DR6_TRAPS		0x0000000fULL	/* the breakpoints that were hit */
#define LKL_DR6_STEP		0x00004000ULL
#define LKL_DR6_RESERVED	0xffff0ff0ULL	/* read as ones */
#define LKL_DR7_ENABLED		0x000000ffULL
#define LKL_DR7_RESERVED	0xffffffff0000fc00ULL
#define LKL_DR_ADDR_END		0x00007ffffffff000ULL

struct lkl_debugregs {
	u64 addr[4];
	u64 dr6;		/* why the last debug exception came; reserved bits are zero here */
	u64 dr7;
	u8 written;		/* the address registers that were ever set */
};

static inline bool lkl_dr7_slot_on(u64 dr7, unsigned int slot)
{
	return (dr7 >> (2 * slot)) & 3;
}

/* What kind of access DR7 watches in a slot: 0 = execution, 1 = write, 2 = I/O, 3 = read or write. */
static inline unsigned int lkl_dr7_slot_type(u64 dr7, unsigned int slot)
{
	return (dr7 >> (16 + 4 * slot)) & 3;
}

static inline bool lkl_debugreg_valid(const struct lkl_debugregs *d, u64 dr7, unsigned int slot)
{
	static const u8 last[4] = { 0, 1, 7, 3 };	/* the length field: 1, 2, 8 and 4 bytes */
	const unsigned int type = lkl_dr7_slot_type(dr7, slot);
	const u8 more = last[(dr7 >> (18 + 4 * slot)) & 3];

	return (d->written & (1u << slot)) && type != 2 && (type || !more) &&
		!(d->addr[slot] & more) && d->addr[slot] < LKL_DR_ADDR_END - more;
}

static inline u64 lkl_debugreg_get(const struct lkl_debugregs *d, unsigned int n)
{
	return n < 4 ? d->addr[n] : n == 6 ? d->dr6 ^ LKL_DR6_RESERVED : n == 7 ? d->dr7 : 0;
}

static inline int lkl_debugreg_set(struct lkl_debugregs *d, unsigned int n, u64 value)
{
	struct lkl_debugregs next = *d;
	unsigned int slot;

	if (n == 6) {
		d->dr6 = value ^ LKL_DR6_RESERVED;
		return 0;
	}
	if (n < 4) {
		if (value >= LKL_DR_ADDR_END)
			return -EINVAL;
		next.addr[n] = value;
		next.written |= 1u << n;
	} else if (n == 7) {
		next.dr7 = value & ~LKL_DR7_RESERVED;
	} else {
		return -EIO;
	}
	for (slot = 0; slot < 4; slot++)
		if (lkl_dr7_slot_on(next.dr7, slot) && !lkl_debugreg_valid(&next, next.dr7, slot))
			return -EINVAL;
	*d = next;
	return 0;
}

/*
 * A debug exception with the CPU's DR6: records it and returns its si_code.  *@execution: a breakpoint on the instruction that is about to run, which
 * must run now (RFLAGS.RF).  The CPU also reports breakpoints that are switched off.
 */
static inline int lkl_debugreg_trap(struct lkl_debugregs *d, u64 dr6, bool *execution)
{
	unsigned int slot;

	*execution = false;
	d->dr6 = dr6 & LKL_DR6_STEP;
	for (slot = 0; slot < 4; slot++) {
		if (!(dr6 & (1u << slot)) || !lkl_dr7_slot_on(d->dr7, slot))
			continue;
		d->dr6 |= 1u << slot;
		if (!lkl_dr7_slot_type(d->dr7, slot))
			*execution = true;
	}
	return d->dr6 & LKL_DR6_STEP ? 2 /* TRAP_TRACE */ : d->dr6 ? 4 /* TRAP_HWBKPT */ : 1 /* TRAP_BRKPT: int1 */;
}
#endif
