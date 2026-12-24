#ifndef _ASM_UAPI_LKL_HOST_OPS_H
#define _ASM_UAPI_LKL_HOST_OPS_H

/* Defined in {posix,nt}-host.c */
struct lkl_mutex;
struct lkl_sem;
struct lkl_tls_key;
typedef unsigned long lkl_thread_t;
struct lkl_cpu_lease_state {
	lkl_thread_t owner;
	unsigned int count;
	unsigned int sleepers;
	unsigned int handoffs;
	int owner_pid;
	char owner_comm[16];
	unsigned long owner_work_func;
};

#define LKL_CPU_FATAL_STATE_VERSION	1U
#define LKL_CPU_FATAL_VALID_THREAD_INFO	(1U << 0)
#define LKL_CPU_FATAL_VALID_TASK		(1U << 1)
#define LKL_CPU_FATAL_VALID_EXTERNAL	(1U << 2)
#define LKL_CPU_FATAL_VALID_SYSCALL	(1U << 3)
#define LKL_CPU_FATAL_VALID_REGS		(1U << 4)
#define LKL_CPU_FATAL_VALID_LEASE_MATCH	(1U << 5)

#define LKL_CPU_FATAL_BINDING_MISSING	0U
#define LKL_CPU_FATAL_BINDING_INVALID	1U
#define LKL_CPU_FATAL_BINDING_VALID	2U

/*
 * Lockless diagnostic state captured after a CPU runner dies. Addresses are
 * diagnostic values only; callers must not dereference them.
 */
struct lkl_cpu_fatal_state {
	struct lkl_cpu_lease_state lease;
	unsigned int version;
	unsigned int valid;
	unsigned long long thread_info;
	unsigned long long task;
	unsigned long long reserved_context;
	unsigned long long ti_flags;
	unsigned long long ti_tid;
	int ti_preempt_count;
	int pid;
	int tgid;
	unsigned int task_state;
	int exit_state;
	unsigned int external_active;
	unsigned int external_binding;
	unsigned int reserved;
	unsigned long long external_task;
	unsigned int external_syscall_active;
	int syscall_number;
	unsigned long long syscall_arguments[6];
	unsigned long long regs_ip;
	unsigned long long regs_sp;
	unsigned long long regs_ax;
	unsigned long long regs_orig_ax;
	char comm[16];
};

/* Profile-only, bounded by the number of distinct command names. */
#define LKL_CPU_LEASE_PROFILE_SLOTS 64
struct lkl_cpu_lease_comm_stat {
	char comm[16];
	unsigned long long acquisitions, wait_ns, hold_ns;
};
struct lkl_cpu_lease_profile {
	struct lkl_cpu_lease_comm_stat slots[LKL_CPU_LEASE_PROFILE_SLOTS];
};

struct lkl_jmp_buf {
	unsigned long buf[128];
};
struct lkl_pci_dev;

enum lkl_pci_irq_type {
	LKL_PCI_IRQ_MSI = 1,
	LKL_PCI_IRQ_MSIX = 2,
};

/**
 * lkl_dev_pci_ops - PCI host operations
 *
 * These operations would be a wrapper of userspace PCI drvier and
 * must be provided by a host library or by the application.
 *
 * @add - add a new PCI device; returns a handler or NULL if fails
 * @remove - release resources
 * @init_irq - allocate resources for interrupts
 * @msi_init - allocate resources for MSI/MSI-X interrupts. @irqs contains
 *             one LKL IRQ per hardware vector, with non-positive entries left
 *             unassigned.
 * @msi_teardown - release MSI/MSI-X interrupt resources
 * @read - read the PCI Configuration Space
 * @write - write the PCI Configuration Space
 * @resource_alloc - map BARx and return the mapped address. x is resource_index
 *
 * @map_page - return the DMA address of pages; vaddr might not be page-aligned
 * @unmap_page - cleanup DMA region if needed
 *
 */
struct lkl_dev_pci_ops {
	struct lkl_pci_dev *(*add)(const char *name, void *kernel_ram,
				   unsigned long ram_size);
	void (*remove)(struct lkl_pci_dev *dev);
	int (*irq_init)(struct lkl_pci_dev *dev, int irq);
	int (*msi_init)(struct lkl_pci_dev *dev, int type, int nvec,
			int *irqs);
	void (*msi_teardown)(struct lkl_pci_dev *dev, int type);
	int (*read)(struct lkl_pci_dev *dev, int where, int size, void *val);
	int (*write)(struct lkl_pci_dev *dev, int where, int size, void *val);
	void *(*resource_alloc)(struct lkl_pci_dev *dev,
				unsigned long resource_size,
				int resource_index);
	unsigned long long (*map_page)(struct lkl_pci_dev *dev, void *vaddr,
				       unsigned long size);
	void (*unmap_page)(struct lkl_pci_dev *dev,
			   unsigned long long dma_handle, unsigned long size);
};

