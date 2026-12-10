/*
 * Inventory inline assumptions, exercised against production declarations,
 * native thread state and, for entry/fault cases, the real guarded test blob.
 * Private layouts share the production type definitions, never test mirrors.
 */
#include "iface_internal.h"
#include "iface_blob_cases.h"
#include "iface_native_coverage.h"
#include "iface_vfs_case.h"
extern int iface_gpu_layout_values(unsigned long *v, int n);
extern int iface_snd_layout_values(unsigned long *v, int n);
#include <sys/errno.h>
#include <sys/pcpu.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/uio.h>
#include <sys/un.h>
#include <sys/sysproto.h>
#include <machine/cpufunc.h>
#include <machine/frame.h>
#include <machine/fpu.h>
#include <machine/pcb.h>
#include <machine/psl.h>
#include <machine/specialreg.h>
#include "../../core/entry/lkl_keep.h"
#include "../../core/frame/frame_uapi.h"
#include "../../core/host/lkl_host.h"
#include "../../core/mm/lkl_mm.h"
#include "../../core/proc/ext_task_if.h"
#include "../../core/vec/ext_user_if.h"
#include "../../core/vec/vec_fast_calc.h"

/* Compile the actual core selection/sync path into this native fixture, with
 * independent test-private KABI and CR4 cache storage.  No kmod state aliases
 * the running core blob; the native kernel's live PCB and MSRs are witnesses. */
#define lkl_core_kabi iface_native_vec_kabi
#define vec_fsgsbase_cache iface_native_vec_fsgsbase_cache
#include "../../core/vec/vec_internal.h"
#undef vec_fsgsbase_cache
#undef lkl_core_kabi
struct lkl_kabi iface_native_vec_kabi;
int iface_native_vec_fsgsbase_cache = -1;

static int
inline_unavailable(struct iface_context *ctx, const char *reason)
{
    strlcpy(ctx->result->detail, reason, sizeof(ctx->result->detail));
    return (EOPNOTSUPP);
}

static bool
inline_ready(struct iface_context *ctx)
{
    struct timespec now;

    if (!iface_check(ctx, ctx->td == curthread,
        "inline operation requires the invoking native thread"))
        return (false);
    ctx->imports->nanouptime(&now);
    return (iface_check(ctx,
        (uint64_t)now.tv_sec * 1000000000ULL + now.tv_nsec < ctx->deadline_ns,
        "inline operation deadline expired before entry"));
}

/* The offset is validated before being used as a %gs memory operand. */
static int
inline_curthread(struct iface_context *ctx)
{
    struct thread *observed;
    struct trapframe *frame;
    struct pcb *pcb;
    uintptr_t onfault;
    u_int cpu, native_cpu, nesting, entered;
    bool stable;

    if (!inline_ready(ctx))
        return (0);
    if (!iface_check(ctx,
        ctx->kabi->pcpu_pc_curthread == __offsetof(struct pcpu, pc_curthread) &&
        ctx->kabi->pcpu_pc_cpuid == __offsetof(struct pcpu, pc_cpuid) &&
        ctx->kabi->thread_td_pcb == __offsetof(struct thread, td_pcb) &&
        ctx->kabi->thread_td_frame == __offsetof(struct thread, td_frame),
        "native PCPU/thread offsets differ from the production binding"))
        return (0);
    nesting = curthread->td_critnest;
    (ctx->imports->critical_enter)();
    entered = curthread->td_critnest;
    __asm__ volatile("movq %%gs:(%1), %0" : "=r"(observed) :
        "r"((uintptr_t)ctx->kabi->pcpu_pc_curthread));
    __asm__ volatile("movl %%gs:(%1), %0" : "=r"(cpu) :
        "r"((uintptr_t)ctx->kabi->pcpu_pc_cpuid));
    native_cpu = PCPU_GET(cpuid);
    stable = observed == PCPU_GET(curthread) && observed == ctx->td &&
        cpu == native_cpu && cpu == (u_int)curthread->td_oncpu;
    (ctx->imports->critical_exit)();
    iface_check(ctx, entered == nesting + 1 && curthread->td_critnest == nesting,
        "native critical section did not balance its nesting");
    iface_check(ctx, stable, "%gs thread/CPU disagree with live native PCPU");

    /* Inspect the live ioctl frame/PCB without changing user return state. */
    memcpy(&frame, (const char *)ctx->td + ctx->kabi->thread_td_frame,
        sizeof(frame));
    memcpy(&pcb, (const char *)ctx->td + ctx->kabi->thread_td_pcb, sizeof(pcb));
    if (!iface_check(ctx, frame != NULL && frame == ctx->td->td_frame &&
        pcb != NULL && pcb == ctx->td->td_pcb,
        "invoking thread has no matching live frame/PCB"))
        return (0);
    iface_check(ctx, (frame->tf_cs & 3) == 3,
        "RUN was not entered from a user trapframe");
    if (iface_check(ctx, ctx->kabi->pcb_pcb_onfault ==
        __offsetof(struct pcb, pcb_onfault), "pcb_onfault offset differs")) {
        memcpy(&onfault, (const char *)pcb + ctx->kabi->pcb_pcb_onfault,
            sizeof(onfault));
        iface_check(ctx, onfault == (uintptr_t)pcb->pcb_onfault,
            "live pcb_onfault read differs from the native field");
    }
    return (0);
}

enum inline_string_kind {
    INLINE_COPY, INLINE_ZERO, INLINE_SET, INLINE_FORWARD, INLINE_BACKWARD
};

