#ifndef _LKL_EXTERNAL_TASK_H
#define _LKL_EXTERNAL_TASK_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

struct lkl_external_task;
#define LKL_HAVE_EXTERNAL_THREAD_GROUPS 1

#ifndef LKL_SCHED_PROFILE_DEFINED
#define LKL_SCHED_PROFILE_DEFINED
struct lkl_sched_profile {
	uint64_t non_jump_switches;
	uint64_t jump_switches;
	uint64_t remote_jump_switches;
	uint64_t cpu_sem_waits;
	uint64_t cpu_sem_posts;
	uint64_t fairness_passes;
	uint64_t exit_reschedules;
	uint64_t idle_entries;
	uint64_t timer_reprograms;
	uint64_t timer_wakes;
	uint64_t timer_callbacks;
	uint64_t jmp_buf_sets;
	uint64_t jmp_buf_longjmps;
};
#endif
/*
 * Process-global monotonic counters. The snapshot is lock-free and may span
 * concurrent events. Returns -LKL_EOPNOTSUPP unless LKL_SWITCH_PROFILE=1 was
 * present when the host process started.
 */
int lkl_sched_profile_snapshot(struct lkl_sched_profile *profile);

/* Monotonic bytes and per-page copy chunks completed by external user
 * uaccess. Safe to snapshot at CPU-lease boundaries without acquiring the
 * LKL CPU; returns -LKL_EOPNOTSUPP for non-profile kernel builds. */
int lkl_ext_user_uaccess_profile_snapshot(uint64_t *bytes, uint64_t *pages);
/* Count raw-pointer uaccess attempts rejected under a managed Linux mm. */
uint64_t lkl_ext_user_uaccess_guard_rejections(void);

/* Native page-fault service accounting in TSC cycles (see the kernel struct). */
struct lkl_ext_user_fault_profile {
	uint64_t calls, wait_cycles, lease_cycles, mm_fault_cycles;
	uint64_t major_calls, major_cycles, file_calls, write_calls, retries;
	uint64_t project_calls, project_cycles, max_lease_cycles;
	uint64_t class_calls[8], class_blocks[8], class_cycles[8];
	uint64_t queue_cycles, bind_cycles, release_cycles, contended_calls, handoff_calls, handoff_cycles, tail_cycles, total_cycles, queue_hist[24];
};
int lkl_ext_user_fault_profile_snapshot(struct lkl_ext_user_fault_profile *out);

/* Invalidation notifier START/END path counters [event][detail] (kernel mm_pte_notifier.inc). */
struct lkl_ext_user_inval_profile {
	uint64_t count[9][8];
};
int lkl_ext_user_inval_profile_snapshot(struct lkl_ext_user_inval_profile *out);

#define LKL_EXT_USER_NATIVE_READY_PROFILE_DECLARED 1
/* Optional, memory-only native retry eligibility counters. The snapshot
 * returns -LKL_EOPNOTSUPP when the kernel shortcut is compiled out.
 */
struct lkl_ext_user_native_ready_profile {
	uint64_t hits, misses;
};
int lkl_ext_user_native_ready_snapshot(
	struct lkl_ext_user_native_ready_profile *out);

/*
 * Canonical, non-executable MAP_SHARED capabilities, not guest addresses.
 * fd is authoritative in the bound task; -1 creates shared anonymous shmem
 * (offset must be zero). Length and offsets are page aligned, nonzero length.
 * IDs own whole canonical ranges and retain mm/file lifetime after fd close
 * and unlink. retain shares an ID; clone creates independent protections over
 * the same file, including anonymous shmem. Each reference requires close.
 * protect/sync accept page-aligned subranges; Linux VM_MAY* authorization and
 * filesystem msync semantics remain authoritative. EXEC returns EOPNOTSUPP.
 * Mutation/close of a busy capability returns EBUSY rather than waiting.
 */
#define LKL_EXTERNAL_MAPPING_READ UINT32_C(1)
#define LKL_EXTERNAL_MAPPING_WRITE UINT32_C(2)
#define LKL_EXTERNAL_MAPPING_MAX_ACCESSES 16
#define LKL_EXTERNAL_MAPPING_MAX_PAGES 16
struct lkl_external_mapping_transaction;
struct lkl_external_mapping_access {
	uint64_t mapping_id;
	uint64_t offset;
	uint64_t length;
	uint32_t access;
	uint32_t reserved;
};
struct lkl_external_mapping_page {
	uint64_t mapping_id;
	uint64_t page_offset;
	uint64_t backing_offset;
	uint32_t permissions;
	uint32_t reserved;
};
int lkl_external_mapping_create(int fd, uint64_t length, uint32_t prot,
			       uint64_t offset, uint64_t *id_out);