enum lkl_prot {
	LKL_PROT_NONE = 0,
	LKL_PROT_READ = 1,
	LKL_PROT_WRITE = 2,
	LKL_PROT_EXEC = 4,
};

enum lkl_sched_profile_reason {
	LKL_SCHED_PROFILE_NON_JUMP_SWITCH,
	LKL_SCHED_PROFILE_JUMP_SWITCH,
	LKL_SCHED_PROFILE_REMOTE_JUMP_SWITCH,
	LKL_SCHED_PROFILE_CPU_SEM_WAIT,
	LKL_SCHED_PROFILE_CPU_SEM_POST,
	LKL_SCHED_PROFILE_FAIRNESS_PASS,
	LKL_SCHED_PROFILE_EXIT_RESCHEDULE,
	LKL_SCHED_PROFILE_IDLE_ENTRY,
	LKL_SCHED_PROFILE_TIMER_REPROGRAM,
	LKL_SCHED_PROFILE_TIMER_WAKE,
	LKL_SCHED_PROFILE_TIMER_CALLBACK,
	LKL_SCHED_PROFILE_JMP_BUF_SET,
	LKL_SCHED_PROFILE_JMP_BUF_LONGJMP,
};

#ifndef LKL_SCHED_PROFILE_DEFINED
#define LKL_SCHED_PROFILE_DEFINED
struct lkl_sched_profile {
	unsigned long long non_jump_switches;
	unsigned long long jump_switches;
	unsigned long long remote_jump_switches;
	unsigned long long cpu_sem_waits;
	unsigned long long cpu_sem_posts;
	unsigned long long fairness_passes;
	unsigned long long exit_reschedules;
	unsigned long long idle_entries;
	unsigned long long timer_reprograms;
	unsigned long long timer_wakes;
	unsigned long long timer_callbacks;
	unsigned long long jmp_buf_sets;
	unsigned long long jmp_buf_longjmps;
};
#endif

enum lkl_host_socket_operation {
	LKL_HOST_SOCKET_REGISTER_IRQ = 1,
	LKL_HOST_SOCKET_CREATE,
	LKL_HOST_SOCKET_CLOSE,
	LKL_HOST_SOCKET_BIND,
	LKL_HOST_SOCKET_CONNECT,
	LKL_HOST_SOCKET_LISTEN,
	LKL_HOST_SOCKET_ACCEPT,
	LKL_HOST_SOCKET_GETSOCKNAME,
	LKL_HOST_SOCKET_GETPEERNAME,
	LKL_HOST_SOCKET_SENDMSG,
	LKL_HOST_SOCKET_RECVMSG,
	LKL_HOST_SOCKET_SHUTDOWN,
	LKL_HOST_SOCKET_SETSOCKOPT,
	LKL_HOST_SOCKET_GETSOCKOPT,
	LKL_HOST_SOCKET_GET_ERROR,
	LKL_HOST_SOCKET_POLL,
	LKL_HOST_SOCKET_IOCTL,
};

enum lkl_host_socket_event {
	LKL_HOST_SOCKET_READABLE = 0x001,
	LKL_HOST_SOCKET_WRITABLE = 0x004,
	LKL_HOST_SOCKET_ERROR = 0x008,
	LKL_HOST_SOCKET_HANGUP = 0x010,
};

/*
 * Two results of host_socket() that are not errnos (they lie below -MAX_ERRNO):
 *   BUSY    another call holds the part of the socket this one needs (same direction, or a close / connect / accept): nothing was done, call again.
 *           The core never makes a caller wait behind a busy socket, so a caller that holds a guest CPU never sleeps in the host for one.
 *   NOBUFS  a send found no host memory for its buffers and did not sleep for it: nothing was sent.  No writable event follows; retry on a timer.
 */
#define LKL_HOST_SOCKET_BUSY		(-0x10000)
#define LKL_HOST_SOCKET_NOBUFS		(-0x10001)

#define LKL_HOST_SOCKET_SLOTS		4096
#define LKL_HOST_SOCKET_READY_WORDS	(LKL_HOST_SOCKET_SLOTS / 64)
#define LKL_HOST_SOCKET_READY_UNKNOWN	0x80000000U
/* request.post_mask: set by SENDMSG/RECVMSG when the host read this direction's state after the call. Absent (0) means no information. */
#define LKL_HOST_SOCKET_POST_VALID	0x40000000U

/*
 * REGISTER_IRQ passes this guest-owned map in request.buffer. Native upcalls
 * advance a direction's generation before setting the one-based handle's
 * slot bit and word bit. The guest exchanges both bitmaps with zero and uses
 * generations to identify the waking direction and invalidate cached polls.
 * A bit is a poll hint, not a socket reference.
 *
 * IRQ mitigation: rcv_arm/snd_arm hold one one-shot bit per slot and direction.
 * The guest sets a direction's bit when it has seen that direction not ready,
 * or has just finished a data call on it (and then re-reads the generation: an
 * upcall that ran before the bit was
 * visible has already advanced it). An upcall advances the generation, issues a
 * full barrier, and only raises the IRQ (slot and word bits) if it clears a set
 * arm bit. Without the bit the generation and mask still move, and the guest's
 * next evaluation sees them.
 */
