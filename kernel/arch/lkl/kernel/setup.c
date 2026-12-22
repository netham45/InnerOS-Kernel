#include <linux/binfmts.h>
#include <linux/init.h>
#include <linux/init_task.h>
#include <linux/personality.h>
#include <linux/random.h>
#include <linux/reboot.h>
#include <linux/string.h>
#include <linux/fs.h>
#include <linux/start_kernel.h>
#include <linux/syscalls.h>
#include <linux/tick.h>
#include <asm/host_ops.h>
#include <asm/irq.h>
#include <asm/unistd.h>
#include <asm/setup.h>
#include <asm/syscalls.h>
#include <asm/cpu.h>
#include <linux/screen_info.h>
#include <linux/initrd.h>
#ifdef CONFIG_LKL_SMP
#include <asm/smp.h>
#endif

#ifdef CONFIG_BLK_DEV_INITRD
static bool lkl_boot_initrd_present;
/*
 * Unlike a machine bootloader, LKL receives its external initramfs from its
 * host before start_kernel().  This buffer is host-owned, not memblock RAM:
 * initramfs.c may read it but must not free it as Linux physical pages.
 */
int lkl_set_initrd(const void *data, unsigned long size)
{
	if (!data && !size) {
		lkl_boot_initrd_present = false;
		initrd_start = initrd_end = 0;
		return 0;
	}
	if ((!data && size) || (data && !size) || initrd_start || initrd_end)
		return -EINVAL;
	initrd_start = (unsigned long)data;
	initrd_end = initrd_start + size;
	if (initrd_end < initrd_start) {
		initrd_start = initrd_end = 0;
		return -EINVAL;
	}
	lkl_boot_initrd_present = true;
	return 0;
}

void free_initrd_mem(unsigned long start, unsigned long end)
{
	/* The host releases its own buffer only after initramfs extraction. */
	(void)start;
	(void)end;
}
#endif

struct lkl_host_operations *lkl_ops;
static char cmd_line[COMMAND_LINE_SIZE];

/* BOOT mounts the disk after start_kernel. Publish the selected BLS bootlink
 * before PID 1 runs so /proc/cmdline reports the deployment actually mounted. */
static char lkl_selected_cmdline[COMMAND_LINE_SIZE];

int lkl_select_ostree_boot(const char *bootlink)
{
	const char *old = saved_command_line;
	const char *arg, *end;
	size_t prefix, suffix, selected;

	if (!old || !bootlink || bootlink[0] != '/')
		return -EINVAL;
	arg = old;
	for (;;) {
		while (*arg == ' ') arg++;
		if (!*arg) return -EINVAL;
		if (!strncmp(arg, "ostree=", 7)) break;
		while (*arg && *arg != ' ') arg++;
	}
	end = strchrnul(arg, ' ');
	prefix = arg - old;
	suffix = strlen(end);
	selected = strlen(bootlink);
	if (prefix + 7 + selected + suffix >= sizeof(lkl_selected_cmdline))
		return -E2BIG;
	memcpy(lkl_selected_cmdline, old, prefix);
	memcpy(lkl_selected_cmdline + prefix, "ostree=", 7);
	memcpy(lkl_selected_cmdline + prefix + 7, bootlink, selected);
	memcpy(lkl_selected_cmdline + prefix + 7 + selected, end, suffix + 1);
	saved_command_line = lkl_selected_cmdline;
	saved_command_line_len = prefix + 7 + selected + suffix;
	return 0;
}

static void *init_sem;
static int init_ret;
static int is_running;
#ifdef CONFIG_LKL_SMP
static lkl_thread_t boot_caller_tid;
static struct thread_info *boot_caller_ti;
static bool boot_shutdown;
#endif
void (*pm_power_off)(void) = NULL;
static unsigned long mem_size = 64 * 1024 * 1024;

struct screen_info screen_info;

#ifdef CONFIG_STRICT_DEVMEM
/*
 * LKL has no host physical-address space that Linux userspace may access.
 * In particular, legacy x86 firmware ranges such as 0xf0000 are not offsets
 * into LKL's private RAM backing and cannot be projected into a host task.
 */
int devmem_is_allowed(unsigned long pfn)
{
	(void)pfn;
	return 0;
}
#endif

static long lkl_panic_blink(int state)
{
	lkl_ops->panic();
	return 0;
}

static int __init setup_mem_size(char *str)
{
	mem_size = memparse(str, NULL);
	return 0;
}
early_param("mem", setup_mem_size);

/*
 * Seed the crng from the host (host op random_bytes).  add_bootloader_randomness() mixes the bytes and, with the default random.trust_bootloader, credits
 * them, so "crng init done" happens here, before any userspace runs.  Without this the first getrandom() caller before the crng is ready spins in
 * random.c's try_to_generate_entropy() (rdtsc jitter + schedule()), which on this single-CPU kernel never releases the CPU lease for ~2.4 s.
 */