static int
inline_string(struct iface_context *ctx, enum inline_string_kind kind)
{
    static const size_t lengths[] = { 0, 1, 31, 32 };
    unsigned char src[64], dst[64], expected[64];
    void *to;
    const void *from;
    size_t n, i, k, count;
    u_long flags;

    if (!inline_ready(ctx))
        return (0);
    if (!iface_check(ctx, (read_rflags() & PSL_D) == 0,
        "kernel entered string operation with DF set"))
        return (0);
    for (k = 0; k < nitems(lengths); k++) {
        n = lengths[k];
        for (i = 0; i < sizeof(src); i++) {
            src[i] = (unsigned char)(i + 1);
            dst[i] = expected[i] = (unsigned char)(sizeof(src) - i);
        }
        if (kind == INLINE_BACKWARD) {
            for (i = 0; i < n; i++)
                expected[8 + i] = dst[1 + i];
            /* Do not form a pointer before the array for a zero-length move. */
            to = dst + 8 + (n == 0 ? 0 : n - 1);
            from = dst + 1 + (n == 0 ? 0 : n - 1);
            count = n;
            __asm__ volatile("std\n\trep movsb\n\tcld"
                : "+D"(to), "+S"(from), "+c"(count) : : "memory", "cc");
        } else {
            for (i = 0; i < n; i++)
                expected[16 + i] = kind == INLINE_ZERO ? 0 :
                    kind == INLINE_SET ? 0xa5 : src[1 + i];
            to = dst + 16;
            from = src + 1;
            count = n;
            switch (kind) {
            case INLINE_COPY:
                lkl_copy(to, from, count);
                break;
            case INLINE_ZERO:
                lkl_zero(to, count);
                break;
            case INLINE_SET:
                __asm__ volatile("rep stosb" : "+D"(to), "+c"(count)
                    : "a"(0xa5) : "memory");
                break;
            case INLINE_FORWARD:
                __asm__ volatile("rep movsb"
                    : "+D"(to), "+S"(from), "+c"(count) : : "memory");
                break;
            case INLINE_BACKWARD:
                break;
            }
        }
        flags = read_rflags();
        iface_check(ctx, (flags & PSL_D) == 0,
            "string operation did not preserve clear DF");
        iface_check(ctx, memcmp(dst, expected, sizeof(dst)) == 0,
            "string result or surrounding canary differs");
        if (kind == INLINE_FORWARD) {
            /* The second inventory site is memmove's dest-below-src arm. */
            memcpy(expected, dst, sizeof(dst));
            for (i = 0; i < n; i++)
                expected[1 + i] = dst[8 + i];
            to = dst + 1;
            from = dst + 8;
            count = n;
            __asm__ volatile("rep movsb"
                : "+D"(to), "+S"(from), "+c"(count) : : "memory");
            iface_check(ctx, memcmp(dst, expected, sizeof(dst)) == 0 &&
                (read_rflags() & PSL_D) == 0,
                "forward overlapping move or DF differs");
        }
    }
    return (0);
}

static int
inline_cpu(struct iface_context *ctx, unsigned leaf, bool xcr)
{
    u_int observed[4], native[4], features[4], maximum[4];
    uint32_t lo, hi;
    uint64_t mask, native_mask;
    bool has_xsave;

    if (!inline_ready(ctx))
        return (0);
    (ctx->imports->critical_enter)();
    cpuid_count(1, 0, features);
    has_xsave = (features[2] & CPUID2_OSXSAVE) != 0;
    cpuid_count(0, 0, maximum);
    if ((xcr || leaf == 0xd) && (!has_xsave || maximum[0] < 0xd)) {
        (ctx->imports->critical_exit)();
        return (inline_unavailable(ctx,
            "proc_xstate.c:36 bypasses XGETBV/leaf D when OSXSAVE is absent"));
    }
    __asm__ volatile("cpuid" : "=a"(observed[0]), "=b"(observed[1]),
        "=c"(observed[2]), "=d"(observed[3]) : "0"(leaf), "2"(0));
    cpuid_count(leaf, 0, native);
    mask = native_mask = 0;
    if (xcr || leaf == 0xd) {
        __asm__ volatile("xgetbv" : "=a"(lo), "=d"(hi) : "c"(0));
        mask = ((uint64_t)hi << 32) | lo;
        native_mask = rxcr(0);
    }
    (ctx->imports->critical_exit)();
    iface_check(ctx, memcmp(observed, native, sizeof(observed)) == 0,
        "inline CPUID differs from the native CPU accessor");
    if (xcr || leaf == 0xd) {
        iface_check(ctx, mask == native_mask && (mask & 3) == 3,
            "XCR0 differs from native accessor or lacks x87/SSE");
        iface_check(ctx, (mask & ~(((uint64_t)observed[3] << 32) |
            observed[0])) == 0, "enabled XCR0 bits absent from CPUID support");
        iface_check(ctx, observed[1] >= sizeof(struct savefpu) +
            sizeof(struct xstate_hdr) && observed[1] <= LKL_ET_XSAVE_MAX &&
            observed[1] <= observed[2],
            "native XSAVE image violates proc_xstate transport size bounds");
    } else {
        iface_check(ctx, (observed[3] & CPUID_FXSR) != 0,
            "native CPU lacks the FXSAVE fallback used by proc_xstate");
    }
    return (0);
}

enum inline_vec_insn {
    INLINE_VEC_CR4, INLINE_VEC_SAVE_CLI, INLINE_VEC_RDFSBASE,
    INLINE_VEC_RDMSR_KGSBASE, INLINE_VEC_STI
};

/* Stock 11.0 leaves CR4.FSGSBASE clear, so RDFSBASE would #UD.  Execute the
 * production header's real CR4 selection and PCB-authoritative path instead;
 * this is a tier-conditional guard proof, never a skipped instruction pass. */