/*
 * Register a DRM GEM mmap offset from a Linux DRM primary/render character
 * descriptor. Only major 226 and ordinary private-heap PFNs are admitted.
 * Persistent pins are unsupported; begin/end provides the live page lease.
 */
int lkl_external_drm_mapping_create(int fd, uint64_t length, uint32_t prot,
				   uint64_t offset, uint64_t *id_out);
/*
 * Attach one System V shared-memory segment in the bound Linux task and
 * return a canonical shared mapping capability over its complete rounded
 * length. prot is READ or READ|WRITE; execute attachments are unsupported.
 * The capability owns the kernel attachment and keeps it alive after
 * IPC_RMID until its last mapping reference is closed.
 */
int lkl_external_mapping_create_sysv_shm(int shmid, uint32_t prot,
					 uint64_t *id_out,
					 uint64_t *length_out);
int lkl_external_mapping_retain(uint64_t id);
int lkl_external_mapping_clone(uint64_t id, uint64_t *id_out);
/*
 * Split ownership without remapping: id keeps [0,offset); right_id owns the
 * remaining range with offsets rebased to zero. Offset must be page aligned
 * and strictly interior. Requires one reference and no active operation,
 * otherwise EBUSY. Close unmaps only each ID's owned interval, never a hole.
 */
int lkl_external_mapping_split(uint64_t id, uint64_t offset,
			      uint64_t *right_id);
int lkl_external_mapping_protect(uint64_t id, uint64_t offset,
				uint64_t length, uint32_t prot);
int lkl_external_mapping_sync(uint64_t id, uint64_t offset,
			     uint64_t length, int flags);
int lkl_external_mapping_close(uint64_t id);
/*
 * Persistent aliases are revocable capabilities over complete byte
 * intervals. pin returns the same page-aligned records as begin and keeps the
 * canonical pages pinned after it returns. Ranges span at most
 * LKL_EXTERNAL_MAPPING_MAX_PAGES and may not overlap another persistent pin
 * on the same mapping ID. The exact original offset/length pair identifies
 * the pin to unpin; ENOENT means it was already revoked.
 *
 * FOLL_LONGTERM is used where GUP permits it. Linux intentionally rejects
 * writable long-term pins of dirty-tracked file VMAs; those pages use ordinary
 * FOLL_PIN under this notifier-driven revocation protocol and are
 * conservatively dirtied with the dirty-lock GUP unpin path on every revoke.
 *
 * The callback runs synchronously from Linux kernel context, normally while
 * mmap or reverse-map locks and the LKL CPU lock are held. It must only post a
 * host-side revocation request and wait for a completion which does not need
 * any LKL call. It must never call LKL, acquire the LKL CPU lock, or wait for
 * the thread whose LKL operation caused invalidation. For page_count > 0,
 * before returning (the acknowledgement), the supervisor must stop every
 * worker that can reach the interval and make every native alias inaccessible.
 * Linux then dirties writable pages and unpins them. A later callback with
 * page_count == 0 is the matching invalidation-completion edge; the host may
 * restore only aliases that survived and can be pinned again after that edge.
 *
 * Non-blockable invalidations which intersect a pin fail with EAGAIN before a
 * callback or PTE change. Blockable invalidation may wait for the host ack.
 * truncate, hole-punch, reclaim, mprotect, sync and close revoke intersecting
 * aliases. A cloned mapping ID starts without pins; fork/exec/munmap/exit
 * handling must explicitly unpin obsolete worker aliases, while close also
 * revokes any pins still present.
 *
 * ENXIO means a page is wholly beyond current EOF and must become guest
 * SIGBUS. After truncate revocation, re-pin rechecks EOF and returns ENXIO;
 * bytes in the final partial page keep Linux shared-tail semantics. EFAULT
 * means an invalid interval or insufficient VMA permission; ENODEV means no
 * revoke handler is installed. Other failures are Linux error values.
 */
typedef void (*lkl_external_mapping_revoke_cb)(
	void *opaque, uint64_t mapping_id, uint64_t page_offset,
	uint32_t page_count);
int lkl_external_mapping_set_revoke_handler(
	lkl_external_mapping_revoke_cb callback, void *opaque);
int lkl_external_mapping_pin(
	uint64_t id, uint64_t offset, uint64_t length, uint32_t access,
	struct lkl_external_mapping_page pages[LKL_EXTERNAL_MAPPING_MAX_PAGES],
	uint32_t *page_count);
int lkl_external_mapping_unpin(
	uint64_t id, uint64_t offset, uint64_t length);

