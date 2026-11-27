/* SPDX-License-Identifier: GPL-2.0 */
#include <elf.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#if defined(LKL_IRQTRACE) && LKL_IRQTRACE
#include <pthread.h>
#include <stdatomic.h>
#include <lkl/asm/irq.h>
#endif


#include <lkl.h>
#include <lkl_ext_user.h>
#include <lkl_external_task.h>
#include <lkl_host.h>

#include "test.h"

/* Linux x86-64 syscall numbers consumed by the external-user entry table. */
#define X64_NR_READ              0
#define X64_NR_WRITE             1
#define X64_NR_CLOSE             3
#define X64_NR_GETPID            39
#define X64_NR_CLONE             56
#define X64_NR_EXIT              60
#define X64_NR_UNAME             63
#define X64_NR_PRCTL             157
#define X64_NR_OPENAT            257
#define X64_NR_SECCOMP           317

#define X64_AT_FDCWD             (-100L)
#define X64_PR_SET_SECCOMP       22
#define X64_PR_SET_NO_NEW_PRIVS  38
#define X64_SECCOMP_MODE_STRICT  1
#define X64_SECCOMP_SET_FILTER   1

#define BPF_LD_W_ABS             0x20
#define BPF_JMP_JEQ_K            0x15
#define BPF_RET_K                0x06
#define SECCOMP_RET_ERRNO        0x00050000U
#define SECCOMP_RET_ALLOW        0x7fff0000U

#define IMAGE_SIZE               4096U
#define IMAGE_BASE               UINT64_C(0x400000)
#define IMAGE_ENTRY              (IMAGE_BASE + UINT64_C(0x100))
#define IMAGE_INPUT_PATH         (IMAGE_BASE + UINT64_C(0x300))
#define IMAGE_OUTPUT_PATH        (IMAGE_BASE + UINT64_C(0x340))
#define IMAGE_BUFFER             (IMAGE_BASE + UINT64_C(0x500))
#define IMAGE_UTS                (IMAGE_BASE + UINT64_C(0x600))
#define IMAGE_FILTER             (IMAGE_BASE + UINT64_C(0x900))
#define IMAGE_FILTER_PROGRAM     (IMAGE_BASE + UINT64_C(0x920))

#define ENTRY_IMAGE_PATH         "/ext-user-entry-image"
#define ENTRY_INPUT_PATH         "/ext-user-entry-input"
#define ENTRY_OUTPUT_PATH        "/ext-user-entry-output"
#define ENTRY_PAYLOAD            "kernel-backed-entry-table-proof\n"

struct x64_sock_filter {
	uint16_t code;
	uint8_t jt;
	uint8_t jf;
	uint32_t k;
};

struct x64_sock_fprog {
	uint16_t len;
	uint8_t padding[6];
	uint64_t filter;
};

_Static_assert(sizeof(struct x64_sock_filter) == 8,
	       "x86-64 sock_filter ABI changed");
_Static_assert(sizeof(struct x64_sock_fprog) == 16,
	       "x86-64 sock_fprog ABI changed");

static struct lkl_external_task *init_task;
static bool kernel_started;

static int expect_long(const char *operation, long actual, long expected)
{
	if (actual == expected)
		return 0;
	lkl_test_logf("ext-user-entry: %s=%ld expected=%ld\n",
		      operation, actual, expected);
	return -1;
}

static int write_file(const char *path, const void *data, size_t length,
		      int mode)
{
	long fd = lkl_sys_open(path, LKL_O_WRONLY | LKL_O_CREAT | LKL_O_TRUNC,
			       mode);
	long result;

	if (fd < 0)
		return expect_long("create proof file", fd, 0);
	result = lkl_sys_write((int)fd, data, length);
	if (result != (long)length) {
		(void)lkl_sys_close((int)fd);
		return expect_long("write proof file", result, (long)length);
	}
	return expect_long("close proof file", lkl_sys_close((int)fd), 0);
}