static int
inline_vec_guarded_fsbase(struct iface_context *ctx)
{
    struct pcb *pcb = ctx->td->td_pcb;
    uint64_t before_fs, before_gs, live_fs, live_gs, after_fs, after_gs;
    uint32_t before_flags, after_flags;
    bool disabled;

    if (!iface_check(ctx, pcb != NULL,
        "CR4-off guard has no live native PCB"))
        return (0);
    iface_native_vec_kabi = *ctx->kabi;
    __atomic_store_n(&iface_native_vec_fsgsbase_cache, -1, __ATOMIC_RELAXED);
    (ctx->imports->critical_enter)();
    disabled = (rcr4() & (1UL << 16)) == 0;
    before_fs = pcb->pcb_fsbase;
    before_gs = pcb->pcb_gsbase;
    before_flags = pcb->pcb_flags;
    live_fs = rdmsr(0xc0000100u);             /* independent MSR_FSBASE */
    live_gs = rdmsr(0xc0000102u);             /* independent MSR_KGSBASE */
    if (disabled) {
        disabled = !vec_fsgsbase_enabled();    /* exact cached core policy */
        vec_sync_user_bases(pcb);              /* exact core CR4-off path */
    }
    after_fs = pcb->pcb_fsbase;
    after_gs = pcb->pcb_gsbase;
    after_flags = pcb->pcb_flags;
    (ctx->imports->critical_exit)();
    iface_check(ctx, disabled &&
        __atomic_load_n(&iface_native_vec_fsgsbase_cache,
            __ATOMIC_RELAXED) == 0,
        "core CR4.FSGSBASE guard failed to select PCB-authoritative path");
    iface_check(ctx, before_fs == after_fs && before_gs == after_gs &&
        before_flags == after_flags,
        "core CR4-off path changed authoritative PCB bases or flags");
    iface_check(ctx, before_fs == live_fs && before_gs == live_gs,
        "native PCB bases differ from independent FSBASE/KGSBASE MSRs");
    if (ctx->result->failed_checks == 0)
        strlcpy(ctx->result->detail,
            "mode=guarded-unavailable; authoritative PCB path; CR4.FSGSBASE=0",
            sizeof(ctx->result->detail));
    return (0);
}

/* These are the privileged instructions in vec_sync_user_bases.  Observe the
 * live CPU/MSRs on the invoking native thread, rather than a mirrored fixture.
 * Never execute RDFSBASE until the native kernel has enabled CR4.FSGSBASE. */
static int
inline_vec_cpu(struct iface_context *ctx, enum inline_vec_insn insn)
{
    u_int cpu_info[4];
    uint64_t observed, native, prior, disabled, restored;
    uint32_t lo, hi;

    if (!inline_ready(ctx))
        return (0);
    if (insn == INLINE_VEC_SAVE_CLI || insn == INLINE_VEC_STI) {
        prior = read_rflags();
        if (!iface_check(ctx, (prior & PSL_I) != 0,
            "native ioctl entered without interrupts enabled"))
            return (0);
        /* Nothing that can sleep, take a lock or call iface_check runs with
         * interrupts disabled.  The second instruction is also the STI ID. */
        __asm__ volatile("pushfq\n\tpopq %0\n\tcli" : "=r"(observed) :
            : "memory", "cc");
        disabled = read_rflags();
        __asm__ volatile("sti" : : : "memory");
        restored = read_rflags();
        iface_check(ctx, (observed & PSL_I) != 0 &&
            (disabled & PSL_I) == 0 && (restored & PSL_I) != 0 &&
            (observed & PSL_D) == (restored & PSL_D),
            "native PUSHFQ/CLI/STI failed to preserve IF/DF");
        return (0);
    }
    (ctx->imports->critical_enter)();
    if (insn == INLINE_VEC_CR4) {
        __asm__ volatile("mov %%cr4, %0" : "=r"(observed));
        native = rcr4();
        cpuid_count(7, 0, cpu_info);
        (ctx->imports->critical_exit)();
        iface_check(ctx, observed == native,
            "inline CR4 read differs from native rcr4");
        iface_check(ctx, (observed & (1ULL << 16)) == 0 ||
            (cpu_info[1] & 1U) != 0,
            "native CR4.FSGSBASE enabled without CPU support");
        return (0);
    }
    if (insn == INLINE_VEC_RDFSBASE) {
        if ((rcr4() & (1UL << 16)) == 0) {
            (ctx->imports->critical_exit)();
            return (inline_vec_guarded_fsbase(ctx));
        }
        __asm__ volatile("rdfsbase %0" : "=r"(observed));
        native = rdmsr(0xc0000100u);       /* MSR_FSBASE */
    } else {
        __asm__ volatile("rdmsr" : "=a"(lo), "=d"(hi) :
            "c"(0xc0000102u));           /* MSR_KGSBASE */
        observed = ((uint64_t)hi << 32) | lo;
        native = rdmsr(0xc0000102u);
    }
    (ctx->imports->critical_exit)();
    iface_check(ctx, observed == native,
        insn == INLINE_VEC_RDFSBASE ?
        "inline RDFSBASE differs from native MSR_FSBASE" :
        "inline RDMSR KGSBASE differs from native accessor");
    return (0);
}

static int
inline_timestamp(struct iface_context *ctx, bool ordered)
{
    u_int serial[4], features[4];
    uint32_t lo, hi;
    uint64_t before, observed, after;

    if (!inline_ready(ctx))
        return (0);
    cpuid_count(1, 0, features);
    if ((features[3] & CPUID_TSC) == 0)
        return (inline_unavailable(ctx, "CPU does not advertise RDTSC"));
    (ctx->imports->critical_enter)();
    cpuid_count(0, 0, serial);
    before = rdtsc();
    cpuid_count(0, 0, serial);
    if (ordered)
        observed = fast_rdtsc();
    else {
        __asm__ volatile("rdtsc" : "=a"(lo), "=d"(hi));
        observed = ((uint64_t)hi << 32) | lo;
    }
    cpuid_count(0, 0, serial);
    after = rdtsc();
    (ctx->imports->critical_exit)();
    iface_check(ctx, before <= observed && observed <= after && after > before,
        "inline TSC not bounded by serialized native reads on the same CPU");
    return (0);
}

static int
inline_normalize(struct iface_context *ctx)
{
    struct fast_ts ts;
    int error;

    if (!inline_ready(ctx))
        return (0);
    error = fast_norm(7, 2 * FAST_NSEC_PER_SEC + 11, &ts);
    iface_check(ctx, error == 0 && ts.sec == 9 && ts.nsec == 11,
        "fast_norm quotient/remainder differ");
    error = fast_norm(7, FAST_DIV_MAX_ITER * FAST_NSEC_PER_SEC +
        FAST_NSEC_PER_SEC - 1, &ts);
    iface_check(ctx, error == 0 && ts.sec == 7 + FAST_DIV_MAX_ITER &&
        ts.nsec == FAST_NSEC_PER_SEC - 1, "fast_norm bounded edge differs");
    ts.sec = 7;
    ts.nsec = 11;
    error = fast_norm(7, (FAST_DIV_MAX_ITER + 1) * FAST_NSEC_PER_SEC, &ts);
    iface_check(ctx, error == -1 && ts.sec == 7 && ts.nsec == 11,
        "fast_norm did not reject excessive work without changing output");
    return (0);
}
/*
 * The stock-11.0 loader builds these sysproto argument records before
 * entering sys_fsync/socket/listen/shutdown.  Exercise the real syscall
 * entry with an invalid owned descriptor/address family, then run the
 * corresponding positive, resource-owning native fixture.  Both paths must
 * agree with the independently checked amd64 register-slot layout.
 */