/*
 * begin accepts complete byte intervals, not merely their starting addresses.
 * Output records are unique (mapping_id,page_offset); aliases of the same
 * physical page can have multiple records, but only one pin/folio lock.
 * permissions are the requested union, not a grant for unrelated bytes.
 * backing_offset is page_to_phys minus the actual LKL physical-memory base.
 * Native backing access requires a separate host capability; no kernel or
 * canonical virtual address is exposed. At most 16 page records are admitted.
 *
 * ENXIO means an accessed page is wholly beyond EOF (guest SIGBUS); bytes
 * after EOF in the last partial page retain Linux shared-tail semantics.
 * EFAULT means invalid interval or missing read/write permission. Unsupported
 * huge/special mappings fail EOPNOTSUPP; other errors are real Linux errors.
 * On a page-admission failure page_count is zero and transaction_out is NULL;
 * pages[0] identifies the failing mapping_id, page_offset and requested access.
 * A zero mapping_id means no page-fault witness (for example invalid count).
 * Resolve the exact byte as max(interval start, failing page start); do not
 * retry individual intervals to guess a fault after layout may have changed.
 *
 * Exactly one transaction per bound external task/native owner. While leased,
 * no ordinary kernel dispatch, unbind, exit, or halt is allowed on that owner.
 * end must run on the same bound task/native thread after ALL native aliases
 * are revoked and native execution is quiescent, including fault/cancellation.
 * wrote marks every possibly written folio dirty while still locked/pinned;
 * use nonzero after partial or uncertain stores, zero only for no stores.
 * Neither function invokes supervisor callbacks while holding transaction
 * locks. The owner must remain alive and independently able to call end.
 * Cookies are opaque tokens, not dereferenceable addresses. Stale, inactive,
 * and wrong-owner end calls return EPERM; fixed owner storage is reused.
 */
int lkl_external_mapping_begin(
	const struct lkl_external_mapping_access *accesses, uint32_t count,
	struct lkl_external_mapping_page pages[LKL_EXTERNAL_MAPPING_MAX_PAGES],
	uint32_t *page_count,
	struct lkl_external_mapping_transaction **transaction_out);
int lkl_external_mapping_end(
	struct lkl_external_mapping_transaction *transaction, int wrote);

/*
 * Trusted-supervisor callbacks backing an anonymous Linux file description.
 * The callback table is copied at install time; cookie remains an opaque
 * supervisor value for the lifetime of all duplicated/cloned references.
 * Callbacks return a byte count no greater than length or a negative Linux
 * errno. They receive bounded kernel bounce buffers, never guest pointers.
 */
struct lkl_external_console_ops {
	long (*read)(uint64_t cookie, char *buffer, unsigned long length);
	long (*write)(
		uint64_t cookie,
		const char *buffer,
		unsigned long length);
};

/*
 * Install a real anon_inode:[lkl-external-console] open-file description at
 * exactly fd in the current bound task's Linux files table. flags must be
 * LKL_O_RDONLY, LKL_O_WRONLY, or LKL_O_RDWR; close-on-exec is initially clear.
 * The requested descriptor must be unused. Duplicated descriptors and cloned
 * files tables retain the same open-file description, position and callback
 * state. Seeking, ioctl and other unsupported operations fail normally.
 */
int lkl_external_console_install(
	unsigned int fd,
	const struct lkl_external_console_ops *ops,
	uint64_t cookie,
	int flags);

/*
 * Opaque supervisor-owned file references. They are not descriptors and do
 * not occupy entries in any Linux task's files table.
 */
#define LKL_EXTERNAL_FILE_OPEN_EXECUTABLE UINT32_C(0x00000001)
#define LKL_EXTERNAL_FILE_PERMISSION_READ UINT32_C(0x00000001)
#define LKL_EXTERNAL_FILE_PERMISSION_WRITE UINT32_C(0x00000002)
#define LKL_EXTERNAL_FILE_PERMISSION_EXECUTE UINT32_C(0x00000004)

struct lkl_external_file_info {
	uint64_t size;
	uint64_t device;
	uint64_t inode;
	uint64_t content_generation;
	uint32_t maximum_permissions;
	uint32_t reserved;
};

/*
 * pin takes one reference to fd's actual struct file in the calling Linux
 * task. Regular files retain the mapping metadata below; directory leases
 * report zero metadata and may be passed to lkl_external_file_chdir(). open
 * resolves a private regular-file or directory reference with the current
 * Linux filesystem and credentials; EXECUTABLE requests Linux execute-open
 * checks and denies writes (ETXTBSY) until the last lease release. Both
 * return a new nonzero opaque ID with one ownership reference.
 *
 * Retain adds ownership to the same ID. Every successful pin, open, or retain
 * must be paired with release before kernel halt. pread is positional and
 * never changes the file's shared position. References survive descriptor
 * close, unlink, files-table cloning/exit, and calls from another legitimate
 * live bound task. In external-task mode these calls require a LIVE or init
 * task bound to the calling native thread; prepared tasks remain unbindable.
 * Legacy callers use their actual syscall-selected task context.
 *
 * maximum_permissions describes private copied mappings. WRITE does not grant
 * file write access. EXECUTE reflects the retained path's mount noexec state
 * for the qualified CONFIG_SECURITY=n profile; it is not a general LSM or
 * external-VMA coherence guarantee. device/inode/content_generation identify
 * the retained regular-file version; content_generation changes after an
 * observed inode is modified. No raw kernel structure crosses this ABI.
 */