struct lkl_host_socket_ready {
	unsigned long long slots[LKL_HOST_SOCKET_READY_WORDS];
	unsigned long long words;
	unsigned int rcv_gen[LKL_HOST_SOCKET_SLOTS];
	unsigned int snd_gen[LKL_HOST_SOCKET_SLOTS];
	unsigned int rcv_mask[LKL_HOST_SOCKET_SLOTS];
	unsigned int snd_mask[LKL_HOST_SOCKET_SLOTS];
	unsigned long long rcv_arm[LKL_HOST_SOCKET_READY_WORDS];
	unsigned long long snd_arm[LKL_HOST_SOCKET_READY_WORDS];
};

struct lkl_host_iovec {
	void *base;
	unsigned long len;
};

struct lkl_host_socket_request {
	unsigned long handle;
	unsigned long result_handle;
	int family;
	int type;
	int protocol;
	int flags;
	int result_flags;
	int events;
	int backlog;
	int how;
	int level;
	int option_name;
	unsigned int command;
	int irq;
	void *address;
	unsigned int address_length;
	void *buffer;
	unsigned long length;
	struct lkl_host_iovec *iov;	/* kernel-addressable page list, or NULL for buffer */
	unsigned int iovcnt;
	void *option;
	unsigned int option_length;
	void *local_address;
	unsigned int local_address_length;
	int hoplimit;
	int tos;		/* IP_RECVTOS: received IP TOS byte, -1 when absent */
	int traffic_class;	/* IPV6_RECVTCLASS: received traffic class, -1 when absent */
	unsigned int post_mask;	/* out, SENDMSG/RECVMSG: LKL_HOST_SOCKET_POST_VALID | READABLE/WRITABLE of the call's direction after it ran; 0 = unknown */
};

/* ---- the host's file tree (innerhostfs) ---------------------------------------------------------------------------------------------------------------- */
enum lkl_host_fs_operation {
	LKL_HOST_FS_QUERY = 1,		/* result_flags = LKL_HOST_FS_CAP_*: the backend has a file tree; 0 = none */
	LKL_HOST_FS_STAT,		/* path -> *(struct lkl_host_fs_stat *)buffer (lstat) */
	LKL_HOST_FS_READDIR,		/* path, offset = first entry -> buffer holds records, length = bytes, count = entries, result_flags & LKL_HOST_FS_EOF */
	LKL_HOST_FS_OPEN,		/* path, flags (LKL_HOST_FS_O_*), mode: create / truncate / check, then close */
	LKL_HOST_FS_READ,		/* path, offset, iov[iovcnt] (or buffer/length) -> length = bytes read */
	LKL_HOST_FS_WRITE,		/* path, offset, iov[iovcnt] (or buffer/length) -> length = bytes written */
	LKL_HOST_FS_TRUNCATE,		/* path, offset = new length */
	LKL_HOST_FS_MKDIR,		/* path, mode */
	LKL_HOST_FS_RMDIR,		/* path */
	LKL_HOST_FS_UNLINK,		/* path */
	LKL_HOST_FS_RENAME,		/* path -> path2 */
	LKL_HOST_FS_SYMLINK,		/* path2 = link text, path = the new link */
	LKL_HOST_FS_READLINK,		/* path -> buffer (no NUL), length in = capacity, out = link length */
	LKL_HOST_FS_FSYNC,		/* path (a file or directory): the host makes its data and size durable */
};
#define LKL_HOST_FS_CAP_PRESENT	0x1
#define LKL_HOST_FS_CAP_WRITE	0x2
#define LKL_HOST_FS_EOF		0x1
#define LKL_HOST_FS_O_RDONLY	0x0
#define LKL_HOST_FS_O_WRONLY	0x1
#define LKL_HOST_FS_O_RDWR	0x2
#define LKL_HOST_FS_O_ACCMODE	0x3
#define LKL_HOST_FS_O_CREAT	0x10
#define LKL_HOST_FS_O_EXCL	0x20
#define LKL_HOST_FS_O_TRUNC	0x40
#define LKL_HOST_FS_O_APPEND	0x80

/* Mirrors struct lkl_hfs_stat / lkl_hfs_dirent of core/include/lkl_host_fs.h (the core asserts the layouts agree). */
struct lkl_host_fs_stat {
	unsigned long long ino, size, blocks, rdev, dev;	/* blocks in 512-byte units */
	unsigned int mode, nlink, uid, gid, blksize, pad;
	long long atime_sec, mtime_sec, ctime_sec;
	unsigned int atime_nsec, mtime_nsec, ctime_nsec, pad2;
};
struct lkl_host_fs_dirent {
	unsigned long long ino;
	unsigned int reclen;		/* multiple of 8, covers name and NUL */
	unsigned char type, namlen;	/* DT_* */
	unsigned short pad;
	char name[];
};

