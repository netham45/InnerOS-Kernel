// SPDX-License-Identifier: GPL-2.0-only
#include <linux/elf.h>
#include <linux/err.h>
#include <linux/atomic.h>
#include <linux/gfp.h>
#include <linux/init.h>
#include <linux/kernel.h>
#include <linux/math64.h>
#include <linux/mm.h>
#include <linux/sched.h>
#include <linux/time_namespace.h>
#include <linux/timekeeper_internal.h>
#include <vdso/datapage.h>

#include <asm/ext_user.h>
#include <asm/host_ops.h>
#ifdef CONFIG_LKL_EXT_USER_QUARTET
#include <asm/ext_user_mm.h>
#endif
#include <asm/lkl_vdso32_bridge.h>
#include <asm/page.h>
#include <asm/vdso.h>
#include <asm/vdso/vsyscall.h>

#ifdef CONFIG_COMPAT
#include "ldt.h"
#endif

#define LKL_VVAR_DATA_OFFSET 128UL
#define LKL_VVAR_PAGES 4UL
#define LKL_TSC_CALIBRATION_NS (20ULL * NSEC_PER_MSEC)
#define LKL_TSC_SHIFT 24U

static u8 lkl_vdso_boot_page[PAGE_SIZE] __aligned(PAGE_SIZE);
struct vdso_data *lkl_vdso_data =
	(struct vdso_data *)(lkl_vdso_boot_page + LKL_VVAR_DATA_OFFSET);

static struct page *lkl_vvar_page;
static void *lkl_vdso_text_data;
static const struct vdso_image *lkl_vdso_image;
#ifdef CONFIG_COMPAT
static u8 *lkl_vdso32_text_data;
static const struct vm_special_mapping lkl_vdso32_mapping;
static bool lkl_vdso32_syscall_requested = true;
static bool lkl_vdso32_syscall_ready;

static int __init vdso32_syscall_setup(char *value)
{
	return kstrtobool(value, &lkl_vdso32_syscall_requested) == 0;
}
__setup("lkl_ia32_vdso_syscall=", vdso32_syscall_setup);
#endif
static struct arch_vdso_data lkl_tsc_data;
static bool lkl_tsc_ready;
/*
 * Immutable copy of the calibration line for in-kernel time: lkl_tsc_data (the vDSO's copy) is published unchanged by every timekeeping update
 * too, so both clocks evaluate the same line; this copy needs no seqcount and is safe from any context.
 */
static u64 lkl_fast_tsc_base, lkl_fast_ns_base;
static u32 lkl_fast_mult;
static bool lkl_fast_ready;
static unsigned int __read_mostly vdso_enabled = 1;

static int __init vdso_setup(char *value)
{
	vdso_enabled = simple_strtoul(value, NULL, 0);
	return 1;
}
__setup("vdso=", vdso_setup);


static __always_inline u64 lkl_rdtsc_ordered(void)
{
	u32 low, high;

	asm volatile("lfence; rdtsc" : "=a" (low), "=d" (high) :: "memory");
	return ((u64)high << 32) | low;
}

static void lkl_cpuid(u32 leaf, u32 subleaf, u32 *a, u32 *b, u32 *c, u32 *d)
{
	asm volatile("cpuid" : "=a" (*a), "=b" (*b), "=c" (*c), "=d" (*d) :
		     "0" (leaf), "2" (subleaf));
}

/*
 * TSC frequency from CPUID (invariant TSC with leaf 0x15/0x16 data); 0 when
 * the CPU does not advertise it.  No waiting.
 */