int lkl_external_file_pin(
	int fd,
	uint64_t *id_out,
	struct lkl_external_file_info *info_out);
int lkl_external_file_open(
	const char *path,
	uint32_t flags,
	uint64_t *id_out,
	struct lkl_external_file_info *info_out);
int lkl_external_file_retain(uint64_t id);
int64_t lkl_external_file_pread(
	uint64_t id,
	uint64_t offset,
	void *buffer,
	size_t count);
/*
 * Kernel-buffer I/O for a descriptor in the bound task. These calls preserve
 * O_DIRECT while avoiding user-page pinning of supervisor bounce storage.
 * read advances the shared file position; pread_fd is positional.
 */
int64_t lkl_external_file_read(int fd, void *buffer, size_t count);
int64_t lkl_external_file_pread_fd(
	int fd,
	uint64_t offset,
	void *buffer,
	size_t count);
int lkl_external_file_release(uint64_t id);
int lkl_external_file_release_halt(uint64_t id);

/*
 * Apply fchdir directory and execute/search permission checks to a live
 * directory lease, then set the current bound task's fs pwd. No descriptor is
 * created; the lease remains owned by the caller.
 */
int lkl_external_file_chdir(uint64_t id);

struct lkl_external_futex_ops {
	int (*read_word)(uint64_t cookie, uint64_t address, uint32_t *value);
};

struct lkl_external_futex_timeout {
	int64_t seconds;
	int64_t nanoseconds;
};

/*
 * Private WAIT/WAKE and WAIT_BITSET/WAKE_BITSET use real Linux futex queues,
 * timers and pending-signal interruption. Keys use the task's external-mm
 * identity (shared only for caller CLONE_VM) and its guest virtual address.
 * The read callback performs a validated four-byte native-worker copy while
 * the Linux hash bucket is locked. It must not re-enter LKL; callback/cookie
 * lifetime must cover the call. No supervisor mirror represents guest memory.
 * Timeouts are relative monotonic for WAIT, absolute monotonic or realtime
 * for WAIT_BITSET. Shared/PI/requeue operations are explicitly unsupported.
 * Interrupted waits return Linux EINTR; asynchronous native-worker control
 * and interrupted-syscall restart policy belong to the caller.
 */
int lkl_external_task_futex(
	struct lkl_external_task *task,
	uint64_t address,
	int operation,
	uint32_t value,
	const struct lkl_external_futex_timeout *timeout,
	uint32_t bitset,
	const struct lkl_external_futex_ops *ops,
	uint64_t cookie);

/*
 * Atomically replace the currently bound LIVE/init task's ITIMER_REAL with a
 * nonperiodic alarm. Zero disarms. Return unsigned-32 remaining seconds widened
 * to int64_t, or negative Linux errno. Linux alarm rounding uses nanoseconds
 * inside the kernel, including a positive remainder below one microsecond.
 * Inputs outside signed-long range on a 32-bit LKL return EOVERFLOW, not clamp.
 * Requires a binding owned by the calling native thread; no guest pointers.
 */
int64_t lkl_external_task_alarm(unsigned int seconds);

/* Linux clone flags accepted by lkl_external_task_clone(). */
#define LKL_EXTERNAL_CLONE_VM       UINT64_C(0x00000100)
#define LKL_EXTERNAL_CLONE_FS       UINT64_C(0x00000200)
#define LKL_EXTERNAL_CLONE_FILES    UINT64_C(0x00000400)
#define LKL_EXTERNAL_CLONE_SIGHAND  UINT64_C(0x00000800)
#define LKL_EXTERNAL_CLONE_VFORK    UINT64_C(0x00004000)
#define LKL_EXTERNAL_CLONE_THREAD   UINT64_C(0x00010000)
#define LKL_EXTERNAL_CLONE_NEWNS    UINT64_C(0x00020000)
#define LKL_EXTERNAL_CLONE_SYSVSEM  UINT64_C(0x00040000)
#define LKL_EXTERNAL_CLONE_NEWUTS   UINT64_C(0x04000000)
#define LKL_EXTERNAL_CLONE_NEWIPC   UINT64_C(0x08000000)
#define LKL_EXTERNAL_CLONE_NEWUSER  UINT64_C(0x10000000)
#define LKL_EXTERNAL_CLONE_NEWPID   UINT64_C(0x20000000)
#define LKL_EXTERNAL_CLONE_NEWNET   UINT64_C(0x40000000)
#define LKL_EXTERNAL_CLONE_PARENT_SETTID UINT64_C(0x00100000)
#define LKL_EXTERNAL_CLONE_CHILD_CLEARTID UINT64_C(0x00200000)
#define LKL_EXTERNAL_CLONE_CHILD_SETTID UINT64_C(0x01000000)
#define LKL_EXTERNAL_CLONE_CLEAR_SIGHAND UINT64_C(0x100000000)