struct lkl_host_fs_request {
	const char *path;		/* absolute host path, NUL terminated, kernel memory */
	const char *path2;
	unsigned long long offset;
	void *buffer;
	unsigned long length;		/* in: buffer bytes / transfer length; out: bytes done */
	struct lkl_host_iovec *iov;	/* kernel-addressable page list for READ/WRITE, or NULL for buffer */
	unsigned int iovcnt;
	unsigned int flags;
	unsigned int mode;
	unsigned int result_flags;
	unsigned int count;		/* READDIR out: entries stored */
};

/* ---- the host's programs (binfmt_host) ------------------------------------------------------------------------------------------------------------------ */
enum lkl_host_exec_operation {
	LKL_HOST_EXEC_QUERY = 1,	/* result = LKL_HOST_EXEC_CAP_* (0 = the host cannot run programs) */
	LKL_HOST_EXEC_PROBE,		/* buffer/length = the file's first bytes -> result = 1: a host program */
	LKL_HOST_EXEC_START,		/* path, args/env -> handle.  -EINPROGRESS: not all sent yet; wait and call again with that handle (result = bytes sent so far), or CLOSE it */
	LKL_HOST_EXEC_POLL,		/* handle, timeout_ms, buffer/length = output room -> length = output bytes, stream, state, status */
	LKL_HOST_EXEC_CLOSE,		/* handle: kill if running, free */
	LKL_HOST_EXEC_PROBE_DYN,	/* an ELF with no PT_INTERP that is not on the host's tree: buffer/length = first bytes, needed/needed_len = DT_NEEDED names -> result = 1: a host program */
};
#define LKL_HOST_EXEC_CAP_PRESENT	0x1
#define LKL_HOST_EXEC_CAP_OUTPUT	0x2
#define LKL_HOST_EXEC_CAP_STATUS	0x4
#define LKL_HOST_EXEC_CAP_IMAGE		0x8	/* START accepts the program's bytes instead of a host path */
#define LKL_HOST_EXEC_ST_RUNNING	0
#define LKL_HOST_EXEC_ST_EXITED		1
struct lkl_host_exec_request {
	unsigned long long handle;
	const char *path;
	const char *args;		/* argv strings, each NUL terminated, back to back */
	unsigned int args_len, argc;
	const char *env;
	unsigned int env_len, envc;
	void *buffer;
	unsigned long length;
	unsigned int timeout_ms;
	unsigned int stream;		/* out: 1 stdout, 2 stderr */
	unsigned int state;		/* out: LKL_HOST_EXEC_ST_* */
	int status;			/* out: Linux wait status */
	unsigned int result;
	const void *image;		/* START, path == NULL: the program's bytes (a file that is not on the host's tree); needs LKL_HOST_EXEC_CAP_IMAGE */
	unsigned long image_len;
	const char *needed;		/* PROBE_DYN: the ELF's DT_NEEDED names, each NUL terminated, back to back (buffer/length = the file's first bytes) */
	unsigned int needed_len, pad;
};

/*
 * The host's USB devices over USB/IP (host_usb below; arch/lkl/kernel/usbip_host.c, core/dev/dev_usbip.c).  The core finds usbipd, imports what it
 * exports and reports each connected socket here; the guest attaches it to vhci_hcd.
 */
enum lkl_host_usb_operation {
	LKL_HOST_USB_START,	/* irq: the interrupt raised when events wait; every live import is reported (again) */
	LKL_HOST_USB_POLL,	/* the next event, LKL_HOST_USB_EVENT_NONE when there is none */
	LKL_HOST_USB_CLOSED,	/* handle: the guest has released that socket */
};

enum lkl_host_usb_event {
	LKL_HOST_USB_EVENT_NONE,
	LKL_HOST_USB_EVENT_ATTACH,	/* handle, busid, devid, speed: an imported device; the guest owns the socket from here */
	LKL_HOST_USB_EVENT_DETACH,	/* handle, busid: the device is gone */
};

struct lkl_host_usb_request {
	unsigned long handle;	/* a host socket handle, as host_socket's */
	unsigned int event;	/* enum lkl_host_usb_event */
	unsigned int devid;	/* busnum << 16 | devnum */
	unsigned int speed;	/* enum usb_device_speed */
	int irq;
	char busid[32];
};