static int build_entry_image(void)
{
	unsigned char image[IMAGE_SIZE] = {};
	Elf64_Ehdr *ehdr = (Elf64_Ehdr *)image;
	Elf64_Phdr *phdr = (Elf64_Phdr *)(image + sizeof(*ehdr));
	struct x64_sock_fprog *program =
		(struct x64_sock_fprog *)(image + 0x900);
	struct x64_sock_filter *filter =
		(struct x64_sock_filter *)(image + 0x920);

	memcpy(ehdr->e_ident, ELFMAG, SELFMAG);
	ehdr->e_ident[EI_CLASS] = ELFCLASS64;
	ehdr->e_ident[EI_DATA] = ELFDATA2LSB;
	ehdr->e_ident[EI_VERSION] = EV_CURRENT;
	ehdr->e_ident[EI_OSABI] = ELFOSABI_SYSV;
	ehdr->e_type = ET_EXEC;
	ehdr->e_machine = EM_X86_64;
	ehdr->e_version = EV_CURRENT;
	ehdr->e_entry = IMAGE_ENTRY;
	ehdr->e_phoff = sizeof(*ehdr);
	ehdr->e_ehsize = sizeof(*ehdr);
	ehdr->e_phentsize = sizeof(*phdr);
	ehdr->e_phnum = 1;

	phdr->p_type = PT_LOAD;
	phdr->p_flags = PF_R | PF_W | PF_X;
	phdr->p_offset = 0;
	phdr->p_vaddr = IMAGE_BASE;
	phdr->p_paddr = IMAGE_BASE;
	phdr->p_filesz = sizeof(image);
	phdr->p_memsz = sizeof(image);
	phdr->p_align = 4096;

	memcpy(image + 0x300, ENTRY_INPUT_PATH, sizeof(ENTRY_INPUT_PATH));
	memcpy(image + 0x340, ENTRY_OUTPUT_PATH, sizeof(ENTRY_OUTPUT_PATH));

	program->len = 4;
	program->filter = IMAGE_FILTER_PROGRAM;
	filter[0] = (struct x64_sock_filter) {
		.code = BPF_LD_W_ABS,
		.k = 0, /* offsetof(struct seccomp_data, nr) */
	};
	filter[1] = (struct x64_sock_filter) {
		.code = BPF_JMP_JEQ_K,
		.jf = 1,
		.k = X64_NR_GETPID,
	};
	filter[2] = (struct x64_sock_filter) {
		.code = BPF_RET_K,
		.k = SECCOMP_RET_ERRNO | LKL_EPERM,
	};
	filter[3] = (struct x64_sock_filter) {
		.code = BPF_RET_K,
		.k = SECCOMP_RET_ALLOW,
	};

	return write_file(ENTRY_IMAGE_PATH, image, sizeof(image), 0755);
}

static long enter_syscall(struct lkl_external_task *task,
			  struct lkl_ext_user_regs *regs, uint64_t number,
			  uint64_t a0, uint64_t a1, uint64_t a2,
			  uint64_t a3, uint64_t a4, uint64_t a5)
{
	regs->rax = number;
	regs->rdi = a0;
	regs->rsi = a1;
	regs->rdx = a2;
	regs->r10 = a3;
	regs->r8 = a4;
	regs->r9 = a5;
	return lkl_ext_user_syscall(task, regs);
}

static int start_child(const char *name, struct lkl_external_task **child_out,
		       struct lkl_ext_user_regs *regs_out,
		       struct lkl_external_task_identity *identity_out)
{
	static const char *const argv[] = { ENTRY_IMAGE_PATH, NULL };
	static const char *const envp[] = { NULL };
	struct lkl_ext_user_lifecycle lifecycle;
	struct lkl_external_task *child = NULL;
	long result;