#define LKL_EXTERNAL_WAIT_NOHANG 1
#define LKL_EXTERNAL_SIGINFO_SIZE 128

/* Values returned in lkl_external_signal.action. */
enum lkl_external_signal_action {
	LKL_EXTERNAL_SIGNAL_NONE = 0,
	LKL_EXTERNAL_SIGNAL_HANDLER = 1,
	LKL_EXTERNAL_SIGNAL_DEFAULT_IGNORE = 2,
	LKL_EXTERNAL_SIGNAL_DEFAULT_STOP = 3,
	LKL_EXTERNAL_SIGNAL_DEFAULT_CONTINUE = 4,
	LKL_EXTERNAL_SIGNAL_DEFAULT_TERMINATE = 5,
	LKL_EXTERNAL_SIGNAL_DEFAULT_CORE = 6,
};

/* Portable subset used when injecting a host-observed Linux signal. */
struct lkl_external_siginfo {
	int32_t signo;
	int32_t error;
	int32_t code;
	uint32_t pid;
	uint32_t uid;
	int32_t status;
	int32_t value;
	uint64_t address;
};

/* Linux x86-64 stack_t image after validated guest-memory conversion. */
struct lkl_external_sigaltstack {
	uint64_t stack_pointer;
	uint32_t flags;
	uint32_t reserved;
	uint64_t size;
};

/*
 * Selected Linux signal state. linux_siginfo is the exact zero-padded
 * 128-byte Linux x86-64 siginfo ABI image. handler and restorer are data only;
 * LKL never calls them. blocked_before is the mask saved in the native frame.
 * The authoritative alternate stack is queried separately.
 */
struct lkl_external_signal {
	uint32_t size;
	int32_t signo;
	int32_t action;
	uint32_t reserved;
	uint64_t handler;
	uint64_t restorer;
	uint64_t flags;
	uint64_t action_mask;
	uint64_t blocked_before;
	struct lkl_external_siginfo info;
	unsigned char linux_siginfo[LKL_EXTERNAL_SIGINFO_SIZE];
};

struct lkl_external_task_identity {
	int32_t pid;
	int32_t tid;
	int32_t parent_pid;
	int32_t thread_group_id;
	/* Thread-group id as seen from the task's own pid namespace (getpid()): equals pid except inside a nested pid
	 * namespace (Chrome's namespace-sandboxed zygote is pid 1 there). */
	int32_t ns_pid;
};

/*
 * The notifier runs in kernel signal-posting context, possibly under siglock.
 * It may only post nonblocking native work. It must not wait, ptrace, call an
 * LKL API, or release the task handle.
 */
typedef void (*lkl_external_signal_notifier)(void *opaque);

/* Claim Linux PID 1 and bind it to the calling native thread. */
int lkl_external_task_claim_init(struct lkl_external_task **task_out);

/* Bind/unbind named LKL wrappers to one native caller for this Linux task. */
int lkl_external_task_bind(struct lkl_external_task *task);
/*
 * Bind only when the LKL CPU lease is immediately available. Returns
 * -LKL_EAGAIN without changing task ownership when another thread owns it.
 */
int lkl_external_task_try_bind(struct lkl_external_task *task);

/*
 * Opt-in bind diagnostics. This performs the bind once and reports the exact
 * validation/state decision plus native caller/owner identities. Values are
 * observations only; callers must not infer ownership or retry from them.
 */
enum lkl_external_task_bind_reason {
	LKL_EXTERNAL_BIND_OK = 0,
	LKL_EXTERNAL_BIND_NULL_HANDLE,
	LKL_EXTERNAL_BIND_BAD_MAGIC,
	LKL_EXTERNAL_BIND_NULL_TASK,
	LKL_EXTERNAL_BIND_CPU,
	LKL_EXTERNAL_BIND_EXTERNAL_MODE,
	LKL_EXTERNAL_BIND_CALLER_BOUND,
	LKL_EXTERNAL_BIND_HANDLE_OWNED,
	LKL_EXTERNAL_BIND_HANDLE_STATE,
	LKL_EXTERNAL_BIND_TASK_EXITED,
	LKL_EXTERNAL_BIND_ALLOC
};
struct lkl_external_task_bind_diagnostic {
	uint32_t reason;
	uint32_t magic;
	int32_t state;
	uint32_t task_present;
	int32_t task_exit_state;
	uint32_t reserved;
	uint64_t handle;
	uint64_t caller_thread;
	uint64_t owner_thread;
	uint64_t caller_bound_handle;
};
int lkl_external_task_bind_diagnostic(
	struct lkl_external_task *task,
	struct lkl_external_task_bind_diagnostic *diagnostic);