/**
 * lkl_host_operations - host operations used by the Linux kernel
 *
 * These operations must be provided by a host library or by the application
 * itself.
 *
 * @virtio_devices - string containg the list of virtio devices in virtio mmio
 * command line format. This string is appended to the kernel command line and
 * is provided here for convenience to be implemented by the host library.
 *
 * @print - optional operation that receives console messages
 *
 * @panic - called during a kernel panic
 *
 * @sem_alloc - allocate a host semaphore an initialize it to count
 * @sem_free - free a host semaphore
 * @sem_up - perform an up operation on the semaphore
 * @sem_down - perform a down operation on the semaphore
 *
 * @mutex_alloc - allocate a host mutex, mode 0 plain, 1 recursive, or
 * LKL_MUTEX_NOUNWIND when the host supplies mutex_trylock. The last mode is
 * non-recursive and mutex_lock must not unwind the caller during host DEAD.
 * @mutex_free - free a host mutex
 * @mutex_lock - acquire the mutex
 * @mutex_unlock - release the mutex
 *
 * @thread_create - create a new thread and run f(arg) in its context; returns a
 * thread handle or 0 if the thread could not be created
 * @thread_detach - on POSIX systems, free up resources held by
 * pthreads. Noop on Win32.
 * @thread_exit - terminates the current thread
 * @thread_join - wait for the given thread to terminate. Returns 0
 * for success, -1 otherwise
 * @thread_stack - get the thread stack base and size of the current thread
 *
 *
 * @tls_alloc - allocate a thread local storage key; returns 0 if successful; if
 * destructor is not NULL it will be called when a thread terminates with its
 * argument set to the current thread local storage value
 * @tls_free - frees a thread local storage key; returns 0 if succesful
 * @tls_set - associate data to the thread local storage key; returns 0 if
 * successful
 * @tls_get - return data associated with the thread local storage key or NULL
 * on error
 *
 * @mem_alloc - allocate memory
 * @mem_free - free memory
 * @page_alloc - allocate page aligned memory
 * @page_free - free memory allocated by page_alloc
 *
 * @timer_create - allocate a host timer that runs fn() when the timer
 * fires.
 * @timer_free - disarms and free the timer
 * @timer_set_oneshot - arm the timer to fire once, after delta ns.
 *
 * @ioremap - searches for an I/O memory region identified by addr and size and
 * returns a pointer to the start of the address range that can be used by
 * iomem_access
 * @iomem_acess - reads or writes to and I/O memory region; addr must be in the
 * range returned by ioremap
 *
 * @jmp_buf_set - runs the give function and setups a jump back point by saving
 * the context in the jump buffer; jmp_buf_longjmp can be called from the give
 * function or any callee in that function to return back to the jump back
 * point
 *
 * NOTE: we can't return from jmp_buf_set before calling jmp_buf_longjmp or
 * otherwise the saved context (stack) is not going to be valid, so we must pass
 * the function that will eventually call longjmp here
 *
 * @jmp_buf_longjmp - perform a jump back to the saved jump buffer
 *
 * @memcpy - copy memory
 * @memset - set memory
 *
 * @mmap - map anonymous memory at the given address with the given size and
 * protection
 * @munmap - unmap previously mapped memory
 *
 * @pci_ops - pointer to PCI host operations
 */
/* Scheduling counters of one host thread (see thread_rusage). */
struct lkl_thread_rusage {
	unsigned long long nvcsw, nivcsw, minflt, majflt, blocks;
	unsigned int cpu;	/* CPU the thread ran on at the sample (rdtscp aux) */
	unsigned int valid;
};

/* One hosted-alias change: map pages at `va` from the RAM backing at
 * `pg_off`, or (unmap) drop the mapping. Append-only, replayed in order. */

#define LKL_ALIAS_LOG_MAX 16384UL

#define LKL_MUTEX_NOUNWIND 2

struct lkl_host_operations {
	const char *virtio_devices;

	void (*print)(const char *str, int len);
	void (*panic)(void);

	struct lkl_sem* (*sem_alloc)(int count);
	void (*sem_free)(struct lkl_sem *sem);
	void (*sem_up)(struct lkl_sem *sem);
	void (*sem_down)(struct lkl_sem *sem);

	struct lkl_mutex *(*mutex_alloc)(int mode);
	void (*mutex_free)(struct lkl_mutex *mutex);
	void (*mutex_lock)(struct lkl_mutex *mutex);
	void (*mutex_unlock)(struct lkl_mutex *mutex);

	lkl_thread_t (*thread_create)(void (*f)(void *), void *arg);
	void (*thread_detach)(void);
	void (*thread_exit)(void);
	int (*thread_join)(lkl_thread_t tid);
	lkl_thread_t (*thread_self)(void);
	int (*thread_equal)(lkl_thread_t a, lkl_thread_t b);
	void *(*thread_stack)(unsigned long *size);

	struct lkl_tls_key *(*tls_alloc)(void (*destructor)(void *));
	void (*tls_free)(struct lkl_tls_key *key);
	int (*tls_set)(struct lkl_tls_key *key, void *data);
	void *(*tls_get)(struct lkl_tls_key *key);