	result = lkl_external_task_clone(init_task, 0, LKL_SIGCHLD, name, &child);
	if (expect_long("clone disposable task", result, 0) ||
	    expect_long("commit disposable task",
			lkl_external_task_commit(child), 0) ||
	    lkl_external_task_get_identity(child, identity_out) != 0)
		return -1;
	if (expect_long("unbind init", lkl_external_task_unbind(init_task), 0) ||
	    expect_long("bind disposable task", lkl_external_task_bind(child), 0))
		return -1;

	result = lkl_ext_user_exec(child, ENTRY_IMAGE_PATH, argv, envp);
	if (expect_long("exec external image", result,
			LKL_EXT_USER_EXEC_IMAGE_READY) ||
	    expect_long("take exec lifecycle",
			lkl_ext_user_take_lifecycle(child, &lifecycle), 0) ||
	    lifecycle.action != LKL_EXT_USER_EXEC_IMAGE_READY ||
	    lifecycle.pid != identity_out->pid || lifecycle.tid != identity_out->tid ||
	    expect_long("ack exec lifecycle",
			lkl_ext_user_lifecycle_started(child,
				LKL_EXT_USER_EXEC_IMAGE_READY), 0))
		return -1;

	*regs_out = lifecycle.regs;
	*child_out = child;
	return 0;
}

static int finish_child(struct lkl_external_task *child, long action,
			int expected_signal)
{
	struct lkl_ext_user_lifecycle lifecycle;
	struct lkl_external_task_identity identity;
	int wait_status = -1;
	long result;

	if (action != LKL_EXT_USER_EXIT ||
	    lkl_external_task_get_identity(child, &identity) != 0 ||
	    expect_long("take exit lifecycle",
			lkl_ext_user_take_lifecycle(child, &lifecycle), 0) ||
	    lifecycle.action != LKL_EXT_USER_EXIT ||
	    lifecycle.pid != identity.pid || lifecycle.tid != identity.tid ||
	    lifecycle.exit_signal != expected_signal ||
	    lifecycle.exit_code != 0 ||
	    expect_long("ack exit lifecycle",
			lkl_ext_user_lifecycle_started(child, LKL_EXT_USER_EXIT), 0) ||
	    expect_long("unbind exited task", lkl_external_task_unbind(child), 0) ||
	    expect_long("rebind init", lkl_external_task_bind(init_task), 0))
		return -1;

	result = lkl_external_task_wait(init_task, child, 0, &wait_status);
	if (result != identity.pid) {
		lkl_test_logf("ext-user-entry: wait=%ld expected pid=%d\n",
			      result, identity.pid);
		return -1;
	}
	if (expected_signal) {
		if ((wait_status & 0x7f) != expected_signal) {
			lkl_test_logf("ext-user-entry: wait status=%d expected signal=%d\n",
				      wait_status, expected_signal);
			return -1;
		}
	} else if (wait_status != 0) {
		lkl_test_logf("ext-user-entry: wait status=%d expected=0\n",
			      wait_status);
		return -1;
	}
	return expect_long("release reaped task",
			   lkl_external_task_release(child), 0);
}

static int verify_output(void)
{
	char buffer[sizeof(ENTRY_PAYLOAD)] = {};
	long fd = lkl_sys_open(ENTRY_OUTPUT_PATH, LKL_O_RDONLY, 0);
	long result;

	if (fd < 0)
		return expect_long("open entry output", fd, 0);
	result = lkl_sys_read((int)fd, buffer, sizeof(buffer));
	(void)lkl_sys_close((int)fd);
	if (result != (long)(sizeof(ENTRY_PAYLOAD) - 1) ||
	    memcmp(buffer, ENTRY_PAYLOAD, sizeof(ENTRY_PAYLOAD) - 1)) {
		lkl_test_logf("ext-user-entry: output length=%ld payload mismatch\n",
			      result);
		return -1;
	}
	return 0;
}

