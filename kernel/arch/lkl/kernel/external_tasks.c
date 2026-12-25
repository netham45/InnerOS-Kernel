// SPDX-License-Identifier: GPL-2.0
#include <linux/errno.h>
#include <asm/vcpu.h>
#include <linux/anon_inodes.h>
#include <linux/err.h>
#include <linux/binfmts.h>
#include <linux/completion.h>
#include <linux/cred.h>
#include <linux/file.h>
#include <linux/fs.h>
#include <linux/fs_struct.h>
#include <linux/futex.h>
#include <linux/iversion.h>
#include <linux/plist.h>
#include <linux/refcount.h>
#include <linux/fdtable.h>
#include <linux/init_task.h>
#include <linux/kernel.h>
#include <linux/list.h>
#ifdef CONFIG_LKL_SMP
#include <linux/rculist.h>
#include <linux/hashtable.h>
#endif
#include <linux/mm.h>
#include <linux/mman.h>
#include <linux/pagemap.h>
#include <linux/mmu_notifier.h>
#include <linux/sort.h>
#include <linux/syscalls.h>
#include <linux/timekeeping.h>
#include <linux/pid_namespace.h>
#include <linux/net.h>
#include <linux/major.h>
#include <linux/prctl.h>
#include <linux/termios.h>
#include <net/sock.h>
#include <linux/nsproxy.h>
#include <linux/posix-timers.h>
#include <linux/rseq.h>
#include <linux/security.h>
#include <linux/sched/mm.h>
#include <linux/sched/stat.h>
#include <linux/magic.h>
#include <uapi/linux/random.h>
#include <linux/fcntl.h>
#include "ident_gate.h"
#include <linux/seccomp.h>
#include <linux/sched/signal.h>
#include <linux/sched/task.h>
#include <linux/signal.h>
#include <linux/shm.h>
#include <uapi/linux/shm.h>
#include <linux/slab.h>
#include <linux/stat.h>
#include <linux/syscall_user_dispatch.h>
#include <linux/task_work.h>
#include <linux/time_namespace.h>
#include <vdso/datapage.h>
#include <asm/vdso/vsyscall.h>
#include <linux/uio.h>
#include <asm/vdso.h>
#include <linux/user_events.h>
#include <linux/wait.h>
#include <linux/xarray.h>
#include <uapi/linux/audit.h>
#include <uapi/linux/sched.h>
#include <uapi/linux/wait.h>
#include <asm/cpu.h>
#include <asm/vcpu.h>
#include <asm/external_tasks.h>
#include <asm/ext_user.h>
#include <asm/ext_user_cpu_held.h>
#include <asm/irq.h>
#include <linux/interrupt.h>
#include <linux/llist.h>
#include <asm/ext_user_mm.h>
#include <asm/host_ops.h>
#include <asm/task_stack.h>
#include <asm/sched.h>
#include "../../../kernel/futex/futex.h"
#include "../../../kernel/exit.h"


#define LKL_EXT_MAGIC 0x4c4b4c54U
#define LKL_EXT_SIGINFO_SIZE 128
#define LKL_EXT_WAIT_NOHANG 1

#define LKL_EXTERNAL_FILE_OPEN_EXECUTABLE 0x00000001U
#define LKL_EXTERNAL_FILE_PERMISSION_READ 0x00000001U
#define LKL_EXTERNAL_FILE_PERMISSION_WRITE 0x00000002U
#define LKL_EXTERNAL_FILE_PERMISSION_EXECUTE 0x00000004U

#define LKL_EXTERNAL_CONSOLE_TRANSFER 256

/* Keep layout in sync with tools/lkl/include/lkl_external_task.h. */
struct lkl_external_console_ops {
	long (*read)(u64 cookie, char *buffer, unsigned long length);
	long (*write)(u64 cookie, const char *buffer, unsigned long length);
};

struct lkl_external_console {
	struct lkl_external_console_ops ops;
	u64 cookie;
};