	void* (*mem_alloc)(unsigned long);
	void (*mem_free)(void *);
	void* (*page_alloc)(unsigned long size);
	void (*page_free)(void *addr, unsigned long size);

	unsigned long long (*time)(void);

	void* (*timer_alloc)(void (*fn)(void));
	int (*timer_set_oneshot)(void *timer, unsigned long delta);
	void (*timer_free)(void *timer);

	void* (*ioremap)(long addr, int size);
	int (*iomem_access)(const volatile void *addr, void *val, int size,
			    int write);

	void (*jmp_buf_set)(struct lkl_jmp_buf *jmpb, void (*f)(void));
	void (*jmp_buf_longjmp)(struct lkl_jmp_buf *jmpb, int val);

	void* (*memcpy)(void *dest, const void *src, unsigned long count);
	void* (*memset)(void *s, int c, unsigned long count);
	void* (*memmove)(void *dest, const void *src, unsigned long count);

	void* (*mmap)(void *addr, unsigned long size, enum lkl_prot prot);
	int (*munmap)(void *addr, unsigned long size);

	void (*shmem_init)(unsigned long size);
	void *(*shmem_mmap)(void *addr, unsigned long pg_off, unsigned long size,
				enum lkl_prot prot);

	struct lkl_dev_pci_ops *pci_ops;

	/* Optional host lock-order check before every LKL CPU acquisition. */
	void (*cpu_acquire)(void);
	/*
	 * Optional, called on the thread itself (a) right before it sleeps on a lease hand-off semaphore (the lease wait in lkl_cpu_get, the task switch
	 * wait in __switch_to, the bind wait in thread_bind): the thread is about to wait for a CPU lease that will be handed to it while it is
	 * asleep, so a host with a priority scheme can arrange its wake priority now, while the thread runs; and (b) right after every acquisition
	 * of the CPU token (lkl_cpu_enter, whether the thread slept for it or took it free): a holder of the token must run ahead of every guest
	 * thread for as long as it holds it.  No Linux state is touched; the host ends whatever it did at the end of the entry.  NULL = nothing.
	 */
	void (*sleep_pri)(int site);	/* site: 1 = the cpu.sem lease wait, 2 = the __switch_to sched_sem wait, 3 = the bind wait (thread_bind), 6 = the token was just acquired */
	/* Caller-owned, lock-free host trace; disabled in production kernels. */
	void (*cpu_lease_trace)(unsigned int operation, lkl_thread_t thread,
				int pid, const char *comm,
				unsigned long caller0, unsigned long caller1);

	/* Retired: the kernel no longer reads it (the guest page is always 4 KiB); kept so the struct layout of existing hosts is stable. */
	unsigned long (*host_page_size)(void);

	/* Optional, process-global scheduler handoff profiling. */
	void (*sched_profile_event)(enum lkl_sched_profile_reason reason);
	int (*sched_profile_snapshot)(struct lkl_sched_profile *profile);

	/* Optional supervisor-owned AF_INET/AF_INET6 socket transport. */
	void *host_socket_opaque;
	int (*host_socket)(void *opaque, int operation,
			   struct lkl_host_socket_request *request);

	/* Optional bounded binary observability transport. */
	unsigned char observability_run_nonce[16];
	void *observability_opaque;
	int (*observability_emit)(void *opaque, const void *record,
				  unsigned int length);

	/*
	 * Optional: CPU time consumed by the calling host thread, nanoseconds
	 * (CLOCK_THREAD_CPUTIME_ID).  Used only by the lease accounting to tell
	 * a long hold that computed from one whose host thread was preempted.
	 */
	unsigned long long (*thread_cputime)(void);

	/*
	 * Optional (patch 0341): the calling host thread's scheduling counters
	 * (RUSAGE_THREAD) and the CPU it runs on, for the lease accounting's
	 * stall classifier.  Returns 0 and fills @out, or -1.
	 */
	int (*thread_rusage)(struct lkl_thread_rusage *out);


	/*
	 * Optional: the host's wall clock (CLOCK_REALTIME), nanoseconds since the
	 * epoch.  When present the guest's persistent clock (boot wall time) is
	 * taken from it; time() stays the monotonic clock.  Without it the guest
	 * starts at 1970 + uptime and a guest userspace that validates
	 * certificates or repository dates (TLS, apt) sees the wrong year.
	 */
	unsigned long long (*wall_time)(void);

	/*
	 * Optional: the guest's CLOCK_REALTIME, nanoseconds since the epoch,
	 * to keep the host's clock by.  Called from a guest kernel thread once
	 * userspace has synchronised the clock (NTP), about every 11 minutes
	 * from then on, and after each later time step.  The host decides
	 * whether the difference is worth a write.
	 */
	void (*set_wall_time)(unsigned long long ns);