static int prove_entry_table(void)
{
	struct lkl_external_task_identity identity;
	struct lkl_external_task *child;
	struct lkl_ext_user_regs regs;
	long action;
	long input_fd, output_fd;

	if (start_child("ext-entry-table", &child, &regs, &identity))
		return -1;
	action = enter_syscall(child, &regs, X64_NR_GETPID, 0, 0, 0, 0, 0, 0);
	if (expect_long("getpid action", action, LKL_EXT_USER_RESUME) ||
	    expect_long("getpid result", (long)regs.rax, identity.pid))
		return -1;
	action = enter_syscall(child, &regs, X64_NR_UNAME,
			       IMAGE_UTS, 0, 0, 0, 0, 0);
	if (expect_long("uname action", action, LKL_EXT_USER_RESUME) ||
	    expect_long("uname result", (long)regs.rax, 0))
		return -1;
	action = enter_syscall(child, &regs, X64_NR_OPENAT,
			       X64_AT_FDCWD, IMAGE_INPUT_PATH, LKL_O_RDONLY,
			       0, 0, 0);
	if (action != LKL_EXT_USER_RESUME || (long)regs.rax < 0)
		return expect_long("openat input", (long)regs.rax, 0);
	input_fd = (long)regs.rax;
	action = enter_syscall(child, &regs, X64_NR_READ, input_fd,
			       IMAGE_BUFFER, sizeof(ENTRY_PAYLOAD) - 1, 0, 0, 0);
	if (expect_long("read action", action, LKL_EXT_USER_RESUME) ||
	    expect_long("read result", (long)regs.rax,
			sizeof(ENTRY_PAYLOAD) - 1))
		return -1;
	action = enter_syscall(child, &regs, X64_NR_OPENAT,
			       X64_AT_FDCWD, IMAGE_OUTPUT_PATH,
			       LKL_O_WRONLY | LKL_O_CREAT | LKL_O_TRUNC,
			       0600, 0, 0);
	if (action != LKL_EXT_USER_RESUME || (long)regs.rax < 0)
		return expect_long("openat output", (long)regs.rax, 0);
	output_fd = (long)regs.rax;
	action = enter_syscall(child, &regs, X64_NR_WRITE, output_fd,
			       IMAGE_BUFFER, sizeof(ENTRY_PAYLOAD) - 1, 0, 0, 0);
	if (expect_long("write action", action, LKL_EXT_USER_RESUME) ||
	    expect_long("write result", (long)regs.rax,
			sizeof(ENTRY_PAYLOAD) - 1))
		return -1;
	(void)enter_syscall(child, &regs, X64_NR_CLOSE, input_fd, 0, 0, 0, 0, 0);
	(void)enter_syscall(child, &regs, X64_NR_CLOSE, output_fd, 0, 0, 0, 0, 0);
	action = enter_syscall(child, &regs, X64_NR_EXIT, 0, 0, 0, 0, 0, 0);
	if (finish_child(child, action, 0) || verify_output())
		return -1;
	return 0;
}

static int prove_seccomp_filter(void)
{
	struct lkl_external_task_identity identity;
	struct lkl_external_task *child;
	struct lkl_ext_user_regs regs;
	long action;

	if (start_child("ext-seccomp-filter", &child, &regs, &identity))
		return -1;
	action = enter_syscall(child, &regs, X64_NR_PRCTL,
			       X64_PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0, 0);
	if (expect_long("no_new_privs action", action, LKL_EXT_USER_RESUME) ||
	    expect_long("no_new_privs result", (long)regs.rax, 0))
		return -1;
	action = enter_syscall(child, &regs, X64_NR_SECCOMP,
			       X64_SECCOMP_SET_FILTER, 0, IMAGE_FILTER,
			       0, 0, 0);
	if (expect_long("filter install action", action, LKL_EXT_USER_RESUME) ||
	    expect_long("filter install result", (long)regs.rax, 0))
		return -1;
	action = enter_syscall(child, &regs, X64_NR_GETPID, 0, 0, 0, 0, 0, 0);
	if (expect_long("filtered getpid action", action, LKL_EXT_USER_RESUME) ||
	    expect_long("filtered getpid result", (long)regs.rax, -LKL_EPERM))
		return -1;
	action = enter_syscall(child, &regs, X64_NR_EXIT, 0, 0, 0, 0, 0, 0);
	return finish_child(child, action, 0);
}