static u64 lkl_tsc_cpuid_frequency(void)
{
	u32 a, b, c, d, max_leaf, max_extended;
	bool invariant = false;

	lkl_cpuid(0x80000000, 0, &max_extended, &b, &c, &d);
	if (max_extended >= 0x80000007) {
		lkl_cpuid(0x80000007, 0, &a, &b, &c, &d);
		invariant = d & (1U << 8);
	}
	lkl_cpuid(0, 0, &max_leaf, &b, &c, &d);
	if (invariant && max_leaf >= 0x15) {
		lkl_cpuid(0x15, 0, &a, &b, &c, &d);
		if (a && b && c)
			return div64_u64((u64)c * b, a);
	}
	if (invariant && max_leaf >= 0x16) {
		lkl_cpuid(0x16, 0, &a, &b, &c, &d);
		if (a)
			return (u64)a * 1000000ULL;
	}
	return 0;
}

/* Install the calibration line for a known frequency; false if unusable. */
static bool lkl_tsc_install(u64 frequency)
{
	u64 numerator, before, after;
	u32 mult;

	if (!frequency)
		return false;
	numerator = NSEC_PER_SEC << LKL_TSC_SHIFT;
	mult = div64_u64(numerator + frequency / 2, frequency);
	if (!mult)
		return false;
	before = lkl_rdtsc_ordered();
	lkl_tsc_data.ns_base = lkl_ops->time();
	after = lkl_rdtsc_ordered();
	lkl_tsc_data.tsc_base = before + (after - before) / 2;
	lkl_tsc_data.tsc_mult = mult;
	lkl_tsc_data.tsc_shift = LKL_TSC_SHIFT;
	lkl_fast_tsc_base = lkl_tsc_data.tsc_base;
	lkl_fast_ns_base = lkl_tsc_data.ns_base;
	lkl_fast_mult = mult;
	smp_wmb();
	WRITE_ONCE(lkl_fast_ready, true);
	return true;
}

/*
 * Hypervisors commonly omit CPUID.80000007H:EDX[8] even when the virtual TSC
 * is synchronized.  Qualify that case against the host monotonic clock with
 * two independent windows of at least LKL_TSC_CALIBRATION_NS each; windows
 * that disagree keep the syscall fallback for good.  The windows are measured
 * by poll steps that run from timekeeping updates and from lkl_tsc_time_ns()
 * - nothing ever waits for a window to elapse (a boot-time busy loop would
 * hold the CPU lease and spin: plan 5 forbids both).
 */
enum {
	LKL_CAL_NONE,		/* no polling: CPUID calibrated, or not started */
	LKL_CAL_FIRST,		/* first window open */
	LKL_CAL_SECOND,		/* second window open */
	LKL_CAL_BUSY,		/* one poller is closing a window */
	LKL_CAL_DONE,
	LKL_CAL_FAILED,
};

static struct {
	u32 phase;
	u64 ns0, tsc0, first;
} lkl_cal;