#define LKL_EXT_CLONE_TID (CLONE_PARENT_SETTID | CLONE_CHILD_SETTID | \
	CLONE_CHILD_CLEARTID)
#define LKL_EXT_CLONE_ALLOWED (CLONE_VM | CLONE_FS | CLONE_FILES | \
	CLONE_SIGHAND | CLONE_THREAD | CLONE_NEWNS | CLONE_NEWUTS | \
	CLONE_NEWIPC | CLONE_NEWUSER | CLONE_NEWPID | CLONE_NEWNET | \
	CLONE_SYSVSEM | LKL_EXT_CLONE_TID | CLONE_VFORK | CLONE_CLEAR_SIGHAND)

enum lkl_external_task_state {
	LKL_EXT_PREPARED,
	LKL_EXT_LIVE,
	LKL_EXT_EXITING,
	LKL_EXT_EXITED,
	LKL_EXT_REAPED,
	LKL_EXT_INIT,
	LKL_EXT_HALTING,
};

enum lkl_external_signal_action {
	LKL_EXT_SIGNAL_NONE,
	LKL_EXT_SIGNAL_HANDLER,
	LKL_EXT_SIGNAL_DEFAULT_IGNORE,
	LKL_EXT_SIGNAL_DEFAULT_STOP,
	LKL_EXT_SIGNAL_DEFAULT_CONTINUE,
	LKL_EXT_SIGNAL_DEFAULT_TERMINATE,
	LKL_EXT_SIGNAL_DEFAULT_CORE,
};

struct lkl_external_siginfo {
	s32 signo;
	s32 error;
	s32 code;
	u32 pid;
	u32 uid;
	s32 status;
	s32 value;
	u64 address;
};

struct lkl_external_sigaltstack {
	u64 stack_pointer;
	u32 flags;
	u32 reserved;
	u64 size;
};

struct lkl_external_signal {
	u32 size;
	s32 signo;
	s32 action;
	u32 reserved;
	u64 handler;
	u64 restorer;
	u64 flags;
	u64 action_mask;
	u64 blocked_before;
	struct lkl_external_siginfo info;
	unsigned char linux_siginfo[LKL_EXT_SIGINFO_SIZE];
};

struct lkl_external_task_identity {
	s32 pid;
	s32 tid;
	s32 parent_pid;
	s32 thread_group_id;
	s32 ns_pid;
};


enum lkl_external_task_bind_reason {
	LKL_EXTERNAL_BIND_OK,
	LKL_EXTERNAL_BIND_NULL_HANDLE,
	LKL_EXTERNAL_BIND_BAD_MAGIC,
	LKL_EXTERNAL_BIND_NULL_TASK,
	LKL_EXTERNAL_BIND_CPU,
	LKL_EXTERNAL_BIND_EXTERNAL_MODE,
	LKL_EXTERNAL_BIND_CALLER_BOUND,
	LKL_EXTERNAL_BIND_HANDLE_OWNED,
	LKL_EXTERNAL_BIND_HANDLE_STATE,
	LKL_EXTERNAL_BIND_TASK_EXITED,
	LKL_EXTERNAL_BIND_ALLOC,
};

struct lkl_external_task_bind_diagnostic {
	u32 reason;
	u32 magic;
	s32 state;
	u32 task_present;
	s32 task_exit_state;
	u32 reserved;
	u64 handle;
	u64 caller_thread;
	u64 owner_thread;
	u64 caller_bound_handle;
};


/* Keep layout in sync with tools/lkl/include/lkl_external_task.h. */
struct lkl_external_file_info {
	u64 size;
	u64 device;
	u64 inode;
	u64 content_generation;
	u32 maximum_permissions;
	u32 reserved;
};

struct lkl_external_exec_result {
	u32 uid;
	u32 euid;
	u32 gid;
	u32 egid;
	u32 secure;
	u32 reserved;
};

typedef void (*lkl_external_signal_notifier)(void *opaque);

