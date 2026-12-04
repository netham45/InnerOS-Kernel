// SPDX-License-Identifier: GPL-2.0
/*
 * The Linux x86-64 LDT ABI of the in-kernel core (docs/KERNEL_LKL_SEGMENT_ABI.md 6.1): modify_ldt(154) with the mm authoritative, a per-mm descriptor
 * table (copy-on-write, dup'ed with the mm, dropped with it), its projection into the native FreeBSD process through the registered ldt ops, and the
 * validation of selectors that come back from user space (sigreturn, ptrace).  The pure part is ../ldt_desc.h (host-tested).
 *
 * Native projection model.  The Linux mm is authoritative.  A write validates, builds the new table, applies ONLY the changed entry natively, and publishes
 * the table; if the native side refuses the Linux table is unchanged.  Every other task of the same native process finds `mm->context.ldt_serial` ahead
 * of its `thread.ldt_applied` at its next entry and overwrites its whole native table with the Linux one (idempotent; never clears an entry it is not
 * replacing, so a thread running compat code in the meantime never sees a transient null).  That one rule also covers a fork child (new native process,
 * first entry), exec (new mm without an LDT: the stale tail is overwritten with null descriptors) and CLONE_VM sharers in another native process (they
 * learn at their next entry; a selector used before that entry faults natively and is a normal SIGSEGV/SIGBUS).
 */
#include <linux/errno.h>
#include <linux/highmem.h>
#include <linux/init.h>
#include <linux/mm.h>
#include <linux/mmap_lock.h>
#include <linux/mmu_notifier.h>
#include <linux/pgtable.h>
#include <linux/sched.h>
#include <linux/sched/signal.h>
#include <linux/slab.h>
#include <linux/uaccess.h>
#include <asm/ext_user.h>
#include <asm/processor.h>
#include <asm/vdso.h>
#include "ldt.h"
#include "../wine_patch.h"

struct lkl_ldt {
	u32 nr;			/* entries held (1..lkl_ldt_entries) */
	u32 user_nr;		/* the guest's own table size as Linux's modify_ldt would see it: highest entry it wrote + 1 (0 = never written); the core's aliases are at indices >= user_nr (TLS, from the top down) and the code alias at the last one */
	u64 serial;
	u64 entry[];		/* the Linux-visible 8-byte descriptors (not-present ones included) */
};

unsigned int lkl_ldt_entries = LKL_LDT_DEFAULT_ENTRIES;	/* FreeBSD's machdep.max_ldt_segment once the ops registered (read, never changed) */
static const struct lkl_ext_user_ldt_ops *lkl_ldt_ops;

void lkl_ldt_init_native_selectors(struct task_struct *task)
{
	const struct lkl_ext_user_ldt_ops *ops = READ_ONCE(lkl_ldt_ops);

	if (ops && ops->native_cs64 && ops->native_ss64) {
		task->thread.cs64 = ops->native_cs64;
		task->thread.ss64 = ops->native_ss64;
	}
}


static atomic64_t lkl_ldt_serial = ATOMIC64_INIT(0);
/* Counters only (steady state never prints): native apply failures at an entry sync; TLS alias pool exhaustion (set_thread_area -ENOSPC), the tgid of the last
 * one and how many aliases its group held at that moment (SNAPSHOT ext-user ldt_*). */
/* Plain u64 with __atomic_* at EVERY access: SNAPSHOT ext-user reads them and the BOOT thread registers the ops without the CPU lease, and atomic64_t is the generic UP
 * version here (local_irq_save/restore of the one global irqs_enabled flag), which flips it under the lease holder (check_irqs_on BUG; KPI 'Host-called Linux helpers'). */
static u64 lkl_ldt_sync_errors;
static u64 lkl_tls_exhausted;
static u64 lkl_tls_exhausted_tgid;
static u64 lkl_tls_exhausted_live;