int lkl_external_task_unbind(struct lkl_external_task *task);

/* Query identity without substituting a native worker PID. */
int lkl_external_task_get_identity(
	struct lkl_external_task *task,
	struct lkl_external_task_identity *identity_out);

/* Evaluate the bound task's seccomp policy exactly once at the external x86-64
 * syscall boundary.  Zero allows supervisor dispatch; one suppresses dispatch
 * and stores the filter-selected Linux result in result_out.  Negative values
 * are adapter errors. KILL/TRAP enqueue the normal Linux signals, LOG allows,
 * and TSYNC operates on the real LKL thread group. */
int lkl_external_task_seccomp(
	int32_t x86_number,
	const uint64_t x86_arguments[6],
	uint64_t instruction_pointer,
	int64_t *result_out);

/*
 * Clone from the currently bound actual Linux parent. A zero flag set creates
 * an independent process (including independent files, fs and sighand) and
 * inherits its alternate signal stack as fork does. Explicit CLONE_VM resets
 * the child's alternate stack unless CLONE_VFORK is also specified. The result
 * is prepared; commit after native worker creation succeeds, or roll it back.
 * TID pointer flags require clone_tid() before commit. CLONE_VM describes the
 * kernel-side external-mm identity; the caller must provide real native shared
 * VM coherence. CLONE_VFORK requires CLONE_VM and parks the caller externally:
 * do not resume its native worker until vfork_wait completes.
 * CLEAR_SIGHAND uses Linux's sighand copy (caught handlers reset, ignored
 * dispositions preserved). NEWNS copies the real Linux mount namespace/fs;
 * NEWNS|FS and NEWUSER|FS are EINVAL. NEWUTS, NEWIPC, NEWPID, NEWNET and
 * NEWUSER use copy_process's real nsproxy/credential semantics. TLS, pidfd and
 * parent-changing flags are unsupported.
 */
int lkl_external_task_clone(
	struct lkl_external_task *parent,
	uint64_t clone_flags,
	int exit_signal,
	const char *name,
	struct lkl_external_task **task_out);
int lkl_external_task_commit(struct lkl_external_task *task);
int lkl_external_task_rollback(struct lkl_external_task *task);

/*
 * Bound parent: sleep the actual Linux task in a killable completion wait.
 * Returns the child PID after external-mm release or fatal interruption, as
 * kernel_clone does. Always deliver pending signals before native resume.
 * Consumes the parent's endpoint; child/task references remain valid across
 * independent Linux wait/reap. Shutdown cancellation returns -ECANCELED.
 */
int lkl_external_task_vfork_wait(struct lkl_external_task *parent);
/*
 * Unbound controller, runtime shutdown only: cancel a parent's wait without
 * manufacturing a child exit or claiming native VM detachment. The parent
 * MUST NOT execute guest code again. Safe before or during vfork_wait().
 */
int lkl_external_task_vfork_cancel(struct lkl_external_task *parent);
/*
 * Bound child: acknowledge native old-image terminal retirement AFTER a
 * successful task_exec commit. Completes an external vfork exactly once.
 * Failed exec must never call this API. No-op without a vfork relationship;
 * precommit acknowledgement of a live relationship is EINVAL.
 */
int lkl_external_task_exec_detach(struct lkl_external_task *task);
/* CONFIG_LKL_HOST_FREEBSD_KERNEL: the Linux comm (TASK_COMM_LEN bytes) of the task. */
int lkl_external_task_get_comm(struct lkl_external_task *task, char comm[16]);
/* CONFIG_LKL_HOST_FREEBSD_KERNEL: credentials and sharing identities of the task (snapshot only). */
struct lkl_external_task_ids {
	uint32_t uid, euid, gid, egid;
	uint64_t mm_id;
	uint64_t files_id, fs_id;
	uint64_t root_sb_id;
};
int lkl_external_task_get_ids(struct lkl_external_task *task,
			      struct lkl_external_task_ids *ids);
/*
 * CONFIG_LKL_HOST_FREEBSD_KERNEL: bind a task whose owning host thread died (its FreeBSD thread was killed while the task was
 * at the user boundary) to the calling thread.  The caller guarantees the old owner no longer exists.
 */
int lkl_external_task_adopt_orphan(struct lkl_external_task *task);
/* Live Linux user tasks (non-kernel-thread tasks in the tasklist, zombies included until released). */
uint32_t lkl_external_count_user_tasks(void);
/*
 * CONFIG_LKL_HOST_FREEBSD_KERNEL: `notifier` is called from release_task() for every reaped task, with the LKL CPU
 * held, and may only queue the handle (no kernel calls); the handle stays valid until lkl_external_task_release().
 * NULL clears it.
 */