struct lkl_external_futex_domain {
	refcount_t references;
};

struct lkl_external_futex_ops {
	int (*read_word)(u64 cookie, u64 address, u32 *value);
};

struct lkl_external_futex_timeout {
	s64 seconds;
	s64 nanoseconds;
};

struct lkl_external_tid_ops {
	int (*write_word)(u64 cookie, int child_memory, u64 address, u32 value);
};

struct lkl_external_wait_result {
	s32 wait_status;
	u32 reserved;
	struct lkl_external_siginfo info;
	s64 rusage[18];
	unsigned char linux_siginfo[LKL_EXT_SIGINFO_SIZE];
};

/* Independent of kernel_clone's stack-local internal-mm vfork completion.
 * Both endpoints own a reference, so wait/reap and cancellation cannot free
 * a completion still reachable from the other real Linux task. */
struct lkl_external_vfork {
	struct completion done;
	refcount_t references;
	struct task_struct *parent, *child;
	bool cancelled;
};

struct lkl_task_binding {
	struct task_struct *task;
	struct lkl_external_task *external;
	struct lkl_external_mapping_transaction *mapping_transaction;
	bool tid_copy;
	bool legacy;
};

struct lkl_external_task {
	u32 magic;
	enum lkl_external_task_state state;
	struct task_struct *task;
	struct task_struct *parent;
	struct lkl_task_stack *stack;	/* for the thread that will run the task, until the host takes it */
	lkl_thread_t owner;
	lkl_external_signal_notifier notifier;
	void *notifier_opaque;
	struct lkl_external_futex_domain *futex_domain;
	struct file *executable;
	u64 clone_flags;
	u64 child_tid_address;
	u64 clear_tid_address;
	bool signal_stopped;
	struct lkl_external_tid_ops tid_ops;
	u64 tid_cookie;
	bool tid_registered;
	bool wait_cancel_pending;
	bool ext_user;
	struct completion ext_user_vfork_done;
	bool ext_user_vfork_pending;
	struct task_struct *ext_user_vfork_child;	/* the deferred CLONE_VFORK child (reference held) while pending */
	struct lkl_external_vfork *vfork_parent, *vfork_child;
	bool exec_detach_pending;
	/* Patch 0330: signal-wake notifier calls (kick of the native runner). */
	u64 notify_tsc;
	u64 mn_exec_signal_tsc;
	u32 notify_count, notify_missing;
	bool syscall_active;
	s32 syscall_number;
	u64 syscall_arguments[6];
	s64 syscall_result;
	u64 robust_list;
	u64 robust_list_length;
	struct lkl_external_mapping_transaction *mapping_storage;
	struct list_head list;
#ifdef CONFIG_LKL_SMP
	struct hlist_node registry_node;
	u64 registry_generation;
	struct rcu_head rcu;	/* unlinked: freed after the registry's RCU readers */
#endif
	/* Last fused syscall / fault entry's TSC stamps, see
	 * lkl_external_task_acct_stamps(). Written under the CPU lease. */
	struct lkl_ext_acct_stamps acct_stamps;
	/* Where the current entry is (lkl_external_task_phase_set/get; lease-free plain stores/loads, one writer: the task's own host thread; core probe `ps5: ept stuck`). */
	u32 ept_phase;
	u64 ept_phase_tsc;
	/* Native user time (ns) the host noted since the last entry; charged into the task's utime at the next one.  A plain u64 with
	 * compiler atomics, NOT atomic64_t: the host adds to it from a FreeBSD thread WITHOUT the CPU lease, and LKL's atomic64_t
	 * (lib/atomic64.c, UP) is implemented with local_irq_save/restore on the single global irqs_enabled flag: such a call flips
	 * that flag under the running lease holder (check_irqs_on() BUG in __find_get_block, lost irq-flag updates). */
	u64 user_ns_pending;
	/* Identity fast path (ident_gate.h): the task's seven identity answers and the gate value they are valid for.  Written under the
	 * lease by the task's own final release; read lease-free by the task's own endpoint thread. */
	struct lkl_ident_snap ident;
	/* TSC step stamps of the last fused/plain syscall hold, see
	 * lkl_cpu_acct_steps_commit(). Written under the CPU lease. */
	u64 acct_step[LKL_CPU_ACCT_STEP_STAMPS];
	/* Always-on per-syscall stage profile (asm/sysprof.h): the stages of the last hold that are only known after the lease release, added to the call's row by this task's next hold. */
	struct lkl_sysprof_pending sysprof;
	/* Copy of acct_step of the last syscall of a task named "sclat" (docs/PS5_SYSCALL_TIMING.md), taken before the commit clears it; read once by the core's per-stage recorder. */
	u64 sclat_step[LKL_CPU_ACCT_STEP_STAMPS];
	u64 sclat_held_ns;
	bool sclat_is;
	bool sclat_saved;
	bool sclat_valid;
	/* Reused across driver handoffs; no allocation on the stop path. */
	struct lkl_task_binding ext_user_binding;
};