int lkl_ext_user_register_ldt_ops(const struct lkl_ext_user_ldt_ops *ops)
{
	const struct lkl_ext_user_ldt_ops *old;

	if (!ops || !ops->apply)
		return -EINVAL;
	old = NULL;		/* BOOT thread, no CPU lease: a compiler CAS (the generic UP cmpxchg() would flip irqs_enabled under the lease holder) */
	__atomic_compare_exchange_n(&lkl_ldt_ops, &old, ops, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
	if (old && old != ops)
		return -EBUSY;
	WRITE_ONCE(lkl_ldt_entries, lkl_ldt_clamp(ops->max_entries));	/* before any task can write an LDT: the ops are registered at BOOT */
#ifdef CONFIG_COMPAT
	lkl_vdso32_set_native_cs(ops->native_cs64);
#endif
	return 0;
}

u64 lkl_ldt_sync_error_count(void)
{
	return __atomic_load_n(&lkl_ldt_sync_errors, __ATOMIC_RELAXED);
}

/* SNAPSHOT ext-user: out[0] table entries (the tunable), out[1] TLS aliases one process can hold, out[2] pool exhaustions, out[3] tgid of the last, out[4] aliases its
 * group held then, out[5] native sync errors. */
int lkl_ext_user_ldt_snapshot(u64 *out)
{
	if (!out)
		return -EINVAL;
	out[0] = READ_ONCE(lkl_ldt_entries);
	out[1] = LKL_LDT_ALIAS_TLS_LAST + 1u;	/* with an empty guest table */
	out[2] = __atomic_load_n(&lkl_tls_exhausted, __ATOMIC_RELAXED);
	out[3] = __atomic_load_n(&lkl_tls_exhausted_tgid, __ATOMIC_RELAXED);
	out[4] = __atomic_load_n(&lkl_tls_exhausted_live, __ATOMIC_RELAXED);
	out[5] = __atomic_load_n(&lkl_ldt_sync_errors, __ATOMIC_RELAXED);
	return 0;
}

/*
 * Stock-Wine transition patch (docs/KERNEL_LKL_SEGMENT_ABI.md section 14; user ruling 2026-12-04, AGENTS.md "Wine WoW64 selector-transition patch").
 * Boot parameter lkl_wine_patch=1, default off: without it nothing below runs and the emulation alone serves every transition.  Counted, never printed:
 * fs = TEB DWORDs rewritten, cs = code loads replaced, declined = an emulated Wine-selector #GP that did not match a template or a check, failed = a
 * template matched but the write did not happen, tls_reserved = a cleared TLS slot that kept its alias index (so a stale copy of it faults).
 */
bool lkl_wine_patch __read_mostly = true;

static int __init lkl_wine_patch_setup(char *str)
{
	return !kstrtobool(str, &lkl_wine_patch);
}
__setup("lkl_wine_patch=", lkl_wine_patch_setup);

static u64 lkl_wine_patch_fs_count;
static u64 lkl_wine_patch_cs_count;
static u64 lkl_wine_patch_declined;
static u64 lkl_wine_patch_failed;
static u64 lkl_wine_tls_reserved;

static void lkl_wine_count(u64 *counter)
{
	__atomic_add_fetch(counter, 1, __ATOMIC_RELAXED);
}

/* SNAPSHOT ext-user wine_patch_*: out[0] enabled, out[1] fs, out[2] cs, out[3] declined, out[4] failed, out[5] tls_reserved. */
int lkl_ext_user_wine_patch_snapshot(u64 *out)
{
	if (!out)
		return -EINVAL;
	out[0] = READ_ONCE(lkl_wine_patch);
	out[1] = __atomic_load_n(&lkl_wine_patch_fs_count, __ATOMIC_RELAXED);
	out[2] = __atomic_load_n(&lkl_wine_patch_cs_count, __ATOMIC_RELAXED);
	out[3] = __atomic_load_n(&lkl_wine_patch_declined, __ATOMIC_RELAXED);
	out[4] = __atomic_load_n(&lkl_wine_patch_failed, __ATOMIC_RELAXED);
	out[5] = __atomic_load_n(&lkl_wine_tls_reserved, __ATOMIC_RELAXED);
	return 0;
}

static struct lkl_ldt *lkl_ldt_alloc(u32 nr)
{
	struct lkl_ldt *ldt = kzalloc(struct_size(ldt, entry, nr), GFP_KERNEL);

	if (ldt)
		ldt->nr = nr;
	return ldt;
}

void lkl_ldt_mm_free(struct mm_struct *mm)
{
	kfree(mm->context.ldt);
	mm->context.ldt = NULL;
	mm->context.ldt_serial = 0;
}

/* arch_dup_mmap(): both mmap locks are held by dup_mmap(). */
int lkl_ldt_dup(struct mm_struct *oldmm, struct mm_struct *mm)
{
	const struct lkl_ldt *old = oldmm->context.ldt;
	struct lkl_ldt *copy;

	mm->context.ldt = NULL;
	mm->context.ldt_serial = 0;
	if (!old)
		return 0;
	copy = lkl_ldt_alloc(old->nr);
	if (!copy)
		return -ENOMEM;
	memcpy(copy->entry, old->entry, (size_t)old->nr * sizeof(u64));
	copy->user_nr = old->user_nr;
	copy->serial = (u64)atomic64_inc_return(&lkl_ldt_serial);
	mm->context.ldt = copy;
	mm->context.ldt_serial = copy->serial;
	return 0;
}

static int lkl_ldt_apply(struct task_struct *task, u32 start, u32 num,
			 const u64 *descs)
{
	const struct lkl_ext_user_ldt_ops *ops = READ_ONCE(lkl_ldt_ops);

	if (!ops)
		return -ENOSYS;
	return ops->apply(task->thread.xstate_ctx.td, start, num, descs);
}

/*
 * Entry/import and first-publication hook: bring the target process up to its mm's LDT. Publication holds the CPU lease, but another task may still be
 * Linux current after acquiring it; both the mm and native endpoint cookie must therefore come from the explicit target.
 */
int lkl_ldt_sync_slow(struct task_struct *task)
{
	struct thread_struct *thread = &task->thread;
	struct mm_struct *mm = task->mm;
	const struct lkl_ldt *ldt;
	u64 *descs;
	u64 serial;
	u32 n, i, have;
	int ret;

	if (!mm || !READ_ONCE(lkl_ldt_ops) ||
	    READ_ONCE(mm->context.ldt_serial) == thread->ldt_applied)
		return 0;
	mmap_read_lock(mm);
	ldt = mm->context.ldt;
	have = ldt ? ldt->nr : 0;
	n = max(have, thread->ldt_applied_n);
	serial = mm->context.ldt_serial;
	if (!n) {
		thread->ldt_applied = serial;
		mmap_read_unlock(mm);
		return 0;
	}
	descs = kcalloc(n, sizeof(*descs), GFP_KERNEL);
	if (!descs) {
		mmap_read_unlock(mm);
		__atomic_add_fetch(&lkl_ldt_sync_errors, 1, __ATOMIC_RELAXED);
		return -ENOMEM;
	}
	for (i = 0; i < have; i++)
		descs[i] = lkl_ldt_native(ldt->entry[i]);
	mmap_read_unlock(mm);
	ret = lkl_ldt_apply(task, 0, n, descs);
	kfree(descs);
	if (ret) {
		__atomic_add_fetch(&lkl_ldt_sync_errors, 1, __ATOMIC_RELAXED);
		return ret;
	}
	thread->ldt_applied = serial;
	thread->ldt_applied_n = have;
	return 0;
}

static long lkl_ldt_read(void __user *ptr, unsigned long bytecount)
{
	struct mm_struct *mm = current->mm;
	unsigned long entries_size;
	u64 *snapshot = NULL;

	/*
	 * Copy the table out under the lock, touch user memory after dropping it.  A user copy that hits an UNMAPPED address ends in expand_stack(),
	 * which drops one read hold of mmap_lock and takes it for WRITE: with this task's own read hold still outstanding that waits for ourselves for
	 * ever (the task sleeps killable, every later reader of the mm queues behind the writer).  arch/x86 read_ldt() copies under mm->context.lock,
	 * which no fault path takes; the same snapshot-then-copy shape here.
	 */
	mmap_read_lock(mm);
	if (!mm->context.ldt || !mm->context.ldt->user_nr) {
		mmap_read_unlock(mm);
		return 0;		/* arch/x86: no LDT until the program writes one */
	}
	/* arch/x86 answers up to LDT_ENTRIES (8192) entries, zero-filled past the table.  The program's table is exactly the entries it wrote (below user_nr): the core's TLS aliases
	 * and its 32-bit code alias live above that and are never shown. */
	if (bytecount > 8192UL * sizeof(u64))
		bytecount = 8192UL * sizeof(u64);
	entries_size = (unsigned long)min(mm->context.ldt->user_nr, mm->context.ldt->nr) * sizeof(u64);
	if (entries_size > bytecount)
		entries_size = bytecount;
	if (entries_size) {
		snapshot = kvmalloc(entries_size, GFP_KERNEL);
		if (snapshot)
			memcpy(snapshot, mm->context.ldt->entry, entries_size);
	}
	mmap_read_unlock(mm);
	if (entries_size && !snapshot)
		return -ENOMEM;
	if (entries_size && copy_to_user(ptr, snapshot, entries_size)) {
		kvfree(snapshot);
		return -EFAULT;
	}
	kvfree(snapshot);
	if (entries_size != bytecount && clear_user(ptr + entries_size, bytecount - entries_size))
		return -EFAULT;
	return bytecount;
}

static long lkl_ldt_read_default(void __user *ptr, unsigned long bytecount)
{
	if (bytecount > 128)
		bytecount = 128;
	if (clear_user(ptr, bytecount))
		return -EFAULT;
	return bytecount;
}

static u32 lkl_tls_alias_collect(struct task_struct *task, struct mm_struct *mm, unsigned long *used);

/*
 * Publish one entry of the mm's table; mmap_lock held for writing.  Native first: a refusal leaves the Linux table (and so every later read_ldt / fork copy)
 * unchanged.  A clear of an entry that does not exist is a no-op (the table does not grow for it).
 */
static long lkl_ldt_set_locked(struct mm_struct *mm, struct task_struct *task, u32 index, u64 desc, bool guest)
{
	struct thread_struct *thread = &task->thread;
	struct lkl_ldt *new_ldt, *old_ldt = mm->context.ldt;
	u64 native = lkl_ldt_native(desc);
	u32 old_nr = old_ldt ? old_ldt->nr : 0;
	u32 new_nr = max(index + 1, old_nr);
	/* the native process is the running task's: another task's change (a fork/clone child, a ptrace write) reaches its process at the task's next entry (ldt_serial) */
	bool apply = task == current && thread->xstate_ctx.td;
	long ret;

	if (!READ_ONCE(lkl_ldt_ops))
		return -ENOSYS;		/* no native projection: the PS5 loader without the ldt import, or a bare boot */
	if (index >= READ_ONCE(lkl_ldt_entries))
		return -EINVAL;
	if (!desc && index >= old_nr)
		return 0;
	if (guest && old_ldt && index >= old_ldt->user_nr) {
		/* the guest's table grows over [user_nr, index]: no LIVE core alias may be there (they come from the top of the table down); a stale entry of an exited thread is cleared below */
		unsigned long used[BITS_TO_LONGS(LKL_LDT_MAX_ENTRIES)] = { 0 };
		u32 i;

		lkl_tls_alias_collect(task, mm, used);
		for (i = old_ldt->user_nr; i <= index && i < old_nr; i++)
			if (test_bit(i, used))
				return -ENOMEM;
	}
	new_ldt = lkl_ldt_alloc(new_nr);
	if (!new_ldt)
		return -ENOMEM;
	if (old_ldt) {
		memcpy(new_ldt->entry, old_ldt->entry, (size_t)old_nr * sizeof(u64));
		new_ldt->user_nr = old_ldt->user_nr;
	}
	if (guest) {
		u32 i;

		for (i = new_ldt->user_nr; i < index && i < new_nr; i++)
			new_ldt->entry[i] = 0;	/* stale aliases of exited threads inside the table the guest now owns */
		new_ldt->user_nr = max(new_ldt->user_nr, index + 1);
	}
	new_ldt->entry[index] = desc;
	new_ldt->serial = (u64)atomic64_inc_return(&lkl_ldt_serial);
	ret = apply ? lkl_ldt_apply(task, index, 1, &native) : 0;
	if (ret) {
		kfree(new_ldt);
		return ret;
	}
	mm->context.ldt = new_ldt;
	mm->context.ldt_serial = new_ldt->serial;
	kfree(old_ldt);
	/* This task's process now holds exactly this table up to the changed entry; it was synced at this entry's start. */
	if (apply) {
		thread->ldt_applied = new_ldt->serial;
		thread->ldt_applied_n = new_nr;
	}
	return 0;
}

static long lkl_ldt_write(void __user *ptr, unsigned long bytecount, int oldmode)
{
	struct mm_struct *mm = current->mm;
	struct lkl_user_desc ud;
	long ret;

	if (bytecount != sizeof(ud))
		return -EINVAL;
	if (copy_from_user(&ud, ptr, sizeof(ud)))
		return -EFAULT;
	ret = lkl_ldt_user_desc_check(&ud, oldmode);
	if (ret)
		return -ret;
	if (!READ_ONCE(lkl_ldt_ops))
		return -ENOSYS;
	if (mmap_write_lock_killable(mm))
		return -EINTR;
	ret = lkl_ldt_set_locked(mm, current, ud.entry_number, lkl_ldt_fill(&ud, oldmode), true);
	mmap_write_unlock(mm);
	return ret;
}

/*
 * ioperm / iopl.  Raw I/O ports belong to FreeBSD (a per-thread TSS bitmap or EFLAGS.IOPL would have to be installed natively) and are never handed to a guest: the kernel answers as
 * a Linux kernel with the I/O port lockdown does (arch/x86/kernel/ioport.c: security_locked_down(LOCKDOWN_IOPORT)), for every caller: EINVAL for a bad range / level first, then EPERM for
 * anything that would grant access; ioperm(.., 0) and iopl(0) grant nothing and succeed.  Documented deviation (docs/IA32_COMPAT.md): LTP ioperm01 / iopl01 expect the grant.
 */
long lkl_x64_ioperm(unsigned long from, unsigned long num, unsigned long turn_on, unsigned long a3, unsigned long a4, unsigned long a5)
{
	if (from + num <= from || from + num > 65536UL)
		return -EINVAL;
	if ((unsigned int)turn_on)
		return -EPERM;
	return 0;
}

long lkl_x64_iopl(unsigned long level, unsigned long a1, unsigned long a2, unsigned long a3, unsigned long a4, unsigned long a5)
{
	if ((unsigned int)level > 3)
		return -EINVAL;
	return (unsigned int)level ? -EPERM : 0;
}

/* x86-64 syscall 154.  func 0 read, 1 write (old mode), 2 read default, 0x11 write. */
long lkl_x64_modify_ldt(unsigned long func, unsigned long ptr, unsigned long bytecount, unsigned long a3, unsigned long a4, unsigned long a5)
{
	long ret = -ENOSYS;

	switch ((int)func) {
	case 0:
		ret = lkl_ldt_read((void __user *)ptr, bytecount);
		break;
	case 1:
		ret = lkl_ldt_write((void __user *)ptr, bytecount, 1);
		break;
	case 2:
		ret = lkl_ldt_read_default((void __user *)ptr, bytecount);
		break;
	case 0x11:
		ret = lkl_ldt_write((void __user *)ptr, bytecount, 0);
		break;
	}
	return (unsigned int)ret;	/* the ABI returns an int-sized value: zero-extended, exactly as arch/x86 does */
}

/*
 * Selector validation for values that arrive from user space (sigreturn frame, ptrace SETREGS) and are about to become the task's cs/ss/fs/gs.
 *   CS / SS : the task's native 64-bit selector (thread.cs64 / ss64), or an LDT selector whose descriptor is code / writable data;
 *   DATA    : 0 (base-driven) or an LDT selector whose descriptor is data or readable code.
 * On success *base is the descriptor base for an LDT selector (fs/gs bases of the register image follow it) and 0 otherwise.
 */
int lkl_ldt_sel_check(struct task_struct *task, unsigned int sel, enum lkl_seg_use use, u64 *base)
{
	struct mm_struct *mm = task->mm;
	int ret = 0;

	*base = 0;
	if (use == LKL_SEG_CS && sel == task->thread.cs64 && sel)
		return 0;
	if (use == LKL_SEG_SS && sel == task->thread.ss64 && sel)
		return 0;
	if (use == LKL_SEG_DATA && sel == 0)
		return 0;
	if (use == LKL_SEG_DATA && lkl_tls_slot_of_sel(sel) >= 0) {
		u64 d = task->thread.tls[lkl_tls_slot_of_sel(sel)];

		if (!d || lkl_ldt_desc_is_code(d))
			return -EINVAL;
		*base = lkl_ldt_desc_base(d);
		return 0;
	}
	if (!lkl_sel_is_ldt(sel) || !mm)
		return -EINVAL;
	mmap_read_lock(mm);
	if (!mm->context.ldt || lkl_sel_ldt_index(sel) >= mm->context.ldt->nr ||
	    !lkl_ldt_desc_usable(mm->context.ldt->entry[lkl_sel_ldt_index(sel)], use))
		ret = -EINVAL;
	else
		*base = lkl_ldt_desc_base(mm->context.ldt->entry[lkl_sel_ldt_index(sel)]);
	mmap_read_unlock(mm);
	return ret;
}

/* ---- stock Wine: Linux's selectors 0x23 / 0x63 over LDT aliases (docs/KERNEL_LKL_SEGMENT_ABI.md section 11) ---------------------------------------------- */

static u64 lkl_ldt_entry_locked(struct mm_struct *mm, u32 index)
{
	return mm->context.ldt && index < mm->context.ldt->nr ? mm->context.ldt->entry[index] : 0;
}

/* The selector of the process's flat 32-bit code alias (index 1023), installed on first use.  0 = not possible (no native projection, no memory). */
static unsigned int lkl_cs32_alias_sel(void)
{
	struct mm_struct *mm = current->mm;
	unsigned int sel = lkl_ldt_sel_of(LKL_LDT_ALIAS_CS32);
	long ret;

	if (!mm || !READ_ONCE(lkl_ldt_ops))
		return 0;
	mmap_read_lock(mm);
	ret = lkl_ldt_entry_locked(mm, LKL_LDT_ALIAS_CS32) == LKL_LDT_CS32_DESC;
	mmap_read_unlock(mm);
	if (ret)
		return sel;
	if (mmap_write_lock_killable(mm))
		return 0;
	ret = lkl_ldt_entry_locked(mm, LKL_LDT_ALIAS_CS32) == LKL_LDT_CS32_DESC ? 0 : lkl_ldt_set_locked(mm, current, LKL_LDT_ALIAS_CS32, LKL_LDT_CS32_DESC, false);
	mmap_write_unlock(mm);
	return ret ? 0 : sel;
}

/*
 * Linux-visible cs: compat-mode code runs on the cs32 alias natively, but everything Linux shows or accepts (signal frames, ptrace, sigreturn) uses Linux's own
 * constant 0x23, as on a real x86-64 kernel (stock Wine compares/copies it; fixtures/wine32_sim.c `signals` reports it).
 */
u64 lkl_cs_to_linux(u64 cs)
{
	return cs == lkl_ldt_sel_of(LKL_LDT_ALIAS_CS32) ? LKL_LINUX_SEL_CS32 : cs;
}

/*
 * The inverse for a cs that comes from user space: 0x23 becomes the alias.  For the running task the alias is installed on demand; for another task (a ptrace
 * SETREGS from its tracer) only if its mm already has it (the native projection belongs to the tracee's own entries).  0 or -EINVAL.
 */
int lkl_cs_from_linux(struct task_struct *task, u64 *cs)
{
	unsigned int sel;

	if (*cs != LKL_LINUX_SEL_CS32)
		return 0;
	if (task == current) {
		sel = lkl_cs32_alias_sel();
	} else {
		struct mm_struct *mm = task->mm;
		bool have = false;

		if (mm) {
			mmap_read_lock(mm);
			have = lkl_ldt_entry_locked(mm, LKL_LDT_ALIAS_CS32) == LKL_LDT_CS32_DESC;
			mmap_read_unlock(mm);
		}
		sel = have ? lkl_ldt_sel_of(LKL_LDT_ALIAS_CS32) : 0;
	}
	if (!sel)
		return -EINVAL;
	*cs = sel;
	return 0;
}

/*
 * Linux's TLS array (thread.tls[0..2] = GDT entries 12..14) and how its descriptors reach the hardware.  Selectors 0x63 / 0x6b / 0x73 are not loadable natively (FreeBSD's GDT ends at
 * entry 12), so a thread's segment register holds Linux's selector in thread.fs_sel / gs_sel and every register image gets the native stand-in (lkl_seg_native):
 *   - an ELF32 task and a flat descriptor (glibc's TLS): FreeBSD's per-thread flat FS / GS descriptor, whose base the core keeps in pcb_fsbase / pcb_gsbase: no alias;
 *   - anything else (a byte-granular TEB, a 64-bit task running compat code): this thread's LDT alias of that slot, an entry of the mm's table above the guest's range, written when the
 *     descriptor is set, so the hardware resolves it with ANY limit / flags.
 * The alias pool is the native LDT of the process (machdep.max_ldt_segment, 512 by default): 447 aliases per process, shared by its threads; a flat ELF32 TLS needs none.
 */
static bool lkl_tls_needs_alias(const struct thread_struct *thread, u64 desc)
{
	const struct lkl_ext_user_ldt_ops *ops = READ_ONCE(lkl_ldt_ops);

	return desc && !(thread->ia32_process && ops && ops->native_tls && lkl_tls_desc_flat(desc));
}

/* The alias indices live in `mm`: every other task that shares it (other thread groups too: a CLONE_VM child) and `task` itself, in `used`; returns how many.  A table entry whose alias
 * owner has exited is stale, not live: nothing clears it when the thread goes.  mmap_lock is held for writing, so allocators of one mm are serialized. */
static u32 lkl_tls_alias_collect(struct task_struct *task, struct mm_struct *mm, unsigned long *used)
{
	struct task_struct *p, *t;
	u32 k, live = 0;

	rcu_read_lock();
	for_each_process_thread(p, t) {
		if (t == task || t->mm != mm || (READ_ONCE(t->flags) & PF_EXITING))
			continue;
		for (k = 0; k < LKL_TLS_ENTRIES; k++) {
			if (t->thread.tls_alias[k]) {
				__set_bit(t->thread.tls_alias[k], used);
				live++;
			}
		}
	}
	rcu_read_unlock();
	for (k = 0; k < LKL_TLS_ENTRIES; k++)
		if (task->thread.tls_alias[k])
			__set_bit(task->thread.tls_alias[k], used);
	return live;
}

/* A free alias index in `task`'s mm (see lkl_tls_alias_collect). */
static u32 lkl_tls_alias_pick(struct task_struct *task, struct mm_struct *mm)
{
	unsigned long used[BITS_TO_LONGS(LKL_LDT_MAX_ENTRIES)] = { 0 };
	u32 i, live = lkl_tls_alias_collect(task, mm, used);

	/* from the top of the table down to the guest's own entries */
	for (i = LKL_LDT_ALIAS_TLS_LAST + 1u; i-- > (mm->context.ldt ? mm->context.ldt->user_nr : 0);)
		if (!test_bit(i, used))
			return i;
	/* Exhausted: the alias area of the process is full (docs section 12).  A counter and the last tgid/live count, never a print. */
	__atomic_add_fetch(&lkl_tls_exhausted, 1, __ATOMIC_RELAXED);
	__atomic_store_n(&lkl_tls_exhausted_tgid, (u64)task_tgid_nr(task), __ATOMIC_RELAXED);
	__atomic_store_n(&lkl_tls_exhausted_live, (u64)live, __ATOMIC_RELAXED);
	return 0;
}

/* Install `desc` (0 = clear) as `task`'s TLS slot `slot`: the alias of the slot follows (written / freed), then the slot itself.  0 or a negative errno; nothing changes on failure. */
static long lkl_tls_install(struct task_struct *task, struct mm_struct *mm, u32 slot, u64 desc)
{
	struct thread_struct *thread = &task->thread;
	u32 idx = thread->tls_alias[slot];
	bool need = lkl_tls_needs_alias(thread, desc);
	long ret = 0;

	if (!READ_ONCE(lkl_ldt_ops))
		return -ENOSYS;		/* no native projection: the selector could never be loaded */
	if (need || idx) {
		if (!mm)
			return -EINVAL;
		if (mmap_write_lock_killable(mm))
			return -EINTR;
		if (need && !idx) {
			idx = lkl_tls_alias_pick(task, mm);
			if (!idx)
				ret = -ENOSPC;
		}
		if (!ret && idx)
			ret = lkl_ldt_set_locked(mm, task, idx, need ? desc : 0, false);
		if (!ret) {
			/*
			 * lkl_wine_patch: a cleared slot keeps its (now null) alias index until the thread exits or execs, so a stale copy of the selector in user
			 * memory (a patched Wine TEB) faults like Linux's cleared GDT slot instead of reaching another thread's descriptor once the index is reused.
			 */
			if (!need && idx && READ_ONCE(lkl_wine_patch))
				lkl_wine_count(&lkl_wine_tls_reserved);
			else
				thread->tls_alias[slot] = need ? idx : 0;
		}
		mmap_write_unlock(mm);
		if (ret)
			return ret;
	}
	thread->tls[slot] = desc;
	return 0;
}

/* The slot a set_thread_area(-1) takes: the lowest empty one (arch/x86 get_free_idx), or -1. */
static int lkl_tls_free_slot(const struct task_struct *task)
{
	u32 k;

	for (k = 0; k < LKL_TLS_ENTRIES; k++)
		if (!task->thread.tls[k])
			return (int)k;
	return -1;
}

/*
 * Programs derive a TLS entry number from a segment register they READ (`movw %gs,%ax; shrw $3`: glibc's i386 clone(); `movw %fs,%ax` for the entry the preloader of stock Wine set up, which
 * Wine's ntdll then passes to set_thread_area in EVERY thread it starts).  On Linux the register holds 0x63 + 8k in every thread; here there is no trap on that read, so it returns the native
 * stand-in: the flat FS / GS (0x13 / 0x1b) or the slot's LDT alias (a thread's own: Wine's TEB descriptors are aliases, so a new thread's %fs no longer holds the value its parent read).
 * Entry numbers outside 12..14 are EINVAL on Linux, so one that is such a stand-in's index names the slot the thread's %fs / %gs holds (the flat ones: whenever the register holds a slot).
 * -1 = none.
 */
static int lkl_tls_slot_of_native_index(const struct thread_struct *t, u32 entry, int *rebind)
{
	int kg = lkl_tls_slot_of_sel(t->gs_sel);
	int kf = lkl_tls_slot_of_sel(t->fs_sel);

	if (kg >= 0 && t->gs_nat && entry == (u32)(t->gs_nat >> 3))
		return kg;
	if (kf >= 0 && t->fs_nat && entry == (u32)(t->fs_nat >> 3))
		return kf;
	if (!t->ia32_process)
		return -1;
	/*
	 * The flat stand-ins' indices (2 / 3).  The register may hold something else by now: stock Wine reads %fs, then its code reloads %fs with 0 (a restored context) and only then calls
	 * set_thread_area(read value >> 3).  Linux does not look at the register, so the slot the program last loaded into it is the one named; the register is then bound to it again (the
	 * program reloads the selector it was told next, the native stand-in follows the slot's descriptor).
	 */
	if (entry == (LKL_NATIVE_UGSSEL >> 3)) {
		if (kg < 0 && t->gs_hint && t->tls[t->gs_hint - 1]) {
			kg = t->gs_hint - 1;
			if (rebind)
				*rebind = 2;
		}
		if (kg >= 0)
			return kg;
	}
	if (entry == (LKL_NATIVE_UFSSEL >> 3)) {
		if (kf < 0 && t->fs_hint && t->tls[t->fs_hint - 1]) {
			kf = t->fs_hint - 1;
			if (rebind)
				*rebind = 1;
		}
		if (kf >= 0)
			return kf;
	}
	return -1;
}

/*
 * i386 syscall 243 (an ELF32 task's own, and the core's `int $0x80` conversion for 64-bit code).  arch/x86 tls.c do_set_thread_area: entry_number -1 allocates (ESRCH when the three are
 * taken) and is written back first, then the descriptor is checked and stored; the empty / all-zero forms clear.
 */
long lkl_ia32_set_thread_area(unsigned long uptr)
{
	struct lkl_user_desc ud;
	void __user *up = (void __user *)(uptr & 0xffffffffUL);
	int empty, ret, free_slot, rebind = 0;
	u32 slot;

	if (copy_from_user(&ud, up, sizeof(ud)))
		return -EFAULT;
	if (ud.entry_number != 0xffffffffu && (ud.entry_number < LKL_TLS_ENTRY_MIN || ud.entry_number >= LKL_TLS_ENTRY_MIN + LKL_TLS_ENTRIES) &&
	    (free_slot = lkl_tls_slot_of_native_index(&current->thread, ud.entry_number, &rebind)) >= 0)
		ud.entry_number = LKL_TLS_ENTRY_MIN + free_slot;
	ret = lkl_tls_user_desc_check(&ud, &empty);
	if (ret)
		return -ret;
	if (ud.entry_number == 0xffffffffu) {
		free_slot = lkl_tls_free_slot(current);
		if (free_slot < 0)
			return -ESRCH;
		slot = (u32)free_slot;
		if (put_user(LKL_TLS_ENTRY_MIN + slot, (u32 __user *)up))
			return -EFAULT;
	} else {
		slot = ud.entry_number - LKL_TLS_ENTRY_MIN;
	}
	ret = lkl_tls_install(current, current->mm, slot, empty ? 0 : lkl_ldt_fill(&ud, 0));
	if (!ret && rebind == 1 && lkl_tls_slot_of_sel(current->thread.fs_sel) < 0 && current->thread.tls[slot])
		current->thread.fs_sel = LKL_LINUX_SEL_TLS(slot);	/* the register named by the stand-in's index holds this slot again (see lkl_tls_slot_of_native_index) */
	if (!ret && rebind == 2 && lkl_tls_slot_of_sel(current->thread.gs_sel) < 0 && current->thread.tls[slot])
		current->thread.gs_sel = LKL_LINUX_SEL_TLS(slot);
	return ret;
}

/* i386 syscall 244 (ELF32 tasks) and PTRACE_GET_THREAD_AREA / PTRACE_SET_THREAD_AREA: `entry` names the slot (ptrace: its addr argument).  Both ABIs' tracers use the tracee's slots. */
long lkl_ia32_ptrace_thread_area(struct task_struct *task, u32 entry, void __user *address, bool write)
{
	struct lkl_user_desc ud;
	int empty, ret;

	if (entry < LKL_TLS_ENTRY_MIN || entry >= LKL_TLS_ENTRY_MIN + LKL_TLS_ENTRIES)
		return -EINVAL;
	if (!write) {
		lkl_ldt_unfill(task->thread.tls[entry - LKL_TLS_ENTRY_MIN], &ud);
		ud.entry_number = entry;
		return copy_to_user(address, &ud, sizeof(ud)) ? -EFAULT : 0;
	}
	if (copy_from_user(&ud, address, sizeof(ud)))
		return -EFAULT;
	ud.entry_number = entry;	/* ptrace's addr argument, not ud.entry_number, selects the slot */
	ret = lkl_tls_user_desc_check(&ud, &empty);
	if (ret)
		return -ret;
	return lkl_tls_install(task, task->mm, entry - LKL_TLS_ENTRY_MIN, empty ? 0 : lkl_ldt_fill(&ud, 0));
}

long lkl_ia32_get_thread_area(unsigned long uptr)
{
	u32 entry;

	if (!current->thread.ia32_process)
		return -ENOSYS;
	if (get_user(entry, (u32 __user *)(uptr & 0xffffffffUL)))
		return -EFAULT;
	return lkl_ia32_ptrace_thread_area(current, entry, (void __user *)(uptr & 0xffffffffUL), false);
}

/*
 * copy_thread(): the child starts with its parent's TLS array (a thread or a fork child inherits every entry), CLONE_SETTLS then installs one descriptor, named by the user_desc's
 * entry_number (arch/x86 do_set_thread_area(p, -1, tls, 0): no allocation).  Aliases: a child that shares the mm gets its own for every slot that needs one; a fork child owns a copy of
 * the table and keeps the parent's indices.  `tls_ptr` is the user_desc (ELF32 CLONE_SETTLS) or 0.
 */
int lkl_tls_clone(struct task_struct *child, unsigned long clone_flags, unsigned long tls_ptr)
{
	struct thread_struct *ct = &child->thread;
	const struct thread_struct *pt = &current->thread;
	struct lkl_user_desc ud;
	int empty, ret;
	u32 k;

	memcpy(ct->tls, pt->tls, sizeof(ct->tls));
	if (clone_flags & CLONE_VM) {
		memset(ct->tls_alias, 0, sizeof(ct->tls_alias));
		for (k = 0; k < LKL_TLS_ENTRIES; k++) {
			u64 desc = ct->tls[k];

			ct->tls[k] = 0;			/* lkl_tls_install stores it once its alias exists */
			ret = lkl_tls_install(child, current->mm, k, desc);		/* the shared mm (the child's mm pointer may not be set yet) */
			if (ret)
				return ret;
		}
	} else {
		memcpy(ct->tls_alias, pt->tls_alias, sizeof(ct->tls_alias));
	}
	if (!tls_ptr)
		return 0;
	if (copy_from_user(&ud, (void __user *)(tls_ptr & 0xffffffffUL), sizeof(ud)))
		return -EFAULT;
	if (ud.entry_number == 0xffffffffu)
		return -EINVAL;
	/*
	 * glibc's i386 clone() builds the entry number of the new thread's descriptor from the %gs it READS (`movw %gs,%ax; shrw $3`): the register holds Linux's selector 0x63 + 8k on
	 * Linux.  Here `mov %gs,%ax` returns the native stand-in (the flat GS 0x1b, or the alias's LDT selector) -- there is no trap on that read -- so an entry number that is
	 * the native selector's index names the slot the thread's %gs (or %fs) holds.
	 */
	if (ud.entry_number < LKL_TLS_ENTRY_MIN || ud.entry_number >= LKL_TLS_ENTRY_MIN + LKL_TLS_ENTRIES) {
		int ks = lkl_tls_slot_of_native_index(pt, ud.entry_number, NULL);

		if (ks >= 0)
			ud.entry_number = LKL_TLS_ENTRY_MIN + ks;
	}
	ret = lkl_tls_user_desc_check(&ud, &empty);
	if (ret)
		return -ret;
	return lkl_tls_install(child, (clone_flags & CLONE_VM) ? current->mm : child->mm, ud.entry_number - LKL_TLS_ENTRY_MIN, empty ? 0 : lkl_ldt_fill(&ud, 0));
}

/* The native stand-in of a Linux-visible segment selector (see the TLS comment above); *base follows a TLS selector's descriptor.  0 for a TLS selector that has no stand-in. */
static u16 lkl_seg_native(struct task_struct *task, bool gs, u16 sel, u64 *base)
{
	struct thread_struct *thread = &task->thread;
	int k = lkl_tls_slot_of_sel(sel);
	u64 desc;

	if (k < 0)
		return sel;
	desc = thread->tls[k];
	if (!desc)
		return 0;
	*base = lkl_ldt_desc_base(desc);
	if (!lkl_tls_needs_alias(thread, desc))
		return gs ? LKL_NATIVE_UGSSEL : LKL_NATIVE_UFSSEL;
	return thread->tls_alias[k] ? (u16)lkl_ldt_sel_of(thread->tls_alias[k]) : 0;
}

void lkl_ldt_export_tls(struct task_struct *task, struct lkl_ext_user_regs *out)
{
	struct thread_struct *thread = &task->thread;
	u64 base;

	base = thread->fs_base;
	out->fs = thread->fs_nat = lkl_seg_native(task, false, thread->fs_sel, &base);
	out->fs_base = thread->fs_base = base;
	base = thread->gs_base;
	out->gs = thread->gs_nat = lkl_seg_native(task, true, thread->gs_sel, &base);
	out->gs_base = thread->gs_base = base;
}

/* ---- stock-Wine transition patch (../wine_patch.h, docs/KERNEL_LKL_SEGMENT_ABI.md section 14; boot parameter lkl_wine_patch) --------------------------------- */

/*
 * P-FS.  The faulting `movw %dx|%ax,%fs` of a Wine dispatcher (the FS template) loaded Linux's TLS selector of slot k from a DWORD of the thread's own TEB
 * (r13 = the TEB = the GS base, NT_TIB.Self points to itself, the DWORD still holds that selector): store the slot's alias selector there instead, so the
 * thread's next loads need no #GP.  Only this thread reads that DWORD (through %r13 / %gs), and the alias is this thread's own for its lifetime.
 */
static void lkl_wine_patch_fs(const struct pt_regs *regs, int k)
{
	struct thread_struct *thread = &current->thread;
	unsigned char b[LKL_WP_FS_BEFORE + LKL_WP_FS_INSN];
	unsigned long ea;
	u64 self;
	u32 cur;
	long d;

	if (regs->ip < LKL_WP_FS_BEFORE || copy_from_user(b, (const void __user *)(regs->ip - LKL_WP_FS_BEFORE), sizeof(b)))
		goto declined;
	d = lkl_wp_match_fs(b);
	if (d < 0 || regs->r13 != thread->gs_base || !thread->tls_alias[k])
		goto declined;
	if (get_user(self, (const u64 __user *)(regs->r13 + LKL_WP_TEB_SELF)) || self != regs->r13)
		goto declined;
	ea = regs->r13 + (unsigned long)d;
	if (!IS_ALIGNED(ea, sizeof(cur)) || get_user(cur, (const u32 __user *)ea) || cur != LKL_LINUX_SEL_TLS(k))
		goto declined;
	if (put_user((u32)lkl_ldt_sel_of(thread->tls_alias[k]), (u32 __user *)ea)) {
		lkl_wine_count(&lkl_wine_patch_failed);
		return;
	}
	lkl_wine_count(&lkl_wine_patch_fs_count);
	return;
declined:
	lkl_wine_count(&lkl_wine_patch_declined);
}

/* Private executable memory only: never a shared mapping (its file or its other mappers would change), never device or hugetlb memory. */
static bool lkl_wine_vma_patchable(const struct vm_area_struct *vma)
{
	return (vma->vm_flags & VM_EXEC) && (vma->vm_flags & VM_MAYWRITE) &&
	       !(vma->vm_flags & (VM_SHARED | VM_MAYSHARE | VM_IO | VM_PFNMAP | VM_MIXEDMAP | VM_HUGETLB));
}

/* Read authoritative guest bytes with mmap_lock already held. GUP must not drop the lock. */
static bool lkl_wine_read_locked(struct mm_struct *mm, unsigned long addr, void *out, size_t len)
{
	u8 *dst = out;

	while (len) {
		struct page *page;
		size_t offset = offset_in_page(addr);
		size_t n = min_t(size_t, len, PAGE_SIZE - offset);
		const u8 *kaddr;

		if (get_user_pages_remote(mm, addr, 1, 0, &page, NULL) != 1)
			return false;
		kaddr = kmap_local_page(page);
		memcpy(dst, kaddr + offset, n);
		kunmap_local(kaddr);
		put_page(page);
		addr += n;
		dst += n;
		len -= n;
	}
	return true;
}

/*
 * Replace the matched Wine CS load with `new` (all seven bytes within one page).
 * -EACCES and -EINVAL are non-matches; other negative errno means the write failed.
 * Cross-modifying-code safety (x86 SDM vol. 3 8.1.3): no CPU may fetch the bytes while they change.  Under the mmap write lock (no Linux fault can map
 * the page meanwhile, so nothing can project it natively): GUP with FOLL_FORCE | FOLL_WRITE gives this mm its own anonymous copy of the page (a file
 * page stays untouched); the MMU notifier start synchronously revokes the page from every native projection of the mm (ext_user mm_pte_notifier.inc);
 * the PTE is cleared while the bytes change (a lockless walker sees no page) and set again afterwards.  The next native fetch faults and projects the
 * complete new bytes.
 */
static int lkl_wine_code_replace(const struct pt_regs *regs, unsigned long addr, const u8 *new)
{
	enum { len = LKL_WP_CS_LOAD_LEN };
	struct mm_struct *mm = current->mm;
	unsigned long page_addr = addr & PAGE_MASK;
	struct mmu_notifier_range range;
	struct vm_area_struct *vma;
	struct page *page = NULL;
	spinlock_t *ptl;
	pte_t *ptep, pte;
	u8 *kaddr;
	u8 b[LKL_WP_CS_BEFORE + LKL_WP_CS_INSN];
	u64 slot;
	u32 segcs;
	int ret;

	if (!mm || (page_addr != ((addr + len - 1) & PAGE_MASK)))
		return -EINVAL;
	mmap_read_lock(mm);
	vma = vma_lookup(mm, addr);
	ret = vma && lkl_wine_vma_patchable(vma) ? 0 : -EACCES;
	mmap_read_unlock(mm);
	if (ret)
		return ret;
	if (mmap_write_lock_killable(mm))
		return -EINTR;
	vma = vma_lookup(mm, addr);
	ret = -EACCES;
	if (!vma || !lkl_wine_vma_patchable(vma))
		goto unlock;
	if (!lkl_wine_read_locked(mm, regs->ip - LKL_WP_CS_BEFORE, b, sizeof(b)) || !lkl_wp_match_cs(b) ||
	    !lkl_wine_read_locked(mm, current->thread.gs_base + LKL_WP_TEB_CPURESERVED, &slot, sizeof(slot)) ||
	    slot + 4 != regs->r13 ||
	    !lkl_wine_read_locked(mm, regs->r13 + LKL_WP_CPU_SEGCS, &segcs, sizeof(segcs)) || segcs != LKL_LINUX_SEL_CS32)
		goto unlock;
	ret = get_user_pages_remote(mm, addr, 1, FOLL_FORCE | FOLL_WRITE | FOLL_SPLIT_PMD, &page, NULL);
	if (ret != 1) {
		page = NULL;
		ret = ret < 0 ? ret : -EFAULT;
		goto unlock;
	}
	ret = -EAGAIN;
	if (!PageAnon(page) || !PageAnonExclusive(page) || PageCompound(page))
		goto put;
	mmu_notifier_range_init(&range, MMU_NOTIFY_CLEAR, 0, mm, page_addr, page_addr + PAGE_SIZE);
	mmu_notifier_invalidate_range_start(&range);
	ret = -EAGAIN;
	ptep = get_locked_pte(mm, page_addr, &ptl);
	if (ptep) {
		pte = ptep_get(ptep);
		if (pte_present(pte) && pte_pfn(pte) == page_to_pfn(page)) {
			pte = ptep_clear_flush(vma, page_addr, ptep);
			kaddr = kmap_local_page(page);
			if (!memcmp(kaddr + offset_in_page(addr), lkl_wp_cs_original(), len)) {
				memcpy(kaddr + offset_in_page(addr), new, len);
				ret = 0;
			} else {
				ret = -ESTALE;
			}
			kunmap_local(kaddr);
			set_pte_at(mm, page_addr, ptep, pte);
		}
		pte_unmap_unlock(ptep, ptl);
	}
	mmu_notifier_invalidate_range_end(&range);
put:
	put_page(page);
unlock:
	mmap_write_unlock(mm);
	return ret;
}

/*
 * P-CS.  The faulting `ljmp *(%r14)` to Linux's 0x23 is wow64cpu's far-jump tail (the CS template), r13 is the thread's CPU area (TEB TlsSlots[
 * WOW64_TLS_CPURESERVED] + 4) and its SegCs is 0x23: replace the load of that SegCs by `mov $alias,%edx`.  On this path SegCs is always the cs32_sel the
 * entry just stored (a changed context takes the RESET_STATE iretq path instead, cpu.c:206-207), so the constant is what the load would have given, mapped.
 * The alias is index N-1 of the mm's table, installed for the life of the mm (fork copies table and page, exec drops both).
 */
static void lkl_wine_patch_cs(const struct pt_regs *regs, const struct lkl_ext_user_segemu *rq, unsigned int sel)
{
	unsigned char b[LKL_WP_CS_BEFORE + LKL_WP_CS_INSN], repl[LKL_WP_CS_LOAD_LEN];
	unsigned long at = regs->ip - LKL_WP_CS_LOAD_OFF;
	int r;

	if (rq->len != LKL_WP_CS_INSN || rq->ea != regs->r14 || regs->ip < LKL_WP_CS_BEFORE ||
	    copy_from_user(b, (const void __user *)(regs->ip - LKL_WP_CS_BEFORE), sizeof(b)) || !lkl_wp_match_cs(b))
		goto declined;
	lkl_wp_cs_replacement(sel, repl);
	r = lkl_wine_code_replace(regs, at, repl);
	if (r == -EACCES || r == -EINVAL)
		goto declined;
	if (r < 0)
		lkl_wine_count(&lkl_wine_patch_failed);
	else
		lkl_wine_count(&lkl_wine_patch_cs_count);
	return;
declined:
	lkl_wine_count(&lkl_wine_patch_declined);
}

/*
 * Complete a user #GP that the core decoded (struct lkl_ext_user_segemu).  `regs` is the task's pt_regs for the faulting state.  Linux's selector numbers are
 * mapped, everything else is declined WITHOUT changing anything:
 *   FARJMP32  m16:32 at ea; selector 0x23 -> the cs32 alias, ip = offset
 *   IRETQ     frame {rip, cs, rflags, rsp, ss} at the user rsp; cs 0x23 -> the cs32 alias; ss must be a valid ss (native or LDT); rip < 4 GiB
 *   MOV_FS    16-bit value (register, or memory at ea) == a Linux TLS selector (0x63 / 0x6b / 0x73) of a slot that is set -> %fs (or %gs, F_GS) holds that selector (the register image gets
 *             its native stand-in at the next export), the base follows the descriptor; ip += len
 */
long lkl_segemu_apply(struct pt_regs *regs, const struct lkl_ext_user_segemu *rq)
{
	struct thread_struct *thread = &current->thread;
	unsigned int sel;
	u64 base;

	switch (rq->kind) {
	case LKL_SEGEMU_FARJMP32: {
		struct { u32 off; u16 sel; } __packed m;

		if (copy_from_user(&m, (void __user *)rq->ea, sizeof(m)) || m.sel != LKL_LINUX_SEL_CS32)
			return LKL_EXT_USER_SEGEMU_DECLINED;
		sel = lkl_cs32_alias_sel();
		if (!sel)
			return LKL_EXT_USER_SEGEMU_DECLINED;
		if (READ_ONCE(lkl_wine_patch))
			lkl_wine_patch_cs(regs, rq, sel);	/* before ip moves: the template is read relative to the faulting instruction */
		regs->ip = m.off;
		regs->cs = sel;
		return 0;
	}
	case LKL_SEGEMU_IRETQ: {
		u64 f[5];

		if (copy_from_user(f, (void __user *)regs->sp, sizeof(f)) || f[1] != LKL_LINUX_SEL_CS32 || (f[0] >> 32) || (f[4] >> 16) ||
		    lkl_ldt_sel_check(current, (unsigned int)f[4], LKL_SEG_SS, &base))
			return LKL_EXT_USER_SEGEMU_DECLINED;
		sel = lkl_cs32_alias_sel();
		if (!sel)
			return LKL_EXT_USER_SEGEMU_DECLINED;
		regs->ip = f[0];
		regs->cs = sel;
		regs->flags = lkl_iret_flags(regs->flags, f[2]);
		regs->sp = f[3];
		regs->ss = (unsigned int)f[4];
		return 0;
	}
	case LKL_SEGEMU_MOV_FS: {
		u16 v;
		bool gs = rq->flags & LKL_SEGEMU_F_GS;
		bool compat = rq->flags & LKL_SEGEMU_F_COMPAT;
		int k;

		if (rq->flags & LKL_SEGEMU_F_MEM) {
			if (copy_from_user(&v, (void __user *)rq->ea, sizeof(v)))
				return LKL_EXT_USER_SEGEMU_DECLINED;
		} else {
			v = (u16)rq->value;
		}
		/* A Linux TLS selector (0x63 / 0x6b / 0x73) naming a slot that is set, and that the register image can carry: %gs only in an ELF32 task (a 64-bit task's GS base is its TEB64 and Wine
		 * never loads one); the native stand-in exists (an alias, or the flat FS / GS of an ELF32 task).  Anything else is the ordinary fault. */
		k = lkl_tls_slot_of_sel(v);
		if (k < 0 || !thread->tls[k] || (gs && !thread->ia32_process) || (!compat && gs))
			return LKL_EXT_USER_SEGEMU_DECLINED;
		if (lkl_tls_needs_alias(thread, thread->tls[k]) && !thread->tls_alias[k])
			return LKL_EXT_USER_SEGEMU_DECLINED;
		base = lkl_ldt_desc_base(thread->tls[k]);
		if (gs) {
			thread->gs_sel = v;
			thread->gs_base = base;
			thread->gs_hint = k + 1;
		} else {
			thread->fs_sel = v;
			thread->fs_base = base;
			thread->fs_hint = k + 1;
		}
		if (READ_ONCE(lkl_wine_patch) && k == 0 && !gs && !compat && !(rq->flags & LKL_SEGEMU_F_MEM) &&
		    lkl_tls_needs_alias(thread, thread->tls[k]))
			lkl_wine_patch_fs(regs, k);
		regs->ip += rq->len;
		if (compat)
			regs->ip = (u32)regs->ip;
		return 0;
	}
	}
	return LKL_EXT_USER_SEGEMU_DECLINED;
}