static int prove_seccomp_strict(void)
{
	struct lkl_external_task_identity identity;
	struct lkl_external_task *child;
	struct lkl_ext_user_regs regs;
	long action;

	if (start_child("ext-seccomp-strict", &child, &regs, &identity))
		return -1;
	action = enter_syscall(child, &regs, X64_NR_PRCTL,
			       X64_PR_SET_SECCOMP, X64_SECCOMP_MODE_STRICT,
			       0, 0, 0, 0);
	if (expect_long("strict install action", action, LKL_EXT_USER_RESUME) ||
	    expect_long("strict install result", (long)regs.rax, 0))
		return -1;

	/* getpid is not in strict mode's allowlist and must terminate this child. */
	action = enter_syscall(child, &regs, X64_NR_GETPID, 0, 0, 0, 0, 0, 0);
	return finish_child(child, action, LKL_SIGKILL);
}

/*
 * A native endpoint can disappear before its first external-user entry. Its
 * Linux task must then exit through exit_commit's continuation, not the
 * parent's syscall guard (which was active when clone copied thread flags).
 */
static int prove_unentered_child_exit(void)
{
	struct lkl_external_task_identity identity;
	struct lkl_external_task *parent, *child;
	struct lkl_ext_user_lifecycle lifecycle;
	struct lkl_ext_user_regs regs;
	int wait_status;
	long action;

	if (start_child("ext-unentered-parent", &parent, &regs, &identity))
		return -1;
	for (int round = 0; round < 16; round++) {
		action = enter_syscall(parent, &regs, X64_NR_CLONE,
				       LKL_SIGCHLD, 0, 0, 0, 0, 0);
		if (expect_long("clone action", action, LKL_EXT_USER_FORK_CHILD) ||
		    expect_long("take clone lifecycle",
				lkl_ext_user_take_lifecycle(parent, &lifecycle), 0))
			return -1;
		child = lifecycle.child;
		if (!child ||
		    expect_long("ack clone lifecycle",
				lkl_ext_user_lifecycle_started(parent,
					LKL_EXT_USER_FORK_CHILD), 0) ||
		    expect_long("unbind clone parent",
				lkl_external_task_unbind(parent), 0) ||
		    expect_long("bind unentered child",
				lkl_external_task_bind(child), 0) ||
		    expect_long("exit unentered child",
				lkl_external_task_exit_commit(child, LKL_SIGKILL), 0) ||
		    expect_long("rebind clone parent",
				lkl_external_task_bind(parent), 0) ||
		    expect_long("wait unentered child",
				lkl_external_task_wait(parent, child, 0, &wait_status),
				lifecycle.pid) ||
		    expect_long("unentered child signal", wait_status, LKL_SIGKILL) ||
		    expect_long("release unentered child",
				lkl_external_task_release(child), 0))
			return -1;
	}
	lkl_test_logf("ext-user-entry: 16 children exited before first entry\n");
	action = enter_syscall(parent, &regs, X64_NR_EXIT, 0, 0, 0, 0, 0, 0);
	return finish_child(parent, action, 0);
}

#if defined(LKL_IRQTRACE) && LKL_IRQTRACE
/* Build this test with -DLKL_IRQTRACE=1 against the diagnostic kernel.
 * The notifier deliberately has no LKL CPU lease or external task binding. */
static atomic_bool offlease_poll_stop;

static void *poll_projection_waiters(void *unused)
{
	(void)unused;
	while (!atomic_load_explicit(&offlease_poll_stop, memory_order_relaxed))
		(void)lkl_ext_user_projection_has_waiters();
	return NULL;
}