static struct task_struct *host0;
static struct task_struct *halt_host;
static struct lkl_tls_key *task_key;
static LIST_HEAD(external_tasks);
#ifdef CONFIG_LKL_SMP
/*
 * Protect registry membership and remote owner/notifier observations.
 * Never acquire a tasklist, siglock, pi_lock or rq lock while holding it.
 * RCU readers may take those locks; unlink waits for them without the lock.
 */
static DEFINE_SPINLOCK(external_registry_lock);
static DEFINE_HASHTABLE(external_handle_index, 8);
static u64 external_handle_generation;
/* Reap callbacks and management entries use host mutexes, not Linux waits. */
static struct lkl_mutex *external_reap_lock;
static struct task_struct *control_host;
static struct lkl_mutex *host0_lock;
static struct lkl_mutex *control_host_lock;
static lkl_thread_t control_host_owner;
/* control_host_lock by acquirer site. Its holder writes; snapshots read racily. */
static struct {
	u64 locks, contended, wait_tsc, wait_max_tsc;
	u64 hold_start_tsc, body_start_tsc;
	unsigned int hold_slot;
	struct {
		unsigned long pc;
		u64 holds, tsc, max_tsc, waits, wait_tsc, wait_max_tsc;
		u64 acquire_tsc, acquire_max_tsc, body_max_tsc;
	} site[LKL_CONTROL_ACCT_MAX_SITES];
} control_acct;
static u64 control_exit_tails;
#define external_registry_lock_irqsave(flags) spin_lock_irqsave(&external_registry_lock, flags)
#define external_registry_unlock_irqrestore(flags) spin_unlock_irqrestore(&external_registry_lock, flags)
#define external_registry_read_lock() rcu_read_lock()
#define external_registry_read_unlock() rcu_read_unlock()
#define for_each_external_handle(h) list_for_each_entry_rcu(h, &external_tasks, list)
#else
#define external_registry_lock_irqsave(flags) ((void)sizeof(flags))
#define external_registry_unlock_irqrestore(flags) ((void)sizeof(flags))
#endif
static bool external_mode;
#ifdef CONFIG_LKL_SMP
static atomic_t host_task_id = ATOMIC_INIT(0);
#else
static int host_task_id;
#endif

struct lkl_external_file_ref {
	unsigned int references;
#ifdef CONFIG_LKL_SMP
	refcount_t users;	/* xarray membership plus in-flight file operations */
#endif
	struct file *file;
	bool executable;
};

static DEFINE_XARRAY_ALLOC(external_file_refs);
static u32 external_file_next_id = 1;

#define LKL_MAPPING_MAX_ACCESSES 16
#define LKL_MAPPING_MAX_PAGES 16
#define LKL_MAPPING_READ 1U
#define LKL_MAPPING_WRITE 2U

/* Public layouts match tools/lkl/include/lkl_external_task.h. */
struct lkl_external_mapping_access {
	u64 mapping_id, offset, length;
	u32 access, reserved;
};

