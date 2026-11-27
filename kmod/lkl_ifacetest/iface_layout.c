/* Native KABI layout and constant checks. */
#include <sys/param.h>
#include <sys/errno.h>
#include <sys/systm.h>
#include <sys/proc.h>
#include <sys/kernel.h>
#include <sys/lock.h>
#include <sys/mutex.h>
#include <sys/sx.h>
#include <sys/callout.h>
#include <sys/signalvar.h>
#include <sys/ucred.h>
#include <sys/sched.h>
#include <sys/sysent.h>
#include <sys/syscallsubr.h>
#include <sys/pcpu.h>
#include <sys/uio.h>
#include <sys/malloc.h>
#include <sys/file.h>
#include <sys/socket.h>
#include <sys/socketvar.h>
#include <sys/mbuf.h>
#include <netinet/in.h>
#include <vm/vm.h>
#include <vm/pmap.h>
#include <vm/vm_page.h>
#include <vm/vm_map.h>
#include <machine/pcb.h>
#include <machine/frame.h>
#include <machine/trap.h>
#include <machine/segments.h>
#include <machine/md_var.h>

#include "iface_internal.h"
#include "iface_shared_cases.h"
#include "../lkl_loader/lkl_compat110.h"

/* sys/amd64/amd64/sys_machdep.c (both tiers): machdep.max_ldt_segment, the native LDT size (kabi constant LDT_MAX). */
extern int max_ldt_segment;

/* Match the native provider's FreeBSD 11 executable-heap adaptation. */
#ifndef M_EXEC
#define M_EXEC 0
#endif

struct iface_layout_case {
	const char *id;
	size_t kabi_member;
	lkl_u32 native_value;
};

/* These are deliberately identical to lkl_tables.c's optional providers. */
enum iface_native_optional_offsets {
	iface_optional_sysentvec_sv_onexit = LKL_KABI_ABSENT,
	iface_optional_sysentvec_sv_ontdexit = LKL_KABI_ABSENT,
	iface_optional_sysentvec_sv_onexec = LKL_KABI_ABSENT,
	iface_optional_sysentvec_sv_thread_detach =
	    __offsetof(struct sysentvec, sv_thread_detach),
	iface_optional_thread_td_rb_list =
	    __offsetof(struct thread, td_rb_list),
	iface_optional_thread_td_rbp_list =
	    __offsetof(struct thread, td_rbp_list),
	iface_optional_thread_td_rb_inact =
	    __offsetof(struct thread, td_rb_inact),
	iface_optional_thread_td_uticks =
	    __offsetof(struct thread, td_uticks),
	iface_optional_proc_p_handler = LKL_KABI_ABSENT,
	iface_optional_mbuf_m_next = __offsetof(struct mbuf, m_next),
	iface_optional_mbuf_m_data = __offsetof(struct mbuf, m_data),
	iface_optional_mbuf_m_len = __offsetof(struct mbuf, m_len),
	iface_optional_thread_td_sa = LKL_OFF(thread, td_sa),
	iface_optional_fork_req_fr_flags2 = LKL_OFF(fork_req, fr_flags2),
#if __FreeBSD_version >= 1400000
	iface_optional_syscall_args_narg = LKL_KABI_ABSENT,
	iface_optional_syscall_args_original_code =
	    __offsetof(struct syscall_args, original_code),
#else
	iface_optional_syscall_args_narg =
	    __offsetof(struct syscall_args, narg),
	iface_optional_syscall_args_original_code = LKL_KABI_ABSENT,
#endif
};