int lkl_external_task_set_reap_notifier(void (*notifier)(void *cookie,
							 struct lkl_external_task *task),
					void *cookie);

/*
 * Guest addresses are integers only. write_word must perform a validated
 * four-byte guest copy and returns a Linux errno. It may use canonical mapping
 * begin/end for shared memory, borrowing the callback's existing CPU ownership
 * and current task. It must not re-enter any other LKL API.
 * child_memory selects the child (1) or parent (0) native address space.
 * The callback/cookie remain valid until child exit or successful exec.
 * Linux ignores faults in clone SETTID and exit CLEARTID writes.
 * Clear-TID zero/wake occurs only when another live task shares the external
 * mm, matching Linux mm_release; a private fork has no same-mm waiter.
 * set_tid_address uses child_memory=1 for the bound task itself.
 */
struct lkl_external_tid_ops {
	int (*write_word)(uint64_t cookie, int child_memory,
			  uint64_t address, uint32_t value);
};
int lkl_external_task_clone_tid(
	struct lkl_external_task *child,
	uint64_t parent_tid_address,
	uint64_t child_tid_address,
	const struct lkl_external_tid_ops *ops,
	uint64_t cookie);
/* Bound live task; returns its Linux TID, never dereferences address. */
int lkl_external_task_set_tid_address(
	struct lkl_external_task *task,
	uint64_t address,
	const struct lkl_external_tid_ops *ops,
	uint64_t cookie);

/*
 * Per-thread robust-futex list metadata. set accepts exactly the Linux x86-64
 * robust_list_head size and stores the guest address without dereferencing it.
 * get supports the bound thread (pid zero) or another live thread in the same
 * Linux thread group; other tasks fail EPERM and absent TIDs fail ESRCH.
 */
int lkl_external_task_set_robust_list(
	struct lkl_external_task *task,
	uint64_t head,
	uint64_t length);
int lkl_external_task_get_robust_list(
	struct lkl_external_task *task,
	int pid,
	uint64_t *head,
	uint64_t *length);
/*
 * Bound live task, while its stopped native memory is accessible. Performs
 * clear-TID zero/wake exactly once and retires robust-list metadata before the
 * native worker exits. exit_commit remains mandatory for Linux do_exit.
 */
int lkl_external_task_exit_prepare(struct lkl_external_task *task);
/*
 * Bound live task. Installs SIGNAL_GROUP_EXIT and wakes every sibling through
 * zap_other_threads. The supervisor drives notified workers to exit_commit.
 */
int lkl_external_task_exit_group(
	struct lkl_external_task *task,
	int wait_status);

struct lkl_external_exec_result {
	uint32_t uid;
	uint32_t euid;
	uint32_t gid;
	uint32_t egid;
	uint32_t secure;
	uint32_t reserved;
};

/*
 * Commit an already-prepared/stopped native image to the same Linux PID.
 * executable_id must be a private EXECUTABLE-open lease. The lease remains
 * caller-owned; the task retains its own executable reference. Preparation
 * failures leave the old task image state unchanged. Qualified for
 * CONFIG_SECURITY=n, a single-thread group, private sighand, no ptrace and
 * no pending PID-namespace transition.
 * Applies real set-ID, no_new_privs, nosuid and file-capability credential
 * rules, files-table unsharing/CLOEXEC, caught-signal and alternate-stack
 * reset, timer/robust/rseq cleanup, and a fresh external-mm identity. On
 * success, exec_result reports the committed Linux IDs and AT_SECURE value
 * needed to finalize the stopped native image. No Linux ELF code executes
 * inside the supervisor.
 */
int lkl_external_task_exec(
	struct lkl_external_task *task,
	uint64_t executable_id,
	const char *name,
	struct lkl_external_exec_result *exec_result);
/*
 * Commit a raw Linux wait status while the stopped native worker's memory
 * remains available to the clear-TID callback, before native destruction.
 * A driver bound to this task may call directly: its binding is consumed.
 * An independent caller may commit an unbound task. PID 1 uses prepare_halt
 * instead; do_exit of Linux's init task would panic.
 */
int lkl_external_task_exit_commit(
	struct lkl_external_task *task,
	int wait_status);

/* Fatal group exit is committed in the bound target's Linux context through
 * the kernel's do_group_exit path. The binding is consumed as for exit_commit,
 * and the parent observes wait_status even if the leader exited earlier.
 * This API requires the target to be bound to the calling native thread.
 */
int lkl_external_task_group_exit_commit(
	struct lkl_external_task *task,
	int wait_status);

/* Wait/reap through the actual Linux parent; returns PID, 0, or -errno. */
int lkl_external_task_wait(
	struct lkl_external_task *parent,
	struct lkl_external_task *child,
	int options,
	int *wait_status_out);