struct lkl_external_mapping_page {
	u64 mapping_id, page_offset, backing_offset;
	u32 permissions, reserved;
};

struct lkl_mapping {
	struct mm_struct *mm;
	struct file *file;
	unsigned long address, length, offset;
	unsigned int references;
	bool drm_pfnmap;
	bool busy;
	struct list_head aliases;
};

typedef void (*lkl_external_mapping_revoke_cb)(
	void *opaque, u64 mapping_id, u64 page_offset, u32 page_count);

struct lkl_mapping_notifier {
	struct mmu_notifier notifier;
	struct mm_struct *mm;
	struct list_head aliases;
	struct list_head list;
	bool released;
#ifdef CONFIG_LKL_SMP
	struct mmu_notifier nonblock_gate;
	u64 invalidate_seq;
	unsigned int blockable, nonblockable;
#endif
};

struct lkl_persistent_alias {
	struct lkl_mapping *map;
	struct list_head map_node;
	struct list_head mm_node;
	u64 mapping_id;
	u64 request_offset, request_length;
	unsigned long page_offset;
	u32 access, nr_pages;
	bool revoke_pending;
	struct page *pages[LKL_MAPPING_MAX_PAGES];
};

struct lkl_mapping_page {
	struct lkl_mapping *map;
	struct page *page;
	struct lkl_external_mapping_page result;
};

struct lkl_external_mapping_transaction {
	struct lkl_task_binding *owner;
	unsigned long cookie;
	struct mm_struct *mm;
	struct lkl_mapping *maps[LKL_MAPPING_MAX_ACCESSES];
	struct inode *inodes[LKL_MAPPING_MAX_ACCESSES];
	struct folio *folios[LKL_MAPPING_MAX_PAGES];
	struct page *pins[LKL_MAPPING_MAX_PAGES];
	bool pin_is_pfnmap[LKL_MAPPING_MAX_PAGES];
	struct lkl_mapping_page pages[LKL_MAPPING_MAX_PAGES];
	struct lkl_external_mapping_page fault;
	unsigned int nr_maps, nr_inodes, nr_folios, nr_pins, nr_pages;
	unsigned int locked_inodes, locked_mappings, locked_folios;
	int mmap_locked;
};

static DEFINE_XARRAY_ALLOC(external_mappings);
static u32 external_mapping_next_id = 1;
static unsigned long external_mapping_next_cookie = 1;
static LIST_HEAD(external_mapping_notifiers);
static lkl_external_mapping_revoke_cb external_mapping_revoke_handler;
static void *external_mapping_revoke_opaque;

static struct lkl_task_binding *current_binding(void)
{
	/* Native TLS belongs to the suspended caller, never to a carried task. */

	if (!task_key || !lkl_ops->tls_get)
		return NULL;
	return lkl_ops->tls_get(task_key);
}

/* Ordinary task operations cannot switch away or wait on the owner's lease. */
static int external_cpu_got(int ret)
{
	struct lkl_task_binding *binding;

	if (ret < 0)
		return ret;
	binding = current_binding();
	if (binding && binding->mapping_transaction) {
		lkl_cpu_put();
		return -EBUSY;
	}
	lkl_cpu_acct_hint(LKL_CPU_ACCT_HOLD_EXT_OTHER);
	return ret;
}

static int external_cpu_get(void)
{
	return external_cpu_got(lkl_cpu_get());
}

static int external_cpu_try_get(void)
{
	struct lkl_task_binding *binding;
	int ret = lkl_cpu_try_get();

	if (ret == 0)
		return -EAGAIN;
	if (ret < 0)
		return ret;
	binding = current_binding();
	if (binding && binding->mapping_transaction) {
		lkl_cpu_put();
		return -EBUSY;
	}
	return ret;
}
static struct task_struct *find_get_task(pid_t pid)
{
	struct task_struct *task;