	/*
	 * Optional: fill @buf with @len (<= 256) bytes from the host's CSPRNG;
	 * returns 0, or nonzero if it could not.  Called once from setup_arch()
	 * to seed the guest's crng (add_bootloader_randomness, which credits the
	 * entropy): without it the first getrandom() caller before the crng is
	 * ready runs random.c's try_to_generate_entropy() jitter loop, which on
	 * this single-CPU kernel holds the CPU lease for seconds.
	 */
	int (*random_bytes)(void *buf, unsigned long len);

	/*
	 * Optional: the start of the
	 * vmalloc window when the host's RAM mapping is not followed by a window
	 * the host owns (RAM addressed through a host direct map).  Called once
	 * from bootmem_init() after RAM is mapped; 0 or no op = RAM end + 8 MiB.
	 */
	unsigned long (*vmalloc_base)(unsigned long ram_end);

	/*
	 * Optional: the host's free pages bound how much dirty data the guest
	 * may hold.  Takes the limit the guest would use (bytes) and returns the
	 * limit to use now: @bytes while the host has plenty of free memory,
	 * less as it runs out (every dirty byte the guest writes out sits in the
	 * host's own buffer cache until its filesystem writes it, and a host
	 * with no free pages sleeps every call the core makes in vm_wait).
	 * Never sleeps, cheap enough to call from balance_dirty_pages().
	 */
	unsigned long (*host_dirty_cap)(unsigned long bytes);

	/*
	 * Bytes of XSAVE image the host's xstate ops transfer for a user thread
	 * (lkl_ext_user_xstate_ops.get writes exactly this many).  The kernel
	 * allocates every task's buffer from this figure, read once in
	 * fork_init(), and refuses to start if it cannot hold it.  NULL: the
	 * buffers are LKL_EXT_USER_XSAVE_MAX_SIZE.
	 */
	unsigned int (*xstate_size)(void);
#if defined(LKL_PF) && LKL_PF
	/* In-image PS5 profiling callbacks; both sides are built with LKL_PF. */
	__UINT64_TYPE__ (*pf_now_ns)(void);
	__UINT64_TYPE__ (*pf_tsc_ns)(__UINT64_TYPE__ tsc);
	int (*pf_on)(__UINT64_TYPE__ t);
	void (*pf_rec)(unsigned int kind, unsigned int tid, __UINT64_TYPE__ t0,
		       __UINT64_TYPE__ t1, __UINT64_TYPE__ a, __UINT64_TYPE__ b,
		       __UINT64_TYPE__ c);
	__UINT64_TYPE__ (*pf_path)(__UINT64_TYPE__ t, const char *path);
	unsigned int (*pf_btid)(void);
	unsigned int (*pf_td_tid)(unsigned long td);
	__UINT64_TYPE__ (*pf_window)(__UINT64_TYPE__ t);
	void (*pf_sem_bind)(struct lkl_sem *, unsigned long long *post_ns);
	int (*pf_active)(void);
#endif

	/*
	 * Optional pair (a host that has one has both; the kernel uses neither
	 * otherwise).  munmap_lazy unmaps one page of a kernel mapping of
	 * init_mm (vmalloc, vm_map_ram, per-CPU aliases of the RAM frames) like
	 * munmap, except that other CPUs may keep a cached translation of it
	 * until tlb_flush_kernel covers it; the unmapping CPU itself is not
	 * guaranteed anything.  Linux's vunmap contract is the same: it clears
	 * the PTEs and calls flush_tlb_kernel_range() before the ADDRESS is
	 * handed out again (the pages behind it may be reused earlier: a stale
	 * translation of a freed page is never dereferenced, see
	 * vm_unmap_aliases).  tlb_flush_kernel is that call
	 * (flush_tlb_kernel_range): when it returns, no CPU translates any page
	 * of [start, end) through a mapping that munmap_lazy removed before the
	 * call.  It may sleep and needs interrupts enabled on the calling CPU.
	 */
	int (*munmap_lazy)(void *addr, unsigned long size);
	void (*tlb_flush_kernel)(unsigned long start, unsigned long end);

	/*
	 * Optional: the host view (/proc/host, arch/lkl/kernel/host_view.c).  One door for the
	 * LKL_CTL_HOST_* operations of the core: @op is the operation number (0x100-0x17f),
	 * @args the argument structure of asm/host_view.h with KERNEL pointers.  Returns 0 or a
	 * negative errno (-ENOSYS: the host backend does not provide it).  May sleep in the host;
	 * the guest releases its CPU lease around the call when it can.
	 */
	int (*host_ctl)(unsigned int op, void *args);

	/*
	 * Optional: the host's file tree (fs/innerhostfs, arch/lkl/kernel/hostfs.c) and the host's programs (fs/binfmt_host.c).  One door each, like host_socket:
	 * @operation is LKL_HOST_FS_* / LKL_HOST_EXEC_*, @request the matching record with KERNEL pointers.  Return 0 or a negative LINUX errno (the core translates
	 * the host's).  May sleep in the host for as long as the host call takes; the guest releases its CPU lease around the call when it can.  NULL = no host view.
	 */
	void *host_fs_opaque;
	int (*host_fs)(void *opaque, int operation, struct lkl_host_fs_request *request);
	int (*host_exec)(void *opaque, int operation, struct lkl_host_exec_request *request);