static void __init lkl_seed_random(void)
{
	u8 seed[64];

	if (!lkl_ops->random_bytes || lkl_ops->random_bytes(seed, sizeof(seed)))
		return;
	add_bootloader_randomness(seed, sizeof(seed));
	memzero_explicit(seed, sizeof(seed));
}

void __init setup_arch(char **cl)
{
	*cl = cmd_line;
	panic_blink = lkl_panic_blink;
	parse_early_param();
#ifdef CONFIG_LKL_SMP
	lkl_cpu_finalize_count();
#endif
	bootmem_init(mem_size);
#ifdef CONFIG_LKL_SMP
	lkl_cpu_acct_alloc_logs();
#endif
	lkl_seed_random();
}

static void __init lkl_kernel_start(void *arg)
{
#ifdef CONFIG_LKL_SMP
	init_ret = lkl_cpu_boot_get(0);
	if (init_ret) {
		lkl_ops->sem_free(current_thread_info()->sched_sem);
		lkl_ops->sem_up(init_sem);
		lkl_ops->thread_exit();
		unreachable();
	}
#else
	lkl_cpu_get();
#endif
	/* The boot hold runs the kernel's own init, not an external task. */
	lkl_cpu_acct_hint(LKL_CPU_ACCT_HOLD_KTHREAD);
	start_kernel();
}

static void __init lkl_run_kernel(void *arg)
{
	init_ret = threads_init(lkl_kernel_start, arg);
	if (init_ret)
		lkl_ops->sem_up(init_sem);
}



static char *cmd_line_ptr __initdata = boot_command_line;
static int cmd_line_len __initdata = COMMAND_LINE_SIZE;

static __init void cmd_line_append_va(const char *fmt, va_list ap)
{
	int ret;

	ret = vsnprintf(cmd_line_ptr, cmd_line_len, fmt, ap);

	if (ret > 0) {
		cmd_line_ptr += ret;
		cmd_line_len -= ret;
	}
}

static inline __init void cmd_line_append(const char *fmt, ...)
{
	va_list ap;

	va_start(ap, fmt);
	cmd_line_append_va(fmt, ap);
	va_end(ap);
}

#ifdef CONFIG_LKL_SMP
/* All token holders have stopped before we touch their host stacks. */
static void lkl_smp_teardown(void)
{
	unsigned int cpu;

	lkl_cpu_wait_shutdown();
	/*
	 * No token holder can program a timer now. Drain host callbacks before
	 * retiring idle hosts; a previously queued expiry is ignored by
	 * lkl_clockevent_run() while the shutdown gate is closed.
	 */
	for (cpu = 0; cpu < lkl_ncpus(); cpu++)
		lkl_clockevent_free_cpu(cpu);
	syscalls_cleanup();
	threads_cleanup();
	free_mem();
}
#endif

int __init lkl_start_kernel(const char *fmt, ...)
{
	int ret;
	lkl_thread_t boot_tid;
	va_list ap;

#ifdef CONFIG_LKL_SMP
	if (!lkl_smp_ops.version)
		return -EOPNOTSUPP;
#endif
	cmd_line_append("%s ", CONFIG_BUILTIN_CMDLINE);

	va_start(ap, fmt);
	cmd_line_append_va(fmt, ap);
	va_end(ap);

	if (lkl_ops->virtio_devices)
		cmd_line_append("%s", lkl_ops->virtio_devices);

	memcpy(cmd_line, boot_command_line, COMMAND_LINE_SIZE);

	init_ret = 0;
	init_sem = lkl_ops->sem_alloc(0);
	if (!init_sem)
		return -ENOMEM;

#ifdef CONFIG_LKL_SMP
	ret = lkl_clockevent_alloc_cpu(0);
	if (ret)
		goto out_free_init_sem;
#endif
	ret = lkl_cpu_init();
	if (ret) {
#ifdef CONFIG_LKL_SMP
		lkl_clockevent_free_cpu(0);
#endif
		goto out_free_init_sem;
	}


#ifdef CONFIG_LKL_SMP
	boot_caller_tid = lkl_ops->thread_self();
#endif
	boot_tid = lkl_ops->thread_create(lkl_run_kernel, NULL);
	if (!boot_tid) {
		ret = -ENOMEM;
#ifdef CONFIG_LKL_SMP
		lkl_cpu_abort_init();
		lkl_clockevent_free_cpu(0);
#endif
		goto out_free_init_sem;
	}

	lkl_ops->sem_down(init_sem);
	if (init_ret) {
		ret = init_ret;
#ifdef CONFIG_LKL_SMP
		if (boot_shutdown) {
			lkl_thread_set_current(boot_caller_ti);
			lkl_cpu_put();
			lkl_smp_teardown();
		} else {
			lkl_ops->thread_join(boot_tid);
			lkl_cpu_abort_init();
			lkl_clockevent_free_cpu(0);
		}
#endif
		goto out_join_boot;
	}
#ifdef CONFIG_LKL_SMP
	lkl_thread_set_current(boot_caller_ti);
#else
	current_thread_info()->tid = lkl_ops->thread_self();
	lkl_cpu_change_owner(current_thread_info()->tid);
#endif

	lkl_cpu_put();

	is_running = 1;

#ifdef CONFIG_LKL_SMP
	ret = lkl_smp_boot_status();
#else
	ret = 0;
#endif
out_join_boot:
	lkl_ops->sem_free(init_sem);

	return ret;

out_free_init_sem:
	lkl_ops->sem_free(init_sem);


	return ret;
}