static int
inline_sysproto(const char *id, struct iface_context *ctx)
{
    const uint64_t guard = UINT64_C(0x5e19a8f0d4b762c3);
    const char *native_id;
    char original_id[IFACE_ID_MAX];
    int error, field;
    bool fsync_case, socket_case, listen_case, shutdown_case;
    struct {
        uint64_t before;
        struct fsync_args args;
        uint64_t after;
    } fsync_arg = { .before = guard, .after = ~guard };
    struct {
        uint64_t before;
        struct socket_args args;
        uint64_t after;
    } socket_arg = { .before = guard, .after = ~guard };
    struct {
        uint64_t before;
        struct listen_args args;
        uint64_t after;
    } listen_arg = { .before = guard, .after = ~guard };
    struct {
        uint64_t before;
        struct shutdown_args args;
        uint64_t after;
    } shutdown_arg = { .before = guard, .after = ~guard };

    fsync_case = strcmp(id, "inline.sizeof.fsync_args") == 0 ||
        strcmp(id, "inline.struct.fsync_args.fd") == 0;
    socket_case = strcmp(id, "inline.sizeof.socket_args") == 0 ||
        strcmp(id, "inline.struct.socket_args.domain") == 0 ||
        strcmp(id, "inline.struct.socket_args.type") == 0 ||
        strcmp(id, "inline.struct.socket_args.protocol") == 0;
    listen_case = strcmp(id, "inline.sizeof.listen_args") == 0 ||
        strcmp(id, "inline.struct.listen_args.s") == 0 ||
        strcmp(id, "inline.struct.listen_args.backlog") == 0;
    shutdown_case = strcmp(id, "inline.sizeof.shutdown_args") == 0 ||
        strcmp(id, "inline.struct.shutdown_args.s") == 0 ||
        strcmp(id, "inline.struct.shutdown_args.how") == 0;
    if (!fsync_case && !socket_case && !listen_case && !shutdown_case)
        return (ENOENT);
    if (!inline_ready(ctx))
        return (0);
    if (fsync_case) {
        fsync_arg.args.fd = -1;
        iface_check(ctx, sizeof(fsync_arg.args) == sizeof(register_t) &&
            __offsetof(struct fsync_args, fd) == 0,
            "native fsync_args is not one amd64 syscall slot");
        memcpy(&field, &fsync_arg.args, sizeof(field));
        iface_check(ctx, field == fsync_arg.args.fd,
            "native fsync_args fd does not occupy the first syscall slot");
        error = sys_fsync(ctx->td, &fsync_arg.args);
        native_id = "kimports.kern_fsync";
        iface_check(ctx, error == EBADF &&
            fsync_arg.before == guard && fsync_arg.after == ~guard,
            "sys_fsync did not reject a bad descriptor inside guarded args");
    } else if (socket_case) {
        socket_arg.args.domain = AF_UNSPEC;
        socket_arg.args.type = SOCK_DGRAM | SOCK_NONBLOCK;
        socket_arg.args.protocol = 0;
        iface_check(ctx, sizeof(socket_arg.args) == 3 * sizeof(register_t) &&
            __offsetof(struct socket_args, domain) == 0 &&
            __offsetof(struct socket_args, type) == sizeof(register_t) &&
            __offsetof(struct socket_args, protocol) == 2 * sizeof(register_t),
            "native socket_args fields do not occupy three syscall slots");
        memcpy(&field, (const char *)&socket_arg.args + sizeof(register_t),
            sizeof(field));
        iface_check(ctx, field == socket_arg.args.type,
            "native socket_args type does not round trip through its slot");
        error = sys_socket(ctx->td, &socket_arg.args);
        native_id = "kimports.kern_socket";
        iface_check(ctx, error == EAFNOSUPPORT &&
            socket_arg.before == guard && socket_arg.after == ~guard,
            "sys_socket did not reject AF_UNSPEC inside guarded args");
    } else if (listen_case) {
        listen_arg.args.s = -1;
        listen_arg.args.backlog = 1;
        iface_check(ctx, sizeof(listen_arg.args) == 2 * sizeof(register_t) &&
            __offsetof(struct listen_args, s) == 0 &&
            __offsetof(struct listen_args, backlog) == sizeof(register_t),
            "native listen_args fields do not occupy two syscall slots");
        memcpy(&field, (const char *)&listen_arg.args + sizeof(register_t),
            sizeof(field));
        iface_check(ctx, field == listen_arg.args.backlog,
            "native listen_args backlog does not round trip through its slot");
        error = sys_listen(ctx->td, &listen_arg.args);
        native_id = "kimports.kern_listen";
        iface_check(ctx, error == EBADF &&
            listen_arg.before == guard && listen_arg.after == ~guard,
            "sys_listen did not reject a bad descriptor inside guarded args");
    } else {
        shutdown_arg.args.s = -1;
        shutdown_arg.args.how = SHUT_RDWR;
        iface_check(ctx, sizeof(shutdown_arg.args) == 2 * sizeof(register_t) &&
            __offsetof(struct shutdown_args, s) == 0 &&
            __offsetof(struct shutdown_args, how) == sizeof(register_t),
            "native shutdown_args fields do not occupy two syscall slots");
        memcpy(&field, (const char *)&shutdown_arg.args + sizeof(register_t),
            sizeof(field));
        iface_check(ctx, field == shutdown_arg.args.how,
            "native shutdown_args how does not round trip through its slot");
        error = sys_shutdown(ctx->td, &shutdown_arg.args);
        native_id = "kimports.kern_shutdown";
        iface_check(ctx, error == EBADF &&
            shutdown_arg.before == guard && shutdown_arg.after == ~guard,
            "sys_shutdown did not reject a bad descriptor inside guarded args");
    }
    ctx->result->observed_errno = error;
    if (ctx->result->failed_checks != 0)
        return (0);
    /* The existing owned child checks the positive filesystem/socket result
     * and retires every descriptor; preserve this case's original catalog ID. */
    strlcpy(original_id, ctx->result->id, sizeof(original_id));
    strlcpy(ctx->result->id, native_id, sizeof(ctx->result->id));
    error = iface_run_import(native_id, ctx);
    strlcpy(ctx->result->id, original_id, sizeof(ctx->result->id));
    return (error);
}