	rcu_read_lock();
	task = find_task_by_pid_ns(pid, &init_pid_ns);
	if (task)
		get_task_struct(task);
	rcu_read_unlock();
	return task;
}

static int create_host_task(struct task_struct **task, bool new_process,
			    unsigned long sharing, bool kernel_task)
{
	unsigned long flags = CLONE_VM | CLONE_SIGHAND | CLONE_THREAD |
			      SIGCHLD | sharing;
	pid_t pid;

	switch_to_host_task(host0);
	if (new_process)
		flags &= ~CLONE_THREAD;
	pid = kernel_task ?
		kernel_thread(host_task_stub, NULL, "inneros-halt", flags) :
		user_mode_thread(host_task_stub, NULL, flags);
	if (pid < 0)
		return pid;
	*task = find_get_task(pid);
	if (!*task)
		return -ESRCH;
#ifdef CONFIG_LKL_SMP
	task_lock(*task);
	snprintf((*task)->comm, sizeof((*task)->comm), "host%d",
		 atomic_inc_return(&host_task_id));
	task_unlock(*task);
#else
	host_task_id++;
	snprintf((*task)->comm, sizeof((*task)->comm), "host%d", host_task_id);
#endif
	return 0;
}

static void legacy_exit(void)
{
	do_exit(0);
}

static void binding_destructor(void *arg)
{
	struct lkl_task_binding *binding = arg;
	struct thread_info *ti;

	if (!binding)
		return;
	if (lkl_cpu_get() < 0)
		return;
	if (binding->external) {
		struct lkl_external_task *handle = binding->external;
#ifdef CONFIG_LKL_SMP
		unsigned long flags;
		bool embedded = binding == &handle->ext_user_binding;

		external_registry_lock_irqsave(flags);
		if (handle->owner == lkl_ops->thread_self())
			WRITE_ONCE(handle->owner, 0);
		external_registry_unlock_irqrestore(flags);
		if (!embedded)
#else

		if (handle->owner == lkl_ops->thread_self())
			handle->owner = 0;
		if (binding != &handle->ext_user_binding)
#endif
			kfree(binding);
		lkl_cpu_put();
		return;
	}

	switch_to_host_task(binding->task);
	ti = task_thread_info(binding->task);
	put_task_struct(binding->task);
	kfree(binding);
#ifdef CONFIG_LKL_SMP
	atomic_dec(&host_task_id);
#else
	host_task_id--;
#endif
	set_ti_thread_flag(ti, TIF_EXIT_JB);
	lkl_ops->jmp_buf_set(&ti->sched_jb, legacy_exit);
}

int lkl_external_tasks_init(struct task_struct *init_host)
{
	int ret = lkl_ext_user_uaccess_selftest();

	if (ret)
		return ret;
	host0 = init_host;
	if (!lkl_ops->tls_alloc)
		return 0;
	task_key = lkl_ops->tls_alloc(binding_destructor);
#ifdef CONFIG_LKL_SMP
	if (task_key) {
		host0_lock = lkl_ops->mutex_alloc(0);
		control_host_lock = lkl_ops->mutex_alloc(LKL_MUTEX_NOUNWIND);
		external_reap_lock = lkl_ops->mutex_alloc(0);
		if (!host0_lock || !control_host_lock || !external_reap_lock) {
			if (host0_lock)
				lkl_ops->mutex_free(host0_lock);
			if (control_host_lock)
				lkl_ops->mutex_free(control_host_lock);
			if (external_reap_lock)
				lkl_ops->mutex_free(external_reap_lock);
			host0_lock = control_host_lock = external_reap_lock = NULL;
			lkl_ops->tls_free(task_key);
			task_key = NULL;
		}
	}
#endif
	return task_key ? 0 : -ENOMEM;
}