static int prove_offlease_waiter_irq(void)
{
	struct lkl_external_task_identity identity;
	struct lkl_external_task *child;
	struct lkl_ext_user_regs regs;
	struct lkl_irqtrace_state trace;
	pthread_t poller;
	long action;
	int failed = 0;

	if (lkl_irqtrace_snapshot(&trace) != 0 || trace.site ||
	    start_child("ext-offlease-irq", &child, &regs, &identity))
		return -1;
	atomic_store_explicit(&offlease_poll_stop, false, memory_order_relaxed);
	if (pthread_create(&poller, NULL, poll_projection_waiters, NULL))
		return -1;
	/* The old UP atomic_fetch_add(0) toggles the global IRQ flag from the
	 * unrelated poller. A traced syscall exit must never observe that flag
	 * disabled, even with no Linux waiter registered. */
	for (int i = 0; i < 200000; i++) {
		action = enter_syscall(child, &regs, X64_NR_GETPID,
				       0, 0, 0, 0, 0, 0);
		if (action != LKL_EXT_USER_RESUME || (long)regs.rax != identity.pid) {
			failed = 1;
			break;
		}
	}
	atomic_store_explicit(&offlease_poll_stop, true, memory_order_relaxed);
	if (pthread_join(poller, NULL) ||
	    lkl_irqtrace_snapshot(&trace) != 0 || trace.site) {
		lkl_test_logf("ext-user-entry: off-lease waiter IRQ leak site=%u "
			      "disable_ip=%#llx checkpoint_ip=%#llx\n",
			      trace.site, trace.disable_ip, trace.checkpoint_ip);
		failed = 1;
	}
	action = enter_syscall(child, &regs, X64_NR_EXIT, 0, 0, 0, 0, 0, 0);
	return finish_child(child, action, 0) || failed ? -1 : 0;
}
#else
static int prove_offlease_waiter_irq(void) { return 0; }
#endif

static int lkl_test_ext_user_entry(void)
{
	struct lkl_external_task_identity identity;

	if (lkl_start_kernel("mem=64M loglevel=8") != 0)
		return TEST_FAILURE;
	kernel_started = true;
	/* Claiming PID 1 is deliberately the first post-start kernel operation. */
	if (lkl_external_task_claim_init(&init_task) != 0 ||
	    lkl_external_task_get_identity(init_task, &identity) != 0 ||
	    identity.pid != 1 || build_entry_image() ||
	    write_file(ENTRY_INPUT_PATH, ENTRY_PAYLOAD,
		       sizeof(ENTRY_PAYLOAD) - 1, 0600) ||
	    prove_unentered_child_exit() || prove_entry_table() ||
	    prove_offlease_waiter_irq() ||
	    prove_seccomp_filter() || prove_seccomp_strict())
		return TEST_FAILURE;

	lkl_test_logf("ext-user-entry: getpid/uname/openat/read/write, "
		      "filter, and strict mode passed\n");
	return TEST_SUCCESS;
}

static int lkl_test_stop_kernel(void)
{
	if (!kernel_started)
		return TEST_SUCCESS;
	if (!init_task || lkl_external_task_prepare_halt(init_task) != 0)
		return TEST_FAILURE;
	kernel_started = false;
	return lkl_sys_halt() == 0 ? TEST_SUCCESS : TEST_FAILURE;
}

static struct lkl_test tests[] = {
	LKL_TEST(ext_user_entry),
	LKL_TEST(stop_kernel),
};

int main(void)
{
	int result;

	lkl_host_ops.print = lkl_test_log;
	if (lkl_init(&lkl_host_ops) < 0) {
		printf("%s\n", lkl_test_get_log());
		return EXIT_FAILURE;
	}
	result = lkl_test_run(tests, sizeof(tests) / sizeof(tests[0]),
			      "ext-user-entry");
	lkl_cleanup();
	return result;
}