static void lkl_tsc_calibration_poll(void)
{
	u32 phase = READ_ONCE(lkl_cal.phase);
	u64 now_ns, tsc, dns, dtsc, freq, second, difference;

	if (phase != LKL_CAL_FIRST && phase != LKL_CAL_SECOND)
		return;
	now_ns = lkl_ops->time();
	tsc = lkl_rdtsc_ordered();
	if (now_ns - lkl_cal.ns0 < LKL_TSC_CALIBRATION_NS)
		return;
	/* Keep calibration's arbitration independent of Linux's UP IRQ-flag emulation. */
	if (!__atomic_compare_exchange_n(&lkl_cal.phase, &phase, LKL_CAL_BUSY,
					 false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
		return;
	dns = now_ns - lkl_cal.ns0;
	dtsc = tsc - lkl_cal.tsc0;
	if (!dns || tsc <= lkl_cal.tsc0) {
		WRITE_ONCE(lkl_cal.phase, LKL_CAL_FAILED);
		return;
	}
	freq = mul_u64_u64_div_u64(dtsc, NSEC_PER_SEC, dns);
	if (phase == LKL_CAL_FIRST) {
		lkl_cal.first = freq;
		lkl_cal.ns0 = now_ns;
		lkl_cal.tsc0 = tsc;
		smp_store_release(&lkl_cal.phase, LKL_CAL_SECOND);
		return;
	}
	second = freq;
	difference = lkl_cal.first > second ? lkl_cal.first - second :
		second - lkl_cal.first;
	if (!lkl_cal.first || !second ||
	    difference > div64_u64(lkl_cal.first, 1000) ||
	    !lkl_tsc_install(lkl_cal.first / 2 + second / 2 +
			     (lkl_cal.first & second & 1))) {
		smp_store_release(&lkl_cal.phase, LKL_CAL_FAILED);
		return;
	}
	smp_store_release(&lkl_tsc_ready, true);
	smp_store_release(&lkl_cal.phase, LKL_CAL_DONE);
}

/* Starts calibration; never waits.  False only for an impossible host. */
static bool lkl_tsc_calibrate_begin(void)
{
	u64 frequency = lkl_tsc_cpuid_frequency();

	if (frequency) {
		if (!lkl_tsc_install(frequency)) {
			lkl_cal.phase = LKL_CAL_FAILED;
			return false;
		}
		smp_store_release(&lkl_tsc_ready, true);
		lkl_cal.phase = LKL_CAL_DONE;
		return true;
	}
	lkl_cal.ns0 = lkl_ops->time();
	lkl_cal.tsc0 = lkl_rdtsc_ordered();
	smp_store_release(&lkl_cal.phase, LKL_CAL_FIRST);
	return true;
}

/*
 * Host monotonic nanoseconds from the calibrated TSC line, with no system
 * call (lkl_ops->time() is clock_gettime(): a real syscall on the PS5).
 * False until calibration succeeded; the caller then asks the host.
 */
bool lkl_tsc_time_ns(u64 *ns)
{
	u64 now, base;

	if (!READ_ONCE(lkl_fast_ready)) {
		lkl_tsc_calibration_poll();
		if (!READ_ONCE(lkl_fast_ready))
			return false;
	}
	smp_rmb();
	now = lkl_rdtsc_ordered();
	base = lkl_fast_tsc_base;
	*ns = lkl_fast_ns_base + mul_u64_u32_shr(
		now < base ? 0 : now - base, lkl_fast_mult, LKL_TSC_SHIFT);
	return true;
}

#if defined(LKL_PF) && LKL_PF
/* Like lkl_tsc_time_ns(), but never drives calibration from a hot capture
 * site, and also accepts a saved point before the calibration anchor. */
u64 lkl_pf_guest_tsc_ns(u64 tsc);
u64 lkl_pf_guest_tsc_ns(u64 tsc)
{
	u64 base, ns, delta;

	if (!tsc || !smp_load_acquire(&lkl_fast_ready))
		return 0;
	base = lkl_fast_tsc_base;
	ns = lkl_fast_ns_base;
	if (tsc >= base)
		return ns + mul_u64_u32_shr(tsc - base, lkl_fast_mult,
					    LKL_TSC_SHIFT);
	delta = mul_u64_u32_shr(base - tsc, lkl_fast_mult, LKL_TSC_SHIFT);
	return delta < ns ? ns - delta : 0;
}
#endif

/* TSC cycles to nanoseconds on the calibrated line; 0 before calibration. */
u64 lkl_tsc_cycles_to_ns(u64 cycles)
{
	if (!READ_ONCE(lkl_fast_ready))
		return 0;
	return mul_u64_u32_shr(cycles, lkl_fast_mult, LKL_TSC_SHIFT);
}

int __init lkl_vdso_time_init(void)
{
	void *address;
#ifdef CONFIG_LKL_EXT_USER_QUARTET
	struct page *owner;
	unsigned int i;
#endif

	BUILD_BUG_ON(LKL_VVAR_DATA_OFFSET +
		     sizeof(struct vdso_data) * CS_BASES > PAGE_SIZE);
#ifdef CONFIG_LKL_EXT_USER_QUARTET
	owner = alloc_pages(GFP_KERNEL | __GFP_ZERO, 2);
	if (!owner)
		return -ENOMEM;
	split_page(owner, 2);
	lkl_vvar_page = owner;
	for (i = 1; i < 4; i++)
		put_page(owner + i);
#else
	lkl_vvar_page = alloc_page(GFP_KERNEL | __GFP_ZERO);
#endif
	if (!lkl_vvar_page)
		return -ENOMEM;
	address = page_address(lkl_vvar_page);
	memcpy(address, lkl_vdso_boot_page, PAGE_SIZE);
	WRITE_ONCE(lkl_vdso_data,
		   (struct vdso_data *)(address + LKL_VVAR_DATA_OFFSET));
	/* Never waits: without CPUID frequency data the clock is qualified by
	 * later poll steps; until then the vDSO runs in NONE mode (syscall). */
	return lkl_tsc_calibrate_begin() ? 0 : -ENODEV;
}

/*
 * Keep one continuous affine TSC timeline.  Every timekeeping update publishes
 * the same calibrated line unchanged (no rebase: a truncating rebase lost about
 * 0.5 ns per update, 0.5 ns x HZ per second); it never replaces ns_base with a later
 * noisy host sample.  Thus a seqlock generation change cannot move time backwards.
 * Hardware-advertised invariant TSC uses CPUID frequency data.  Virtual CPUs
 * whose hypervisor omits that bit are admitted only when two independent
 * calibration windows agree with the host monotonic clock; otherwise
 * clock_mode stays NONE and the vDSO takes the syscall fallback.
 */
void lkl_vdso_update_vsyscall(struct vdso_data *vdata, struct timekeeper *tk)
{
	(void)tk;
	lkl_tsc_calibration_poll();
	if (!smp_load_acquire(&lkl_tsc_ready)) {
		/* Not (yet) calibrated: the generic code just copied the
		 * clocksource's LKL_TSC mode, which would make the vDSO read
		 * an empty line.  Keep the syscall fallback. */
		vdata[CS_HRES_COARSE].clock_mode = VDSO_CLOCKMODE_NONE;
		vdata[CS_RAW].clock_mode = VDSO_CLOCKMODE_NONE;
		return;
	}
	/* The calibrated line is published UNCHANGED.  It used to be rebased here (ns_base += mul_u64_u32_shr(tsc - tsc_base, mult, shift); tsc_base = tsc):
	 * every rebase truncates the fraction of a nanosecond (about 0.5 ns per update on average), so the vDSO clock lost about 0.5 ns x HZ per second against
	 * the in-kernel clock (lkl_tsc_time_ns(), which evaluates the one anchor): 49 ns/s at HZ=100 (213 us after 72 minutes), 0.5 us/s at HZ=1000 (2.1 ms after
	 * 72 minutes), and every absolute timeout computed from clock_gettime() expired early by that lag.  The product delta * mult is 96 bits (the vDSO
	 * and the core's fast path use a 128-bit multiply), so the old anchor needs no rebasing, and a host CPU whose TSC lags is clamped at the anchor
	 * (now < base), far in the past. */
	vdata[CS_HRES_COARSE].arch_data = lkl_tsc_data;
	vdata[CS_RAW].arch_data = lkl_tsc_data;
}

struct vdso_data *arch_get_vdso_data(void *vvar_page)
{
	return vvar_page + LKL_VVAR_DATA_OFFSET;
}

int __init init_vdso_image(const struct vdso_image *image)
{
	void *destination;

	if (!image || !image->size || (image->size & ~PAGE_MASK) ||
	    image->sym_vvar_start != -(long)(LKL_VVAR_PAGES * PAGE_SIZE) ||
	    image->sym_vvar_page != image->sym_vvar_start ||
	    image->sym_timens_page != -(long)PAGE_SIZE)
		return -EINVAL;
#ifdef CONFIG_LKL_EXT_USER_QUARTET
	destination = alloc_pages_exact(ALIGN(image->size,
		LKL_EXT_USER_PROJECT_GRANULE), GFP_KERNEL | __GFP_ZERO);
#else
	destination = alloc_pages_exact(image->size, GFP_KERNEL | __GFP_ZERO);
#endif
	if (!destination)
		return -ENOMEM;
#ifdef CONFIG_COMPAT
	if (image == &vdso_image_32)
		lkl_vdso32_text_data = destination;
	else
#endif
	{
		lkl_vdso_text_data = destination;
		lkl_vdso_image = image;
	}
	memcpy(destination, image->data, image->size);
	return 0;
}

static vm_fault_t lkl_vdso_fault(const struct vm_special_mapping *mapping,
				 struct vm_area_struct *vma,
				 struct vm_fault *vmf)
{
	unsigned long offset = vmf->pgoff << PAGE_SHIFT;
	struct page *page;

	const struct vdso_image *image = lkl_vdso_image;
	void *data = lkl_vdso_text_data;

#ifdef CONFIG_COMPAT
	if (mapping == &lkl_vdso32_mapping) {
		image = &vdso_image_32;
		data = lkl_vdso32_text_data;
	}
#endif
	(void)vma;
	if (!image || !data || offset >= image->size)
		return VM_FAULT_SIGBUS;
	page = virt_to_page(data + offset);
	get_page(page);
	vmf->page = page;
	return 0;
}

static vm_fault_t lkl_vvar_fault(const struct vm_special_mapping *mapping,
				 struct vm_area_struct *vma,
				 struct vm_fault *vmf)
{
	struct page *timens_page = find_timens_vvar_page(vma);
	struct page *page;

	(void)mapping;
	if (vmf->pgoff == 0)
		page = timens_page ? timens_page : lkl_vvar_page;
	else if (vmf->pgoff == LKL_VVAR_PAGES - 1 && timens_page)
		page = lkl_vvar_page;
	else
		return VM_FAULT_SIGBUS;
	if (!page)
		return VM_FAULT_SIGBUS;
	get_page(page);
	vmf->page = page;
	return 0;
}

static int lkl_vdso_mremap(const struct vm_special_mapping *mapping,
			   struct vm_area_struct *new_vma)
{
	(void)mapping;
	WRITE_ONCE(new_vma->vm_mm->context.vdso, (void __user *)new_vma->vm_start);
	return 0;
}

static const struct vm_special_mapping lkl_vdso_mapping = {
	.name = "[vdso]",
	.fault = lkl_vdso_fault,
	.mremap = lkl_vdso_mremap,
};

#ifdef CONFIG_COMPAT
static const struct vm_special_mapping lkl_vdso32_mapping = {
	.name = "[vdso]",
	.fault = lkl_vdso_fault,
	.mremap = lkl_vdso_mremap,
};

unsigned long lkl_ia32_vsyscall(void)
{
	return (unsigned long)current->mm->context.vdso +
		vdso_image_32.sym___kernel_vsyscall;
}

/* The native selector is known when the core registers the LDT ops, before
 * publishing any endpoint. Leave the ELF's original int80 gates untouched
 * when the option is off. No mapped guest text is modified. */
void lkl_vdso32_set_native_cs(unsigned int selector)
{
	const struct vdso_image *image = &vdso_image_32;
	u8 *gate, *sig, *rt_sig;

	if (!lkl_vdso32_syscall_requested || !lkl_vdso32_text_data ||
	    lkl_vdso32_syscall_ready || !selector)
		return;

	gate = lkl_vdso32_text_data + image->sym___kernel_vsyscall;
	sig = lkl_vdso32_text_data + image->sym___kernel_sigreturn +
	      LKL_VDSO32_SIGRETURN_INT;
	rt_sig = lkl_vdso32_text_data + image->sym___kernel_rt_sigreturn +
		 LKL_VDSO32_RT_SIGRETURN_INT;
	memcpy(gate + LKL_VDSO32_CS_IMMEDIATE, &selector, sizeof(selector));
	gate[0] = sig[0] = rt_sig[0] = 0xeb;
	gate[1] = LKL_VDSO32_FARCALL - LKL_VDSO32_RETURN;
	sig[1] = gate - (sig + 2);
	rt_sig[1] = gate - (rt_sig + 2);
	smp_store_release(&lkl_vdso32_syscall_ready, true);
}
#endif

unsigned long lkl_ext_user_vdso32_entry(struct lkl_external_task *handle,
				      unsigned int *cs32)
{
#ifdef CONFIG_COMPAT
	struct task_struct *task;
	struct mm_struct *mm;
	unsigned long base;

	if (!smp_load_acquire(&lkl_vdso32_syscall_ready))
		return 0;
	task = lkl_ext_user_task_struct_unbound(handle);
	if (!task || !READ_ONCE(task->thread.ia32_process))
		return 0;
	/* Only the task's native owner calls this, so exec cannot drop its mm. */
	mm = READ_ONCE(task->mm);
	base = mm ? (unsigned long)READ_ONCE(mm->context.vdso) : 0;
	if (base) {
		*cs32 = lkl_ldt_sel_of(LKL_LDT_ALIAS_CS32);
		return base + vdso_image_32.sym___kernel_vsyscall;
	}
#endif
	return 0;
}

static const struct vm_special_mapping lkl_vvar_mapping = {
	.name = "[vvar]",
	.fault = lkl_vvar_fault,
};

int arch_setup_additional_pages(struct linux_binprm *bprm, int uses_interp)
{
	struct mm_struct *mm = current->mm;
	struct vm_area_struct *vma;
	unsigned long base, text, total;
#ifdef CONFIG_LKL_EXT_USER_QUARTET
	unsigned long area_size;
#endif
	int error = 0;
	const struct vdso_image *image = lkl_vdso_image;
	const struct vm_special_mapping *mapping = &lkl_vdso_mapping;

#ifdef CONFIG_COMPAT
	if (current->thread.ia32_process) {
		image = &vdso_image_32;
		mapping = &lkl_vdso32_mapping;
	}
#endif

	(void)bprm;
	(void)uses_interp;
	if (!vdso_enabled || !image || !lkl_vvar_page)
		return 0;
	total = LKL_VVAR_PAGES * PAGE_SIZE + image->size;
	if (mmap_write_lock_killable(mm))
		return -EINTR;
#ifdef CONFIG_LKL_EXT_USER_QUARTET
	area_size = total + LKL_EXT_USER_PROJECT_GRANULE - 1;
	base = get_unmapped_area(NULL, 0, area_size, 0, 0);
#else
	base = get_unmapped_area(NULL, 0, total, 0, 0);
#endif
	if (IS_ERR_VALUE(base)) {
		error = base;
		goto out;
	}
#ifdef CONFIG_LKL_EXT_USER_QUARTET
	base = ALIGN(base, LKL_EXT_USER_PROJECT_GRANULE);
#endif
	text = base + LKL_VVAR_PAGES * PAGE_SIZE;
	vma = _install_special_mapping(mm, text, image->size,
		VM_READ | VM_EXEC | VM_MAYREAD | VM_MAYWRITE | VM_MAYEXEC,
		mapping);
	if (IS_ERR(vma)) {
		error = PTR_ERR(vma);
		goto out;
	}
	vma = _install_special_mapping(mm, base, LKL_VVAR_PAGES * PAGE_SIZE,
		VM_READ | VM_MAYREAD | VM_DONTDUMP, &lkl_vvar_mapping);
	if (IS_ERR(vma)) {
		error = PTR_ERR(vma);
		do_munmap(mm, text, image->size, NULL);
		goto out;
	}
	mm->context.vdso = (void __user *)text;
out:
	mmap_write_unlock(mm);
	return error;
}

#ifdef CONFIG_TIME_NS
int vdso_join_timens(struct task_struct *task, struct time_namespace *ns)
{
	struct vm_area_struct *vma;
	VMA_ITERATOR(vmi, task->mm, 0);

	(void)ns;
	mmap_read_lock(task->mm);
	for_each_vma(vmi, vma)
		if (vma_is_special_mapping(vma, &lkl_vvar_mapping))
			zap_vma_pages(vma);
	mmap_read_unlock(task->mm);
	return 0;
}
#endif