/*
 * Actual Linux wait selection, always nonblocking for the supervisor.
 * Return the selected Linux PID, 0 (eligible children, no event), or a
 * negative Linux errno including ECHILD. The caller parks/retries a blocking
 * guest wait. wait4 accepts its normal pid/options; waitid accepts Linux
 * P_ALL/P_PID/P_PGID/P_PIDFD and its normal options including WNOWAIT.
 * info is the kernel child event (SIGCHLD/CLD_*); wait_status is the Linux
 * wait4 encoding. rusage is the 18 signed 64-bit words of Linux x86-64
 * struct rusage, sourced from the selected LKL child, not native usage.
 * The result is zeroed when no event is available.
 * linux_siginfo is a normalized 128-byte image of the waitid-defined fields.
 * Linux waitid writes only signo/errno/code/pid/uid/status, NOT si_utime or
 * si_stime (those belong to SIGCHLD delivery). Other bytes are zero padding,
 * not accounting values; callers requiring unchanged guest padding must copy
 * only those six fields. Real wait accounting is returned in rusage.
 */
struct lkl_external_wait_result {
	int32_t wait_status;
	uint32_t reserved;
	struct lkl_external_siginfo info;
	int64_t rusage[18];
	unsigned char linux_siginfo[LKL_EXTERNAL_SIGINFO_SIZE];
};
int lkl_external_task_wait4(
	struct lkl_external_task *parent,
	int pid, int options,
	struct lkl_external_wait_result *result);
int lkl_external_task_waitid(
	struct lkl_external_task *parent,
	int which, int id, int options,
	struct lkl_external_wait_result *result);

/* Cancel an active external-user wait4/waitid host dispatch during terminal
 * teardown.  The Linux wait unwinds normally and removes its wait-queue entry,
 * but the dispatch completes to the host with -ECANCELED instead of publishing
 * a guest register result.  A successful caller must stop its task-bound
 * driver and retire the already-stopped native endpoint; it must never resume
 * that endpoint.  Returns -EAGAIN if no external syscall dispatch is active.
 * This is not a guest signal, wait result, or general syscall-cancellation API.
 */
int lkl_external_task_cancel_wait(
	struct lkl_external_task *task);

/* Release only after actual reap (or automatic thread release). */
int lkl_external_task_release(struct lkl_external_task *task);

int lkl_external_task_set_signal_notifier(
	struct lkl_external_task *task,
	lkl_external_signal_notifier notifier,
	void *opaque);
int lkl_external_task_queue_signal(
	struct lkl_external_task *task,
	const struct lkl_external_siginfo *info);
/*
 * Force a synchronous CPU fault through Linux force-signal semantics.
 * Only SIGILL, SIGTRAP, SIGBUS, SIGFPE and SIGSEGV with a positive Linux
 * si_code are accepted. Ordinary asynchronous signals use queue_signal().
 */
int lkl_external_task_force_fault(
	struct lkl_external_task *task,
	int signal_number,
	int signal_code,
	uint64_t fault_address);
/*
 * Query or update the authoritative Linux alternate stack using the stopped
 * worker's guest stack pointer for SS_ONSTACK and EPERM semantics. Either
 * stack argument may be NULL, as with sigaltstack(2).
 */
int lkl_external_task_sigaltstack(
	struct lkl_external_task *task,
	const struct lkl_external_sigaltstack *new_stack,
	uint64_t current_stack_pointer,
	struct lkl_external_sigaltstack *old_stack);
/*
 * Commit successful native frame installation. This performs Linux's
 * SS_AUTODISARM transition; call only after the worker frame is complete.
 */
int lkl_external_task_signal_enter(struct lkl_external_task *task);
int lkl_external_task_select_signal(
	struct lkl_external_task *task,
	struct lkl_external_signal *signal_out);
/*
 * Complete rt_sigreturn with the mutable Linux ucontext mask and alternate
 * stack. SIGKILL and SIGSTOP are cleared. Alternate-stack restoration uses
 * the kernel restore_altstack semantics: validation failures other than
 * guest-copy faults are ignored; the caller has already validated and copied
 * the image. current_stack_pointer is the handler's pre-return guest SP.
 */
int lkl_external_task_signal_complete(
	struct lkl_external_task *task,
	uint64_t restored_mask,
	const struct lkl_external_sigaltstack *restored_stack,
	uint64_t current_stack_pointer);

/*
 * Retire a bound PID 1 user mm after all external workloads and exported
 * file/mapping references have stopped.  This must precede destruction of
 * its native vmspace projection and root filesystem unmount.  It is
 * idempotent when PID 1 has no mm.
 */
int lkl_external_task_release_mm(struct lkl_external_task *init_task);
/* Validate that PID 1 is the sole remaining handle, release its user mm
 * idempotently, and transition it to the final lkl_sys_halt() state. */
int lkl_external_task_prepare_halt(struct lkl_external_task *init_task);

#ifdef __cplusplus
}
#endif

#endif