#define IFACE_OFFSET_CASE(s, f) \
	{ "kabi.offset." #s "." #f, \
	    __offsetof(struct lkl_kabi, s##_##f), \
	    LKL_OFF(s, f) },
static const struct iface_layout_case iface_offset_cases[] = {
	LKL_KABI_OFFSETS(IFACE_OFFSET_CASE)
};
#undef IFACE_OFFSET_CASE

#define IFACE_OPTIONAL_CASE(s, f) \
	{ "kabi.offset." #s "." #f, \
	    __offsetof(struct lkl_kabi, s##_##f), \
	    iface_optional_##s##_##f },
static const struct iface_layout_case iface_optional_cases[] = {
	LKL_KABI_OPTIONAL_OFFSETS(IFACE_OPTIONAL_CASE)
};
#undef IFACE_OPTIONAL_CASE

#define IFACE_SIZE_CASE(s) \
	{ "kabi.size." #s, __offsetof(struct lkl_kabi, sizeof_##s), \
	    sizeof(struct s) },
static const struct iface_layout_case iface_size_cases[] = {
	LKL_KABI_SIZES(IFACE_SIZE_CASE)
};
#undef IFACE_SIZE_CASE

static lkl_u32
iface_kabi_member(const struct lkl_kabi *kabi, size_t member)
{
	return (*(const lkl_u32 *)((const char *)kabi + member));
}

static void
iface_layout_live_semantics(const char *id, struct iface_context *ctx)
{
	struct trapframe *frame, *native_frame;
	struct thread *pcpu_thread, *native_thread;
	struct pcpu *pcpu;
	u_int pcpu_id, native_id;

	if (strcmp(id, "kabi.offset.thread.td_frame") == 0) {
		frame = *(struct trapframe **)((char *)ctx->td +
		    ctx->kabi->thread_td_frame);
		native_frame = ctx->td->td_frame;
		if (!iface_check(ctx, frame != NULL && frame == native_frame,
		    "td_frame does not address the invoking trapframe"))
			return;
		iface_check(ctx, ISPL(frame->tf_cs) == SEL_UPL,
		    "td_frame is not a saved user-mode trapframe");
		return;
	}

	if (strcmp(id, "kabi.offset.pcpu.pc_curthread") == 0) {
		critical_enter();
		pcpu = (struct pcpu *)((char *)PCPU_PTR(curthread) -
		    __offsetof(struct pcpu, pc_curthread));
		pcpu_thread = *(struct thread **)((char *)pcpu +
		    ctx->kabi->pcpu_pc_curthread);
		native_thread = PCPU_GET(curthread);
		critical_exit();
		iface_check(ctx, pcpu_thread == native_thread &&
		    native_thread == ctx->td,
		    "pc_curthread does not identify the invoking thread");
		return;
	}

	if (strcmp(id, "kabi.offset.pcpu.pc_cpuid") == 0) {
		critical_enter();
		pcpu = (struct pcpu *)((char *)PCPU_PTR(curthread) -
		    __offsetof(struct pcpu, pc_curthread));
		pcpu_id = *(u_int *)((char *)pcpu + ctx->kabi->pcpu_pc_cpuid);
		native_id = PCPU_GET(cpuid);
		critical_exit();
        IFACE_SHARED_CPU_ID(ctx, pcpu_id, native_id);
	}
}

static int
iface_run_layout_case(const char *id, struct iface_context *ctx,
    const struct iface_layout_case *cases, size_t count, const char *failure)
{
	lkl_u32 supplied;
	size_t n;

	for (n = 0; n < count; n++) {
		if (strcmp(id, cases[n].id) != 0)
			continue;
		supplied = iface_kabi_member(ctx->kabi, cases[n].kabi_member);
		ctx->result->observed_errno = 0;
		if (iface_check(ctx, supplied == cases[n].native_value, failure)) {
			snprintf(ctx->result->detail, sizeof(ctx->result->detail),
			    "native=%u supplied=%u", cases[n].native_value, supplied);
			iface_layout_live_semantics(id, ctx);
		}
		return (0);
	}
	return (ENOENT);
}

static int
iface_run_constant(const char *id, struct iface_context *ctx)
{
	lkl_u32 supplied, native_value;

#define LKL_KICK_SIG SIGRTMAX
#define UTICK_NS (stathz > 0 ? 1000000000u / (u_int)stathz : \
    hz > 0 ? 1000000000u / (u_int)hz : 0)
#define SYSENT_NARG_SIZE sizeof(((struct sysent *)0)->sy_narg)
#define SYSENT_FLAGS_SIZE sizeof(((struct sysent *)0)->sy_flags)
#define UFSSEL _ufssel
#define UGSSEL _ugssel
#define LDT_MAX max_ldt_segment
#define UCODESEL _ucodesel
#define UDATASEL _udatasel
#if __FreeBSD_version < 1400000
#define SRQ_HOLDTD 0
#endif
#define IFACE_CONSTANT_CASE(c) \
	if (strcmp(id, "kabi.constant." #c) == 0) { \
		supplied = ctx->kabi->k_##c; \
		native_value = (lkl_u32)(c); \
		ctx->result->observed_errno = 0; \
		if (iface_check(ctx, supplied == native_value, \
		    "kabi constant differs from native kernel value")) { \
			snprintf(ctx->result->detail, sizeof(ctx->result->detail), \
			    "native=%u supplied=%u", native_value, supplied); \
		} \
		return (0); \
	}
	LKL_KABI_CONSTS(IFACE_CONSTANT_CASE)
#undef IFACE_CONSTANT_CASE
#if __FreeBSD_version < 1400000
#undef SRQ_HOLDTD
#endif
#undef UDATASEL
#undef LDT_MAX
#undef UCODESEL
#undef UGSSEL
#undef UFSSEL
#undef SYSENT_FLAGS_SIZE
#undef SYSENT_NARG_SIZE
#undef UTICK_NS
#undef LKL_KICK_SIG
	return (ENOENT);
}

int
iface_run_layout(const char *id, struct iface_context *ctx)
{
	int error;

	error = iface_run_layout_case(id, ctx, iface_offset_cases,
	    nitems(iface_offset_cases),
	    "kabi offset differs from native structure layout");
	if (error != ENOENT)
		return (error);
	error = iface_run_layout_case(id, ctx, iface_optional_cases,
	    nitems(iface_optional_cases),
	    "optional kabi offset differs from native provider policy");
	if (error != ENOENT)
		return (error);
	error = iface_run_layout_case(id, ctx, iface_size_cases,
	    nitems(iface_size_cases),
	    "kabi size differs from native structure size");
	if (error != ENOENT)
		return (error);
	return (iface_run_constant(id, ctx));
}