int lkl_is_running(void)
{
	return is_running;
}

/*
 * The host virtual ranges the kernel will occupy for a boot with mem_bytes of RAM, computed with the kernel's own macros and callable
 * before lkl_start_kernel: out[0..1] = RAM [start, end), out[2..3] = vmalloc window [start, end). Pure arithmetic: the runtime
 * proves these disjoint from its own ranges and refuses startup on overlap.
 */
int lkl_va_layout_plan(unsigned long mem_bytes, unsigned long *out)
{
	unsigned long ram_start = CONFIG_LKL_MEMORY_START;
	unsigned long ram_end, vmalloc_start;

	if (!out || !mem_bytes || mem_bytes > ULONG_MAX - ram_start - VMALLOC_OFFSET)
		return -EINVAL;
	mem_bytes = PAGE_ALIGN(mem_bytes);
	ram_end = ram_start + mem_bytes;
	vmalloc_start = (ram_end + VMALLOC_OFFSET) & ~(VMALLOC_OFFSET - 1);
	if (vmalloc_start > ULONG_MAX - LKL_VMALLOC_WINDOW)
		return -EINVAL;
	out[0] = ram_start;
	out[1] = ram_end;
	out[2] = vmalloc_start;
	out[3] = vmalloc_start + LKL_VMALLOC_WINDOW;
	return 0;
}

void machine_halt(void)
{
	lkl_cpu_shutdown();
}

void machine_power_off(void)
{
	machine_halt();
}

void machine_restart(char *unused)
{
	machine_halt();
}

long lkl_sys_halt(void)
{
	long err;
	long params[6] = {LINUX_REBOOT_MAGIC1,
		LINUX_REBOOT_MAGIC2, LINUX_REBOOT_CMD_RESTART, };

	err = lkl_syscall(__NR_reboot, params);
	if (err < 0)
		return err;

	is_running = false;

#ifdef CONFIG_LKL_SMP
	lkl_smp_teardown();
#else
	lkl_cpu_wait_shutdown();

	syscalls_cleanup();
	threads_cleanup();
	/* Shutdown the clockevents source. */
	tick_suspend_local();
	free_mem();
#endif

	return 0;
}

static int lkl_run_init(struct linux_binprm *bprm);

static struct linux_binfmt lkl_run_init_binfmt = {
	.module		= THIS_MODULE,
	.load_binary	= lkl_run_init,
};

static int lkl_run_init(struct linux_binprm *bprm)
{
	int ret;

	/*
	 * Intercept only the kernel's own /init exec during start_kernel.
	 * An external installer initramfs may already contain a real /init
	 * (a shell script), which must run normally after BOOT returns.  Put
	 * this handler ahead of binfmt_script for the one bootstrap exec.
	 */
	if (is_running || strcmp("/init", bprm->filename) != 0)
		return -ENOEXEC;

	ret = begin_new_exec(bprm);
	if (ret)
		return ret;
	set_personality(PER_LINUX);
	setup_new_exec(bprm);

	set_binfmt(&lkl_run_init_binfmt);

	init_pid_ns.child_reaper = 0;

#ifdef CONFIG_LKL_SMP
	ret = syscalls_init();
	if (ret) {
		/*
		 * No CPU0 carrier can return this token. Close admission
		 * now; give the host caller the boot task's token so it can
		 * retire the hold and join every actual kernel runner.
		 */
		lkl_cpu_shutdown();
		boot_shutdown = true;
		init_ret = ret;
		/* The rendezvous below transfers the token even on this failure. */
	}
	/* The outgoing holder transfers the boot task before waking its new carrier. */
	boot_caller_ti = current_thread_info();
	WRITE_ONCE(boot_caller_ti->tid, boot_caller_tid);
	lkl_cpu_change_owner(boot_caller_tid);
#else
	syscalls_init();
#endif



	lkl_ops->sem_up(init_sem);
	lkl_ops->thread_exit();

	return 0;
}


/* skip mounting the "real" rootfs. ramfs is good enough. */
static int __init fs_setup(void)
{
	int fd;

	// Pad '/init' to make sure it's 8 bytes, otherwise KASan would
	// emit an error. The kernel's strncpy implementation attempts to read
	// 8 bytes at once and, thus, triggers KASan violation for the 6-byte
	// string.
	fd = sys_open("/init\0\0", O_CREAT, 0700);
	WARN_ON(fd < 0);
	sys_close(fd);

#ifdef CONFIG_BLK_DEV_INITRD
	if (lkl_boot_initrd_present)
		insert_binfmt(&lkl_run_init_binfmt);
	else
#endif
		register_binfmt(&lkl_run_init_binfmt);

	return 0;
}
late_initcall(fs_setup);