int
iface_run_inline(const char *id, struct iface_context *ctx)
{
    char original_id[IFACE_ID_MAX];
    int error;

    /* struct file.f_type / f_flag are read only by the loader's shm_file_info thunk: they run that thunk's native case (DTYPE_SHM discrimination and the
     * FWRITE bit against fstat/F_GETFL), under the import's own ID so the case's resources and gates are the import's. */
    if (strcmp(id, "inline.struct.file.f_type") == 0 || strcmp(id, "inline.struct.file.f_flag") == 0 ||
        strncmp(id, "inline.sizeof.kevent", 20) == 0 || strncmp(id, "inline.struct.kevent", 20) == 0 ||
        strcmp(id, "inline.sizeof.timespec") == 0 || strncmp(id, "inline.struct.timespec.", 23) == 0 ||
        strncmp(id, "inline.struct.socket.", 21) == 0 || strncmp(id, "inline.struct.sockbuf.", 22) == 0) {
        /* struct socket / sockbuf members are touched by the loader's soupcall / solisten thunks' lock sequences: those imports' native cases (the lock proof) run them. */
        const char *native = strncmp(id, "inline.struct.file.", 19) == 0 ? "kimports.shm_file_info" :
            (strcmp(id, "inline.struct.socket.so_lock") == 0 || strcmp(id, "inline.struct.socket.so_options") == 0) ? "kimports.solisten_upcall_set" :
            strncmp(id, "inline.struct.socket", 20) == 0 || strncmp(id, "inline.struct.sockbuf", 21) == 0 ? "kimports.soupcall_set" : "kimports.kq_op";

        strlcpy(original_id, ctx->result->id, sizeof(original_id));
        strlcpy(ctx->result->id, native, sizeof(ctx->result->id));
        error = iface_run_import(native, ctx);
        strlcpy(ctx->result->id, original_id, sizeof(ctx->result->id));
        return (error);
    }
    error = iface_run_native_coverage(id, ctx);
    if (error == ENOENT)
        error = iface_run_vfs_case(id, ctx);
    if (error == ENOENT)
        error = inline_sysproto(id, ctx);
    if (error != ENOENT)
        return (error);

    if (strcmp(id, "inline.core.dev.dev_snd.h.layout_assert.d723f4ecc0e0") == 0) {
        /* The virtio-snd wire structures (dev_snd.h) as THIS tier's native compiler lays them out, against the virtio specification 1.2 section 5.14 sizes and field offsets. */
        static const unsigned long spec[] = {
            16, 4, 8, 12,                       /* virtio_snd_query_info {hdr.code, start_id, count, size} */
            8, 4,                               /* virtio_snd_pcm_hdr {hdr.code, stream_id} */
            24, 4, 8, 12, 16, 20, 21, 22, 23,   /* virtio_snd_pcm_set_params: hdr, buffer_bytes, period_bytes, features, channels, format, rate, padding */
            32, 4, 8, 16, 24, 25, 26,           /* virtio_snd_pcm_info: hda_fn_nid, features, formats, rates, direction, channels_min, channels_max, padding[5] */
            8, 4,                               /* virtio_snd_pcm_status {status, latency_bytes} */
            8, 4                                /* virtio_snd_event {hdr.code, data} */
        };
        unsigned long got[64];
        int n, k;

        n = iface_snd_layout_values(got, 64);
        if (inline_ready(ctx)) {
            iface_check(ctx, n == (int)nitems(spec), "the virtio-snd layout probe and the specification table list different fields");
            for (k = 0; k < n && k < (int)nitems(spec); k++)
                iface_check(ctx, got[k] == spec[k], "a virtio-snd wire structure differs from the virtio specification layout");
        }
        return (0);
    }
    if (strcmp(id, "inline.core.dev.dev_gpu.h.layout_assert.6af1c6ead2d4") == 0) {
        /* The virtio-gpu wire structures (dev_gpu.h) as THIS tier's native compiler lays them out, against the virtio-gpu specification's sizes and field offsets. */
        static const unsigned long spec[] = {
            24, 4, 8, 16, 20,               /* virtio_gpu_ctrl_hdr {type, flags, fence_id, ctx_id, ring_idx, padding[3]} */
            96, 24, 28, 32,                 /* ctx_create: hdr + nlen + context_init + debug_name[64] */
            56, 24, 28, 32, 36, 40, 48,     /* resource_create_blob: hdr + resource_id, blob_mem, blob_flags, nr_entries, blob_id, size */
            40, 32,                         /* resource_map_blob: hdr + resource_id + padding + offset */
            408, 24, 24,                    /* resp_display_info: hdr + 16 x display_one{x, y, w, h, enabled, flags} */
            32, 24,                         /* cmd_submit_3d: hdr + size + padding */
            32, 40, 32, 32, 32              /* get_capset_info, resp_capset_info, get_capset, resource ref, resp_map_info */
        };
        unsigned long got[64];
        int n, k;

        n = iface_gpu_layout_values(got, 64);
        if (inline_ready(ctx)) {
            iface_check(ctx, n == (int)nitems(spec), "the virtio-gpu layout probe and the specification table list different fields");
            for (k = 0; k < n && k < (int)nitems(spec); k++)
                iface_check(ctx, got[k] == spec[k], "a virtio-gpu wire structure differs from the virtio-gpu specification layout");
        }
        return (0);
    }
#define LKI_COUNT_(field) + 1
#define LAYOUT(name, expression, reason) do { \
    if (strcmp(id, (name)) == 0) { \
        if (inline_ready(ctx)) \
            iface_check(ctx, (expression), (reason)); \
        return (0); \
    } \
} while (0)
    /* core/bridge/bridge.c: the socket bridge's private copies of the FreeBSD amd64 msghdr / iovec / sockaddr_un are the native layouts. */
    LAYOUT("inline.core.bridge.bridge.c.layout_assert.c4285c8d11c0",
        sizeof(struct msghdr) == 48 && sizeof(struct iovec) == 16 &&
        __builtin_offsetof(struct msghdr, msg_name) == 0 && __builtin_offsetof(struct msghdr, msg_namelen) == 8 &&
        __builtin_offsetof(struct msghdr, msg_iov) == 16 && __builtin_offsetof(struct msghdr, msg_iovlen) == 24 &&
        __builtin_offsetof(struct msghdr, msg_control) == 32 && __builtin_offsetof(struct msghdr, msg_controllen) == 40 &&
        __builtin_offsetof(struct msghdr, msg_flags) == 44 &&
        __builtin_offsetof(struct iovec, iov_base) == 0 && __builtin_offsetof(struct iovec, iov_len) == 8,
        "fb_msghdr / fb_iovec differ from the native amd64 struct msghdr / struct iovec");
    LAYOUT("inline.core.bridge.bridge.c.layout_assert.996fc4a33390",
        sizeof(struct sockaddr_un) == 106 && __builtin_offsetof(struct sockaddr_un, sun_len) == 0 &&
        __builtin_offsetof(struct sockaddr_un, sun_family) == 1 && __builtin_offsetof(struct sockaddr_un, sun_path) == 2 &&
        sizeof(((struct sockaddr_un *)0)->sun_path) == 104,
        "fb_sockaddr_un differs from the native struct sockaddr_un");
    /* core/dev/dev_gpu_vtest.c: the vtest client's private copies of the same FreeBSD amd64 msghdr / iovec / sockaddr_un are the native layouts too. */
    LAYOUT("inline.core.dev.dev_gpu_vtest.c.layout_assert.c4285c8d11c0",
        sizeof(struct msghdr) == 48 && sizeof(struct iovec) == 16 &&
        __builtin_offsetof(struct msghdr, msg_name) == 0 && __builtin_offsetof(struct msghdr, msg_namelen) == 8 &&
        __builtin_offsetof(struct msghdr, msg_iov) == 16 && __builtin_offsetof(struct msghdr, msg_iovlen) == 24 &&
        __builtin_offsetof(struct msghdr, msg_control) == 32 && __builtin_offsetof(struct msghdr, msg_controllen) == 40 &&
        __builtin_offsetof(struct msghdr, msg_flags) == 44 &&
        __builtin_offsetof(struct iovec, iov_base) == 0 && __builtin_offsetof(struct iovec, iov_len) == 8,
        "the vtest client's fb_msghdr / fb_iovec differ from the native amd64 struct msghdr / struct iovec");
    LAYOUT("inline.core.dev.dev_gpu_vtest.c.layout_assert.996fc4a33390",
        sizeof(struct sockaddr_un) == 106 && __builtin_offsetof(struct sockaddr_un, sun_len) == 0 &&
        __builtin_offsetof(struct sockaddr_un, sun_family) == 1 && __builtin_offsetof(struct sockaddr_un, sun_path) == 2 &&
        sizeof(((struct sockaddr_un *)0)->sun_path) == 104,
        "the vtest client's fb_sockaddr_un differs from the native struct sockaddr_un");
    LAYOUT("inline.core.dev.dev_snd_pa.c.layout_assert.c4285c8d11c0",
        sizeof(struct msghdr) == 48 && sizeof(struct iovec) == 16 &&
        __builtin_offsetof(struct msghdr, msg_name) == 0 && __builtin_offsetof(struct msghdr, msg_namelen) == 8 &&
        __builtin_offsetof(struct msghdr, msg_iov) == 16 && __builtin_offsetof(struct msghdr, msg_iovlen) == 24 &&
        __builtin_offsetof(struct msghdr, msg_control) == 32 && __builtin_offsetof(struct msghdr, msg_controllen) == 40 &&
        __builtin_offsetof(struct msghdr, msg_flags) == 44 &&
        __builtin_offsetof(struct iovec, iov_base) == 0 && __builtin_offsetof(struct iovec, iov_len) == 8,
        "the PulseAudio client's fb_msghdr / fb_iovec differ from the native amd64 struct msghdr / struct iovec");
    LAYOUT("inline.core.dev.dev_snd_pa.c.layout_assert.996fc4a33390",
        sizeof(struct sockaddr_un) == 106 && __builtin_offsetof(struct sockaddr_un, sun_len) == 0 &&
        __builtin_offsetof(struct sockaddr_un, sun_family) == 1 && __builtin_offsetof(struct sockaddr_un, sun_path) == 2 &&
        sizeof(((struct sockaddr_un *)0)->sun_path) == 104,
        "the PulseAudio client's fb_sockaddr_un differs from the native struct sockaddr_un");
    LAYOUT("inline.core.entry.blob_header.c.layout_assert.1310cdff5eb8",
        __builtin_offsetof(struct lkl_blob_header, reloc_off) == 112, "H_RELOC_OFF");
    LAYOUT("inline.core.entry.blob_header.c.layout_assert.430533451a75",
        __builtin_offsetof(struct lkl_blob_header, reloc_count) == 120, "H_RELOC_COUNT");
    LAYOUT("inline.core.entry.blob_header.c.layout_assert.9144598307b0",
        LKL_BLOB_MAGIC == 0x0045524F434C4B4CULL, "entry.S magic");
    LAYOUT("inline.core.entry.blob_header.c.layout_assert.a2ea253c8d33",
        __builtin_offsetof(struct lkl_blob_header, version) == 8, "H_VERSION");
    LAYOUT("inline.core.entry.blob_header.c.layout_assert.a539ee481de9",
        __builtin_offsetof(struct lkl_blob_header, relocated_base) == 152, "H_RELOCATED");
    LAYOUT("inline.core.entry.blob_header.c.layout_assert.a6aa521dbcd0",
        LKL_BLOB_ALIGN == 16384u && LKL_CORE_ABI_VERSION == 2u, "entry.S constants");
    LAYOUT("inline.core.entry.blob_header.c.layout_assert.aabace2d1672",
        __builtin_offsetof(struct lkl_blob_header, magic) == 0, "H_MAGIC");
    LAYOUT("inline.core.entry.blob_header.c.layout_assert.c63c83f7531a",
        __builtin_offsetof(struct lkl_blob_header, total_size) == 40, "H_TOTAL_SIZE");
    LAYOUT("inline.core.entry.blob_header.c.layout_assert.e90bf7167352",
        sizeof(struct lkl_blob_header) <= 512, "entry.S HDR_MIN is 512");
    LAYOUT("inline.core.entry.blob_header.c.layout_assert.e924c9410f86",
        __builtin_offsetof(struct lkl_blob_header, image_size) == 32, "H_IMAGE_SIZE");
    LAYOUT("inline.core.entry.fault.c.layout_assert.27794692e39f",
        LKL_HOST_DEAD_FAULT == 3, "fault.c pad passes 3");
    LAYOUT("inline.core.entry.keep.c.layout_assert.f07d254917ee",
        __builtin_offsetof(struct lkl_keep, reloc_state) == 0, "entry.S gate word");
    LAYOUT("inline.core.frame.frame_uapi.h.layout_assert.05d99ebe195c",
        sizeof(struct fx_crtc) == 104, "drm_mode_crtc");
    LAYOUT("inline.core.frame.frame_uapi.h.layout_assert.0c9b026db598",
        sizeof(struct fx_fb_cmd) == 28, "drm_mode_fb_cmd");
    LAYOUT("inline.core.frame.frame_uapi.h.layout_assert.383a50480989",
        sizeof(struct fx_card_res) == 64, "drm_mode_card_res");
    LAYOUT("inline.core.frame.frame_uapi.h.layout_assert.4c8e92d3cf76",
        sizeof(struct fx_gem_close) == 8, "drm_gem_close");
    LAYOUT("inline.core.frame.frame_uapi.h.layout_assert.87f73186a32d",
        sizeof(struct fx_modeinfo) == 68, "drm_mode_modeinfo");
    LAYOUT("inline.core.frame.frame_uapi.h.layout_assert.f778bb661cc3",
        sizeof(struct fx_map_dumb) == 16, "drm_mode_map_dumb");
    LAYOUT("inline.core.host.host_ops.c.layout_assert.ace19d7697df",
        sizeof(struct lkl_host_jb) <= sizeof(((struct lkl_jmp_buf *)0)->buf), "jmp buffer");
    LAYOUT("inline.core.include.lkl_core_abi.h.layout_assert.71f18ff0202b",
        sizeof(struct lkl_trace_event) == 128, "lkl_trace_event layout");
    LAYOUT("inline.core.include.lkl_core_abi.h.layout_assert.93562a4e2e4c",
        sizeof(struct lkl_snap_task) == 168, "lkl_snap_task layout");
    LAYOUT("inline.core.include.lkl_core_abi.h.layout_assert.95c4d265ed3b",
        sizeof(lkl_u64) == 8 && sizeof(lkl_u32) == 4, "type widths");
    LAYOUT("inline.core.include.lkl_core_abi.h.layout_assert.a08ee17e0d59",
        sizeof(struct lkl_blob_header) % 8 == 0, "header is u64 aligned");
    LAYOUT("inline.core.include.lkl_core_abi.h.layout_assert.add497dbd4ae",
        sizeof(struct lkl_snap_census_task) == 192, "lkl_snap_census_task layout");
    LAYOUT("inline.core.include.lkl_core_abi.h.layout_assert.be57c418721c",
        sizeof(void *) == 8, "LKL core ABI is LP64 only");
    LAYOUT("inline.core.include.lkl_core_abi.h.layout_assert.cdbc7154d2df",
        sizeof(struct lkl_sys_ctl_args) == 16, "sysent arg slots");
    LAYOUT("inline.core.include.lkl_core_abi.h.layout_assert.e3045edd50fe",
        sizeof(struct lkl_ctl_console_args) == 48, "lkl_ctl_console_args layout");
    LAYOUT("inline.core.include.lkl_core_abi.h.layout_assert.f8604ff88440",
        sizeof(struct lkl_reloc) == 16, "reloc entry");
    LAYOUT("inline.core.include.lkl_kimports.h.layout_assert.ab7939de6abc",
        __builtin_offsetof(struct lkl_kimports, reserved) == __builtin_offsetof(struct lkl_kimports, reserved0) + 4 + 8 * (0 LKL_KIMPORTS_REQUIRED(LKI_COUNT_) LKL_KIMPORTS_OPTIONAL(LKI_COUNT_) - 1), "LKL_KIMPORTS_REQUIRED/OPTIONAL must list every kimports field exactly once");
    LAYOUT("inline.core.include.lkl_vdso_abi.h.layout_assert.106d646bb516",
        __builtin_offsetof(struct lkl_vdso_data, basetime) == 32, "basetime");
    LAYOUT("inline.core.include.lkl_vdso_abi.h.layout_assert.4a068ca167b0",
        __builtin_offsetof(struct lkl_vdso_data, tsc_base) == 240, "arch_data");
    LAYOUT("inline.core.include.lkl_vdso_abi.h.layout_assert.74683d563d76",
        sizeof(struct lkl_vdso_data) == 272, "struct vdso_data + LKL arch data");
    LAYOUT("inline.core.include.lkl_vdso_abi.h.layout_assert.7e1b6071dcc1",
        __builtin_offsetof(struct lkl_vdso_data, tz_minuteswest) == 224, "tz");
    LAYOUT("inline.core.mm.lkl_mm.h.layout_assert.c845a2ea214b",
        sizeof(struct lkl_mm_projection) == 48, "mirror of struct lkl_ext_user_projection");
    LAYOUT("inline.core.net.net_sock.c.layout_assert.c4285c8d11c0",
        sizeof(struct msghdr) == 48 && sizeof(struct iovec) == 16 && ctx->kabi->sizeof_msghdr == sizeof(struct msghdr) && ctx->kabi->sizeof_iovec == sizeof(struct iovec), "amd64 msghdr/iovec");
    LAYOUT("inline.core.proc.ext_task_if.h.layout_assert.19873d4900bf",
        __builtin_offsetof(struct lkl_et_xstate, data) == 64, "xstate data offset");
    LAYOUT("inline.core.proc.ext_task_if.h.layout_assert.489b426f3a22",
        sizeof(struct lkl_et_wait_result) == 320, "wait result");
    LAYOUT("inline.core.proc.ext_task_if.h.layout_assert.1fff6fbfd49f",
        sizeof(struct lkl_et_lifecycle) == 40 + 25 * 8 && __builtin_offsetof(struct lkl_et_lifecycle, regs) == 40, "lifecycle");
    LAYOUT("inline.core.proc.ext_task_if.h.layout_assert.b4753e023731",
        sizeof(struct lkl_et_siginfo) == 40, "siginfo");
    LAYOUT("inline.core.vec.ext_user_if.h.layout_assert.7193060cab69",
        __builtin_offsetof(struct lkl_vec_siginfo, address) == 32 && sizeof(struct lkl_vec_siginfo) == 40, "lkl_external_siginfo layout");
    LAYOUT("inline.core.vec.lkl_vec.h.layout_assert.42b6f37f3200",
        sizeof(struct lkl_vec_segemu) == 32 && __builtin_offsetof(struct lkl_vec_segemu, kind) == 0 && __builtin_offsetof(struct lkl_vec_segemu, len) == 4 &&
        __builtin_offsetof(struct lkl_vec_segemu, flags) == 8 && __builtin_offsetof(struct lkl_vec_segemu, ea) == 16 && __builtin_offsetof(struct lkl_vec_segemu, value) == 24,
        "lkl_ext_user_segemu layout");
    LAYOUT("inline.core.vec.lkl_vec.h.layout_assert.bb573b07d72f",
        sizeof(struct lkl_vec_regs) == 25 * 8, "lkl_ext_user_regs layout");