	/*
	 * Optional: the host's USB devices (enum lkl_host_usb_operation).  Returns 0 or a negative LINUX errno; never sleeps.  NULL = none.
	 */
	int (*host_usb)(void *opaque, int operation, struct lkl_host_usb_request *request);
};

#define LKL_SMP_HOST_OPS_VERSION 11U

/* First member of every native record installed in td_emuldata. */
struct thread_info;
struct lkl_td_rec {
	struct thread_info *ti;
#if defined(LKL_CURRENT_DIAG) && LKL_CURRENT_DIAG
	unsigned int lookups;
#endif
};

/*
 * Required extension for SMP builds. The host registers this separately,
 * before starting LKL, so a legacy base table is never read past its end.
 */
/* Requested is published under Linux rq/pi_lock.  Applied and the saved
 * native base user priority are written only under the native thread lock,
 * shared by direct wake and user-return.  The saved base restores a native
 * ULE thread after a transient positive nice / SCHED_IDLE adjustment. */
struct lkl_host_priority {
	unsigned int requested;
	unsigned int applied;
	unsigned int native_base_user_pri;
};
enum lkl_carrier_wait {
	LKL_CARRIER_REPORT_DEAD, /* until a grant or DEAD supplies a result */
	LKL_CARRIER_SLICE,	/* bounded retry even when DEAD */
	LKL_CARRIER_GRANT,	/* nominated; only a grant may return */
};

struct lkl_smp_host_operations {
	unsigned int version;
	/* Non-native backend, or the native diagnostic radix reference. */
	struct lkl_td_rec *(*thread_cur_record)(void);
	/* FreeBSD/PS5 kernel %gs and native thread layout. */
	unsigned long pc_curthread_off;
	/* Acquire without blocking or unwinding; nonzero means success. */
	int (*mutex_trylock)(struct lkl_mutex *mutex);
	/* Like sem_down; if DEAD unwinds the wait, first call cancel. */
	void (*sem_down_cleanup)(struct lkl_sem *sem, void (*cancel)(void));
	/* Requested microseconds; elapsed TSC cycles or ~0ULL if unsafe. */
	unsigned long long (*thread_yield)(unsigned int usec);
	/*
	 * Resolve handle and generation through the core's live endpoint table.
	 * Never retain a native thread pointer in queued Linux work: the native
	 * thread can exit while the Linux task_struct remains referenced.
	 * Under the endpoint lock, read requested and update applied under the
	 * native thread lock. Returns zero if the endpoint is gone.
	 */
	unsigned int (*thread_set_priority)(void *handle,
					   unsigned long long generation,
					   struct lkl_host_priority *priority);
	unsigned long td_emuldata_off;
	/* Grant wins over DEAD or timeout. Returns zero without a grant. */
	int (*sem_down_carrier)(struct lkl_sem *sem, enum lkl_carrier_wait mode);
	void (*dead_unwind)(void); /* DEAD already published; never returns */
	/*
	 * NULL or *thread_priority_remote == 0: thread_set_priority can change
	 * only the calling thread's native priority (PS5: a remote td cannot be
	 * pinned against exit), so the waker must not ask for another thread's.
	 * The target applies a pending change itself on its next kernel entry
	 * or user return.  A pointer, not a copy: the target installs its
	 * setter after this table is registered.
	 */
	const unsigned int *thread_priority_remote;
};

int lkl_register_smp_host_ops(const struct lkl_smp_host_operations *ops,
			      unsigned long size);

/**
 * lkl_init - initializes LKL
 *
 * This function needs to be called this before any other LKL function.
 *
 * @lkl_ops - pointer to host operations
 */
int lkl_init(struct lkl_host_operations *lkl_ops);

/**
 * lkl_start_kernel - starts the kernel
 *
 * @cmd_line - format for command line string that is going to be used to
 * generate the Linux kernel command line
 */
int lkl_start_kernel(const char *cmd_line, ...);

/* Host-owned cpio archive; call before lkl_start_kernel(), retain until it returns. */
int lkl_set_initrd(const void *data, unsigned long size);

/**
 * lkl_cleanup - cleanup LKL
 *
 * To be called after lkl_sys_shutdown. Once this function is called no more LKL
 * calls can be made unless @lkl_init is called again.
 */
void lkl_cleanup(void);

/**
 * lkl_is_running - returns 1 if the kernel is currently running
 */
int lkl_is_running(void);

/* Shared kernel (docs/SHARED_KERNEL.md): RAM base and the number of logged hosted aliases. */
int lkl_printf(const char *fmt, ...);
void lkl_bug(const char *fmt, ...);

#endif