void lkl_external_tasks_cleanup(void)
{
	WARN_ON(!xa_empty(&external_file_refs));
	WARN_ON(!xa_empty(&external_mappings));
	WARN_ON(!list_empty(&external_mapping_notifiers));
#ifdef CONFIG_LKL_SMP
	if (host0_lock)
		lkl_ops->mutex_free(host0_lock);
	host0_lock = NULL;
	if (external_reap_lock)
		lkl_ops->mutex_free(external_reap_lock);
	external_reap_lock = NULL;
	if (control_host_lock)
		lkl_ops->mutex_free(control_host_lock);
	control_host_lock = NULL;
#endif
	if (lkl_ops->tls_free && task_key)
		lkl_ops->tls_free(task_key);
	task_key = NULL;
}

#ifdef CONFIG_LKL_SMP
int lkl_external_syscall_cpu_get(void)
{
	bool reserved = false;
	int ret;

	if (!current_binding() && !smp_load_acquire(&external_mode)) {
		if (!host0_lock)
			return -ENODEV;
		lkl_ops->mutex_lock(host0_lock);
		if (!READ_ONCE(external_mode))
			reserved = true;
		else
			lkl_ops->mutex_unlock(host0_lock);
	}
	ret = lkl_cpu_get();
	if (ret < 0 && reserved)
		lkl_ops->mutex_unlock(host0_lock);
	return ret;
}
#endif

struct task_struct *lkl_external_syscall_task(bool new_process, int *error)
{
	struct lkl_task_binding *binding = current_binding();
	struct task_struct *task;
	int ret;

	if (binding) {
		if (binding->mapping_transaction) {
			*error = -EBUSY;
			return NULL;
		}
		return binding->task;
	}
#ifdef CONFIG_LKL_SMP
	if (READ_ONCE(external_mode)) {
#else
	if (external_mode) {
#endif
		*error = -EPERM;
		return NULL;
	}
	if (!lkl_ops->tls_get)
		return host0;
#ifdef CONFIG_LKL_SMP
	/* lkl_external_syscall_cpu_get() reserved host0 before taking a token. */
	switch_to_host_task(host0);
#endif

	binding = kzalloc(sizeof(*binding), GFP_KERNEL);
	if (!binding) {
		*error = -ENOMEM;
#ifdef CONFIG_LKL_SMP
		goto unlock_host0;
#else
		return NULL;
#endif
	}
	ret = create_host_task(&task, new_process, CLONE_FS | CLONE_FILES, false);
	if (ret) {
		kfree(binding);
		*error = ret;
#ifdef CONFIG_LKL_SMP
		goto unlock_host0;
#else
		return NULL;
#endif
	}
	binding->task = task;
	binding->legacy = true;
	lkl_ops->tls_set(task_key, binding);
#ifdef CONFIG_LKL_SMP
	/* The next creator may bind host0 once this caller has left it. */
	switch_to_host_task(task);
	lkl_ops->mutex_unlock(host0_lock);
#endif
	return task;
#ifdef CONFIG_LKL_SMP
unlock_host0:
	lkl_sched_park(host0);
	lkl_ops->mutex_unlock(host0_lock);
	return NULL;
#endif
}


/* ---- external files and console ---- */
#include "external_files.inc"

/* ---- external mappings: aliases, create/split/clone, pin, begin/end ---- */
#include "external_mappings.inc"

/* ---- task handles, vfork, bind/unbind, fused syscall, syscall accessors ---- */
#include "external_handles.inc"

/* ---- seccomp, futex, tid/robust list, proc image, exec, clone, commit, exit, wait ---- */
#include "external_process.inc"

/* ---- stuck/census snapshots, signal queueing and delivery, mm release, halt ---- */
#include "external_signals.inc"

/* ---- comm and reap notification for the in-kernel core ---- */
#include "external_reap.inc"

/* ---- CPU-time timers of natively running tasks ---- */
#include "external_cputime.inc"

/* ---- host-wide barrier for membarrier(2) ---- */
#include "external_membarrier.inc"

/* ---- host CPU view (getcpu, sched_setaffinity) ---- */
#include "external_vcpu.inc"