#undef LAYOUT
#undef LKI_COUNT_
    if (strcmp(id, "inline.core.dev.dev_env.c.assembly.7ab4edd10524") == 0 ||
        strcmp(id, "inline.core.host.host_internal.h.assembly.0df39ef7e942") == 0 ||
        strcmp(id, "inline.core.vec.vec_internal.h.assembly.0c8f8d82fe40") == 0)
        return (inline_curthread(ctx));
    if (strcmp(id, "inline.core.entry.lkl_keep.h.assembly.8900ca0cbf9c") == 0)
        return (inline_string(ctx, INLINE_COPY));
    if (strcmp(id, "inline.core.entry.lkl_keep.h.assembly.e0baf5f46bd1") == 0)
        return (inline_string(ctx, INLINE_ZERO));
    if (strcmp(id, "inline.core.host.host_str.c.assembly.350b20c77f71") == 0)
        return (inline_string(ctx, INLINE_SET));
    if (strcmp(id, "inline.core.host.host_str.c.assembly.9566f7499164") == 0)
        return (inline_string(ctx, INLINE_FORWARD));
    if (strcmp(id, "inline.core.host.host_str.c.assembly.d51cdd44dcea") == 0)
        return (inline_string(ctx, INLINE_BACKWARD));
    if (strcmp(id, "inline.core.proc.proc_xstate.c.assembly.60d0e5d8baa5") == 0)
        return (inline_cpu(ctx, 0xd, true));
    if (strcmp(id, "inline.core.proc.proc_xstate.c.assembly.a30569bb8c9d") == 0)
        return (inline_cpu(ctx, 0xd, false));
    if (strcmp(id, "inline.core.proc.proc_xstate.c.assembly.b9b2548b0445") == 0)
        return (inline_cpu(ctx, 1, false));
    if (strcmp(id, "inline.core.vec.vec_dispatch.c.assembly.aa3f91298729") == 0 ||
        strcmp(id, "inline.core.vec.vec_trace.c.assembly.aa3f91298729") == 0)
        return (inline_timestamp(ctx, false));
    if (strcmp(id, "inline.core.vec.vec_fast_calc.h.assembly.5a4df3583ac0") == 0)
        return (inline_timestamp(ctx, true));
    if (strcmp(id, "inline.core.vec.vec_fast_calc.h.assembly.58cd31053f68") == 0)
        return (inline_normalize(ctx));
    if (strcmp(id, "inline.core.vec.vec_internal.h.assembly.ec933fc91735") == 0)
        return (inline_vec_cpu(ctx, INLINE_VEC_CR4));
    if (strcmp(id, "inline.core.vec.vec_internal.h.assembly.324a52c4928c") == 0)
        return (inline_vec_cpu(ctx, INLINE_VEC_SAVE_CLI));
    if (strcmp(id, "inline.core.vec.vec_internal.h.assembly.631d2df8efd0") == 0)
        return (inline_vec_cpu(ctx, INLINE_VEC_RDFSBASE));
    if (strcmp(id, "inline.core.vec.vec_internal.h.assembly.694de5fd14bd") == 0)
        return (inline_vec_cpu(ctx, INLINE_VEC_RDMSR_KGSBASE));
    if (strcmp(id, "inline.core.vec.vec_internal.h.assembly.94060154cefd") == 0)
        return (inline_vec_cpu(ctx, INLINE_VEC_STI));
    error = iface_run_entry_layouts(id, ctx);
    if (error == ENOENT)
        error = iface_run_hostvec_layouts(id, ctx);
    if (error == ENOENT)
        error = iface_run_jmp(id, ctx);
    if (error == ENOENT)
        error = iface_run_blob(id, ctx);
    if (error != ENOENT)
        return (error);
    return (ENOENT);
}
