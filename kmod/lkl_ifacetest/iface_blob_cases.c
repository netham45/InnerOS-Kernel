/*
 * Real sealed-blob cases: entry.S, fault.c's pcb_onfault pad and test_k1.c's
 * #GP asm.  Each one runs the REAL production loader and blob:
 *
 *   - the image is the one lkl_loader.ko read from /boot/modules/lkl-core.bin,
 *     entered through the loader's own blob_ctl pointer (kernel pointers,
 *     LKL_CALL_KERNEL, under the loader's loader_lock, no ATTACH and therefore
 *     no user vector touched; see kmod/lkl_loader/lkl_loader_test.h);
 *   - the fault cases BOOT a bare core (no disks, no processes) with the
 *     production loader's tables and drive the blob's existing
 *     LKL_CTL_TEST_FAULT, i.e. the real lkl_core_guarded private stack, the
 *     real lkl_host_entry_run that arms td_pcb->pcb_onfault and the real
 *     lkl_fault_pad -> lkl_fault_note -> lkl_host_dead(FAULT) unwind.  Nothing
 *     is copied, simulated or fabricated: the assertions read the architectural
 *     trap frame the blob itself wrote into its log ring.
 *
 * Fixture ownership.  The case owns its loader: on the isolation supervisor it
 * kldloads /boot/modules/lkl_loader.ko (explicit path; the loader reads
 * /boot/modules/lkl-core.bin), takes a linker reference and the loader lease,
 * runs, drains the core, drops the lease and reference, waits for the blob's
 * kproc "lkl" to vanish and kldunloads the loader again (whose MOD_UNLOAD
 * re-validates the drain).  Every ID therefore starts from a freshly loaded
 * loader with no manual step, so category/--all runs work.  A loader loaded by
 * anybody else is never touched: it is a failed precondition.  lkl_ifacetest
 * has no static dependency on lkl_loader, so unrelated cases need no blob.
 *
 * Fresh-core rule.  The core has no way back from DEAD except RESET, and RESET
 * is deliberately NOT used: it would hide an undrained core.  Each case gets a
 * new loader instead.  A case that fails to drain leaves its loader loaded as
 * preserved evidence; later blob cases then fail the foreign-loader precondition
 * until that loader is kldunloaded.
 *
 * Execution and cancellation.  The whole fixture runs through
 * iface_isolation_run_owned on the persistent supervisor, never on the ioctl
 * thread: the CLI's wait is signal/deadline interruptible, and the job, its
 * control hold, the loader reference/lease and the result copy stay owned until
 * the cleanup (HALT, drain proof, lease/reference release, kproc wait,
 * kldunload) has really finished, even after the CLI died or timed out.  The
 * native BOOT/HALT calls themselves are not interruptible (SIGKILL does not
 * interrupt their uninterruptible waits).  Checkpoints (setup / fixture /
 * running / finish) honour the control plane, submitter interruption and the
 * job deadline; a cancelled case skips every optional step, still runs the
 * whole cleanup and is reported FAILED.
 */
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/kernel.h>
#include <sys/errno.h>
#include <sys/linker.h>
#include <sys/lock.h>
#include <sys/malloc.h>
#include <sys/module.h>
#include <sys/mutex.h>
#include <sys/proc.h>
#include <sys/sx.h>
#include <sys/syscallsubr.h>
#include <sys/syscall.h>
#include <sys/sysent.h>
#include <sys/time.h>
#include <machine/pcb.h>
#include <machine/trap.h>
#include "iface_internal.h"
#include "iface_control.h"
#include "iface_isolation.h"
#include "iface_blob_cases.h"
#include "../lkl_loader/lkl_loader.h"
#include "../lkl_loader/lkl_loader_test.h"
#include "../../core/include/lkl_core_test_abi.h"
#include "../../core/host/lkl_host.h"

#define BF_ID_ENTRY	"inline.core.entry.entry.S"
#define BF_ID_PAD	"inline.core.entry.fault.c.assembly.cff9572afccb"
#define BF_ID_GP	"inline.core.entry.test_k1.c.assembly.5bc7efcc5760"

#define BF_RAM_BYTES	(64ULL << 20)	/* BOOT's minimum accepted by the drivers */
#define BF_LOG_CAP	(264U * 1024U)	/* 2048 ring entries x 118 payload bytes + slack */
#define BF_LOG_CHUNK	(16U * 1024U)
#define BF_HALT_MS	5000U	/* HALT/teardown timeout; cleanup ignores the case deadline */
#define BF_KPROC_WAIT_MS 3000
#define BF_LOADER_PATH	"/boot/modules/lkl_loader.ko"
#define BF_BLOB_PATH	"/boot/modules/lkl-core.bin"	/* read by the loader itself */

/* kproc_create forks proc0, whose null_sysvec cannot satisfy INIT. Keep an
 * exact, module-owned copy of the real native user ABI, not a made-up vector.
 * The global native sysent table and its kernel ABI metadata remain native.
 * The isolation job pins this module until the worker restores its old ABI. */
static struct sysentvec bf_native_profile;
static bool bf_native_profile_ready;

void
iface_blob_native_context_init(struct thread *td)
{
    struct sysentvec *source;
    struct proc *p;

    bf_native_profile_ready = false;
    if (td == NULL || (p = td->td_proc) == NULL)
        return;
    PROC_LOCK(p);
    source = p->p_sysent;
    if (source != NULL && source->sv_table == sysent &&
        source->sv_size == SYS_MAXSYSCALL) {
        bf_native_profile = *source;
        bf_native_profile_ready = true;
    }
    PROC_UNLOCK(p);
}

/* M_IFACETEST is declared by lkl_loader.h (this module compiles with -DM_LKL=M_IFACETEST). */

/* ---- register-contract probe -------------------------------------------- */

/*
 * Calls entry(td, op, arg, cf) with the System V convention, after loading
 * distinct sentinels into every callee-saved register, and records what the
 * callee left behind.  entry.S must preserve rbx, rbp, r12-r15 and rsp and
 * must deliver td/op/arg/cf unchanged (also across its first-use relocation
 * gate, which pushes and pops them around a nested call).  The record offsets
 * are pinned by the static asserts below.
 */
#define BF_S_RBX	0x1badb002c0ffee01ULL
#define BF_S_R12	0x2badb002c0ffee02ULL
#define BF_S_R13	0x3badb002c0ffee03ULL
#define BF_S_R14	0x4badb002c0ffee04ULL
#define BF_S_R15	0x5badb002c0ffee05ULL

struct bf_probe {
    uint64_t rbx, r12, r13, r14, r15;
    uint64_t rbp_before, rbp_after;
    uint64_t rsp_before, rsp_after;
    int32_t rc;
    uint32_t pad;
};
_Static_assert(__offsetof(struct bf_probe, r12) == 8 &&
    __offsetof(struct bf_probe, r13) == 16 &&
    __offsetof(struct bf_probe, r14) == 24 &&
    __offsetof(struct bf_probe, r15) == 32 &&
    __offsetof(struct bf_probe, rbp_before) == 40 &&
    __offsetof(struct bf_probe, rbp_after) == 48 &&
    __offsetof(struct bf_probe, rsp_before) == 56 &&
    __offsetof(struct bf_probe, rsp_after) == 64 &&
    __offsetof(struct bf_probe, rc) == 72, "probe offsets used by the asm");

int iface_blob_call_probe(void *entry, void *td, unsigned int op, void *arg,
    unsigned int callflags, struct bf_probe *probe);

__asm__(
    "	.text\n"
    "	.globl	iface_blob_call_probe\n"
    "	.type	iface_blob_call_probe, @function\n"
    "iface_blob_call_probe:\n"
    "	pushq	%rbp\n"
    "	movq	%rsp, %rbp\n"
    "	pushq	%rbx\n"
    "	pushq	%r12\n"
    "	pushq	%r13\n"
    "	pushq	%r14\n"
    "	pushq	%r15\n"
    "	pushq	%r9\n"                    /* the probe record; 16-byte aligned here */
    "	movq	%rdi, %rax\n"              /* entry */
    "	movq	%rsi, %rdi\n"              /* td */
    "	movl	%edx, %esi\n"              /* op */
    "	movq	%rcx, %rdx\n"              /* arg */
    "	movl	%r8d, %ecx\n"              /* callflags */
    "	movq	%rbp, 40(%r9)\n"
    "	movq	%rsp, 56(%r9)\n"
    "	movabsq	$0x1badb002c0ffee01, %rbx\n"
    "	movabsq	$0x2badb002c0ffee02, %r12\n"
    "	movabsq	$0x3badb002c0ffee03, %r13\n"
    "	movabsq	$0x4badb002c0ffee04, %r14\n"
    "	movabsq	$0x5badb002c0ffee05, %r15\n"
    "	call	*%rax\n"
    "	movq	(%rsp), %r9\n"
    "	movq	%rbx, 0(%r9)\n"
    "	movq	%r12, 8(%r9)\n"
    "	movq	%r13, 16(%r9)\n"
    "	movq	%r14, 24(%r9)\n"
    "	movq	%r15, 32(%r9)\n"
    "	movq	%rbp, 48(%r9)\n"
    "	movq	%rsp, 64(%r9)\n"
    "	movl	%eax, 72(%r9)\n"
    "	popq	%r9\n"
    "	popq	%r15\n"
    "	popq	%r14\n"
    "	popq	%r13\n"
    "	popq	%r12\n"
    "	popq	%rbx\n"
    "	popq	%rbp\n"
    "	ret\n"
    "	.size	iface_blob_call_probe, .-iface_blob_call_probe\n");

/* ---- fixture ------------------------------------------------------------ */

struct bf {
    struct iface_context *ctx;
    linker_file_t file;
    const struct lkl_loader_test_api *api;
    struct lkl_loader_test_lease *lease;
    struct lkl_loader_test_image image;
    int fileid;		/* kldload id of the loader this case loaded */
    bool loaded;	/* the fixture loaded it and must unload it */
    int stop;		/* control-plane cancel/timeout: skip optional steps */
    bool inited;	/* INIT succeeded: the core owns state that must drain */
};

static const char *
bf_tier(void)
{
#if __FreeBSD_version >= 1400000
    return ("14.4");
#elif __FreeBSD_version >= 1104000
    return ("11.4");
#else
    return ("11.0");
#endif
}

static bool
bf_check(struct bf *bf, int error, const char *message)
{
    if (error != 0)
        bf->ctx->result->observed_errno = error;
    return (iface_check(bf->ctx, error == 0, message));
}

static bool
bf_checkpoint(struct bf *bf, unsigned int stage)
{
    int error;

    if (bf->stop != 0)
        return (true);
    error = iface_case_checkpoint(bf->ctx, stage);
    /* Submitter interruption/SIGKILL and the job deadline, besides the control flag. */
    if (error == 0 && iface_isolation_cancelled(bf->ctx))
        error = ECANCELED;
    if (error != 0) {
        bf->stop = error;
        bf->ctx->result->observed_errno = error;
        return (true);
    }
    return (false);
}

static const struct lkl_blob_header *
bf_header(const struct bf *bf)
{
    return ((const struct lkl_blob_header *)bf->image.base);
}

/*
 * The fixture owns a fresh loader: kldload the explicit path, never touching a
 * loader somebody else loaded (that is a failed precondition, because its
 * state is not fresh and not ours to unload).  The blob is read by the loader
 * itself from /boot/modules/lkl-core.bin; an absent or invalid file makes the
 * loader's MOD_LOAD fail and kldload return that error.
 */
static bool
bf_load(struct bf *bf)
{
    int error;

    if (module_lookupbyname(LKL_LOADER_TEST_MODULE) != NULL) {
        bf->ctx->result->observed_errno = EEXIST;
        return (iface_check(bf->ctx, false,
            "a foreign lkl_loader is already loaded; the fixture never touches it (kldunload it)"));
    }
    error = kern_kldload(curthread, BF_LOADER_PATH, &bf->fileid);
    if (!bf_check(bf, error,
        "kldload of " BF_LOADER_PATH " failed (needs it and " BF_BLOB_PATH ", securelevel -1/0)"))
        return (false);
    bf->loaded = true;
    return (true);
}

/*
 * Take the module reference, resolve the accessor, lease the image.  While the
 * linker reference and lease are held nobody can unload the loader under the
 * case (a foreign kldunload only drops the user reference).
 */
static bool
bf_open(struct bf *bf)
{
    const struct lkl_loader_test_api *api;
    caddr_t symbol;
    int error;

    if (!bf_load(bf))
        return (false);
    error = linker_reference_module(LKL_LOADER_TEST_MODULE, NULL, &bf->file);
    if (!bf_check(bf, error, "could not reference the loaded lkl_loader"))
        return (false);
    symbol = linker_file_lookup_symbol(bf->file, LKL_LOADER_TEST_SYMBOL, 0);
    if (!iface_check(bf->ctx, symbol != NULL,
        "lkl_loader lacks the test accessor (build with LKL_LOADER_TEST_ACCESS=1)"))
        return (false);
    api = (const struct lkl_loader_test_api *)symbol;
    if (!iface_check(bf->ctx, api->version == LKL_LOADER_TEST_VERSION &&
        api->size == sizeof(*api), "lkl_loader test accessor version mismatch"))
        return (false);
    bf->api = api;
    error = api->acquire(&bf->lease);
    if (!bf_check(bf, error, "lkl_loader test lease unavailable (busy or unloading)"))
        return (false);
    error = api->image(bf->lease, &bf->image);
    if (!bf_check(bf, error, "lkl_loader image query failed"))
        return (false);
    return (iface_check(bf->ctx, bf->image.base != NULL &&
        bf->image.total_size >= sizeof(struct lkl_blob_header) &&
        bf_header(bf)->magic == LKL_BLOB_MAGIC, "lkl_loader image is not a blob"));
}

/*
 * Release the lease, then the module reference.  Not the unload: bf_unload
 * owns that, after the core has drained.
 */
static void
bf_close(struct bf *bf)
{
    int error;

    if (bf->lease != NULL) {
        bf->api->release(bf->lease);
        bf->lease = NULL;
    }
    bf->api = NULL;
    if (bf->file != NULL) {
        error = linker_release_module(NULL, NULL, bf->file);
        bf->file = NULL;
        (void)bf_check(bf, error, "lkl_loader module reference could not be released");
    }
}

/* True once no live (non-zombie) process of the blob's kproc "lkl" remains. */
static bool
bf_kproc_alive(void)
{
    struct proc *p;
    bool alive;

    alive = false;
    sx_slock(&allproc_lock);
    FOREACH_PROC_IN_SYSTEM(p) {
        if (strcmp(p->p_comm, "lkl") == 0 && p->p_state != PRS_ZOMBIE) {
            alive = true;
            break;
        }
    }
    sx_sunlock(&allproc_lock);
    return (alive);
}

/*
 * Unload the loader this case loaded.  The kproc "lkl" anchor exits
 * asynchronously after the host fini: never free blob text while one of its
 * threads may still execute it, so a kproc that does not disappear leaves the
 * loader loaded (reported as a failure, evidence preserved).  The loader's own
 * MOD_UNLOAD then re-validates the drain (LIFECYCLE SEAL); its EBUSY is a
 * failed check and the module stays loaded.
 */
static void
bf_unload(struct bf *bf)
{
    int error, waited;

    if (!bf->loaded)
        return;
    for (waited = 0; bf_kproc_alive() && waited < BF_KPROC_WAIT_MS; waited += 10)
        pause("iflkl", MAX(1, hz / 100));
    if (!iface_check(bf->ctx, !bf_kproc_alive(),
        "kproc lkl is still alive; the loader was left loaded, not unloaded under live blob threads"))
        return;
    error = kern_kldunload(curthread, bf->fileid, LINKER_UNLOAD_NORMAL);
    if (bf_check(bf, error, "kldunload of the fixture's lkl_loader failed (core not drained?)"))
        bf->loaded = false;
}

/* Always the last step: lease, module reference, then the owned unload. */
static void
bf_finish(struct bf *bf)
{
    bf_close(bf);
    bf_unload(bf);
}

static int
bf_ctl(struct bf *bf, unsigned int op, void *arg)
{
    return (bf->api->ctl(bf->lease, curthread, op, arg));
}

static int
bf_state(struct bf *bf, struct lkl_ctl_state_args *state)
{
    bzero(state, sizeof(*state));
    state->size = sizeof(*state);
    return (bf_ctl(bf, LKL_CTL_STATE, state));
}

/* ---- INIT/BOOT/HALT/lifecycle -------------------------------------------- */

struct bf_job {
    struct thread *td;
    unsigned int op;
    void *arg;
    unsigned int callflags;
    struct bf_probe probe;
};

static int
bf_job_run(lkl_loader_test_ctl_fn entry, void *cookie)
{
    struct bf_job *job = cookie;

    return (iface_blob_call_probe((void *)entry, job->td, job->op, job->arg,
        job->callflags, &job->probe));
}

/* True when the probed call really executed and left every register intact. */
static bool
bf_probe_ok(struct bf *bf, const struct bf_job *job, const char *what)
{
    const struct bf_probe *p = &job->probe;

    if (!iface_check(bf->ctx, p->rsp_before != 0, what))
        return (false);
    return (iface_check(bf->ctx, p->rbx == BF_S_RBX && p->r12 == BF_S_R12 &&
        p->r13 == BF_S_R13 && p->r14 == BF_S_R14 && p->r15 == BF_S_R15 &&
        p->rbp_after == p->rbp_before,
        "entry did not preserve the callee-saved registers") &&
        iface_check(bf->ctx, p->rsp_after == p->rsp_before,
        "entry did not return with the caller's stack pointer"));
}

/*
 * INIT through the loader's real blob_ctl.  With probing the call goes through
 * the register probe (the first call of a fresh loader is also the relocation
 * gate's slow path).  INIT needs td (it reads td->td_proc->p_sysent), op, arg
 * and callflags, so success proves all four survived the gate.
 */
static bool
bf_init(struct bf *bf, bool probe)
{
    struct lkl_ctl_init_args args;
    struct bf_job job;
    int error;

    error = bf->api->init_args(bf->lease, &args);
    if (!bf_check(bf, error, "loader INIT arguments unavailable"))
        return (false);
    args.out_state = 0xdeadbeefU;
    args.out_base = 0xdeadbeefdeadbeefULL;
    if (probe) {
        bzero(&job, sizeof(job));
        job.td = curthread;
        job.op = LKL_CTL_INIT;
        job.arg = &args;
        job.callflags = LKL_CALL_KERNEL;
        error = bf->api->invoke(bf->lease, bf_job_run, &job);
        if (!bf_probe_ok(bf, &job, "INIT probe did not execute the entry"))
            return (false);
        error = job.probe.rc;
    } else {
        error = bf_ctl(bf, LKL_CTL_INIT, &args);
    }
    if (!bf_check(bf, error, "INIT through the loader's blob_ctl failed"))
        return (false);
    bf->inited = true;
    return (iface_check(bf->ctx, args.out_state == LKL_STATE_BOOTING &&
        args.out_base == (uint64_t)(uintptr_t)bf->image.base &&
        args.out_blob_version == LKL_CORE_ABI_VERSION &&
        bf_header(bf)->relocated_base == (uint64_t)(uintptr_t)bf->image.base,
        "INIT did not leave BOOTING at the relocated image base"));
}

static bool
bf_boot(struct bf *bf)
{
    struct lkl_ctl_boot_args *args;
    struct lkl_ctl_state_args state;
    int error;

    args = malloc(sizeof(*args), M_IFACETEST, M_WAITOK | M_ZERO);
    args->size = sizeof(*args);
    args->ram_bytes = BF_RAM_BYTES;	/* no disks, no root, no init: a bare core */
    error = bf_ctl(bf, LKL_CTL_BOOT, args);
    free(args, M_IFACETEST);
    if (!bf_check(bf, error, "BOOT of the bare test core failed"))
        return (false);
    error = bf_state(bf, &state);
    if (!bf_check(bf, error, "STATE after BOOT failed"))
        return (false);
    return (iface_check(bf->ctx, state.state == LKL_STATE_RUNNING,
        "core is not RUNNING after BOOT"));
}

/* Drain proof: every counter the loader's unload gate looks at is zero. */
static bool
bf_lifecycle(struct bf *bf, uint32_t expect_state, struct lkl_ctl_lifecycle_args *out)
{
    struct lkl_ctl_lifecycle_args life;
    int error;

    bzero(&life, sizeof(life));
    life.size = sizeof(life);
    error = bf_ctl(bf, LKL_CTL_LIFECYCLE, &life);
    if (out != NULL)
        *out = life;
    if (!bf_check(bf, error, "LIFECYCLE query failed"))
        return (false);
    return (iface_check(bf->ctx, life.state == expect_state,
        "core is in an unexpected state at drain") &&
        iface_check(bf->ctx, life.nproc_vec == 0 && life.nkthread == 0 &&
        life.ncallout == 0 && life.nupcall == 0 && life.nin_blob == 0 &&
        life.mem_wired_bytes == 0 && life.unload_ok == 1,
        "loader lifecycle counters did not drain to zero"));
}

/*
 * HALT drains both a RUNNING core (graceful stop) and a DEAD one
 * (lkl_core_teardown).  Used for cleanup on every path after INIT/BOOT; the
 * caller says which state the drained core must be in.
 */
static bool
bf_drain(struct bf *bf, uint32_t expect_state)
{
    struct lkl_ctl_halt_args halt;
    int error;

    /* Cleanup is never bounded by the (possibly expired) case deadline. */
    bzero(&halt, sizeof(halt));
    halt.size = sizeof(halt);
    halt.timeout_ms = BF_HALT_MS;
    error = bf_ctl(bf, LKL_CTL_HALT, &halt);
    if (!bf_check(bf, error, "HALT could not drain the core"))
        return (false);
    return (bf_lifecycle(bf, expect_state, NULL));
}

/*
 * Cleanup for every path after INIT: query the core and drain it the way its
 * state requires.  RUNNING -> HALT (graceful) -> HALTED; DEAD -> HALT is the
 * real lkl_core_teardown -> stays DEAD; BOOTING/HALTED need no stop.  All end
 * with the lifecycle drain proof.  RESET is never used.
 */
static void
bf_cleanup(struct bf *bf)
{
    struct lkl_ctl_state_args state;
    int error;

    if (bf->api == NULL || !bf->inited)
        return;
    error = bf_state(bf, &state);
    if (!bf_check(bf, error, "STATE before cleanup failed"))
        return;
    switch (state.state) {
    case LKL_STATE_RUNNING:
        (void)bf_drain(bf, LKL_STATE_HALTED);
        break;
    case LKL_STATE_DEAD:
        (void)bf_drain(bf, LKL_STATE_DEAD);
        break;
    default:
        (void)bf_lifecycle(bf, state.state, NULL);
        break;
    }
}

/* ---- blob log ring ------------------------------------------------------ */

static const char *
bf_find(const char *text, size_t length, const char *needle, bool last)
{
    size_t n, i, found_at;
    bool found;

    n = strlen(needle);
    found = false;
    found_at = 0;
    if (length < n)
        return (NULL);
    for (i = 0; i + n <= length; i++) {
        if (text[i] == needle[0] && memcmp(text + i, needle, n) == 0) {
            if (!last)
                return (text + i);
            found = true;
            found_at = i;
        }
    }
    return (found ? text + found_at : NULL);
}

static size_t
bf_line_length(const char *line, size_t remaining)
{
    size_t n;

    for (n = 0; n < remaining && line[n] != '\n'; n++)
        ;
    return (n);
}

static int
bf_hexval(char c)
{
    if (c >= '0' && c <= '9')
        return (c - '0');
    if (c >= 'a' && c <= 'f')
        return (c - 'a' + 10);
    return (-1);
}

/* " key=<hex>" or " key=+<hex>" (a blob-relative pointer) inside one line. */
static bool
bf_field(const char *line, size_t length, const char *key, uint64_t *value,
    bool *blob_relative)
{
    char pattern[16];
    const char *p, *end;
    uint64_t v;
    int digits, d;

    snprintf(pattern, sizeof(pattern), " %s=", key);
    p = bf_find(line, length, pattern, false);
    if (p == NULL)
        return (false);
    p += strlen(pattern);
    end = line + length;
    *blob_relative = false;
    if (p < end && *p == '+') {
        *blob_relative = true;
        p++;
    }
    v = 0;
    for (digits = 0; p < end && digits < 16 && (d = bf_hexval(*p)) >= 0; digits++, p++)
        v = (v << 4) | (uint64_t)d;
    if (digits == 0)
        return (false);
    *value = v;
    return (true);
}

/* Drain the ring from the start into a malloc'd buffer (the ring is bounded). */
static char *
bf_log_read(struct bf *bf, size_t *length)
{
    struct lkl_ctl_log_read_args args;
    char *buffer;
    uint64_t cursor;
    size_t used;
    int error;

    buffer = malloc(BF_LOG_CAP, M_IFACETEST, M_WAITOK | M_ZERO);
    cursor = 0;
    used = 0;
    for (;;) {
        if (BF_LOG_CAP - used < BF_LOG_CHUNK)
            break;
        bzero(&args, sizeof(args));
        args.size = sizeof(args);
        args.buf = buffer + used;
        args.buf_len = BF_LOG_CHUNK;
        args.cursor = cursor;
        error = bf_ctl(bf, LKL_CTL_LOG_READ, &args);
        if (!bf_check(bf, error, "LOG_READ failed")) {
            free(buffer, M_IFACETEST);
            return (NULL);
        }
        cursor = args.cursor;
        if (args.out_len == 0)
            break;
        used += args.out_len;
    }
    *length = used;
    return (buffer);
}

/* ---- fault cases ---------------------------------------------------------- */

struct bf_fault_spec {
    const char *label;
    uint32_t kind;		/* LKL_TEST_FAULT_* */
    uint64_t trap;		/* architectural trap number the pad must report */
    bool page_fault;	/* NULL store: write, kernel-mode, cr2 == null_page */
    uint64_t cr2;
    bool check_rax;		/* #GP asm: rax still holds the non-canonical address */
    uint64_t rax;
};

static const struct bf_fault_spec bf_spec_pad = {
    .label = "pad NULL store",
    .kind = LKL_TEST_FAULT_NULL,
    .trap = T_PAGEFLT,
    .page_fault = true,
    .cr2 = 16,
};

static const struct bf_fault_spec bf_spec_gp = {
    .label = "movabsq/movq #GP",
    .kind = LKL_TEST_FAULT_GP,
    .trap = T_PROTFLT,
    .check_rax = true,
    .rax = 0x8000000000000000ULL,
};

struct bf_observed {
    uint64_t trap, err, cr2, rsp, rax;
};

/*
 * The pad's observable contract, from the note the blob wrote while on the
 * faulting stack: lkl_fault_pad passed the faulting rsp in rdi (so the note
 * found the kernel trap frame: no "no-trapframe"), the note walked blob return
 * addresses off that stack, and the faulting rsp is NOT this thread's kernel
 * stack (the blob ran the guarded call on its private stack).
 */
static void
bf_check_note(struct bf *bf, const struct bf_fault_spec *spec, const char *log,
    size_t length, struct bf_observed *seen)
{
    struct iface_context *ctx = bf->ctx;
    struct thread *td = curthread;
    const char *line, *regs, *ret;
    size_t line_len, regs_len;
    uint64_t kstack_lo, kstack_hi;
    bool rel;

    bzero(seen, sizeof(*seen));
    line = bf_find(log, length, "core: FAULT trap=", true);
    if (line == NULL) {
        iface_check(ctx, bf_find(log, length, "core: FAULT  no-trapframe", true) == NULL,
            "pad ran but the note found no trap frame (rdi/rsp contract broken)");
        iface_check(ctx, false, "no 'core: FAULT' note in the blob log ring");
        return;
    }
    line_len = bf_line_length(line, length - (size_t)(line - log));
    iface_check(ctx, bf_field(line, line_len, "trap", &seen->trap, &rel) &&
        seen->trap == spec->trap, "fault note trap number differs");
    iface_check(ctx, bf_field(line, line_len, "err", &seen->err, &rel),
        "fault note has no error code");
    if (spec->page_fault) {
        iface_check(ctx, (seen->err & 2) != 0 && (seen->err & 4) == 0,
            "page-fault error code is not a kernel-mode write");
        iface_check(ctx, bf_field(line, line_len, "cr2", &seen->cr2, &rel) &&
            !rel && seen->cr2 == spec->cr2, "page-fault cr2 is not the NULL-page target");
    } else {
        iface_check(ctx, seen->err == 0, "#GP error code is not zero");
    }
    iface_check(ctx, bf_field(line, line_len, "rsp", &seen->rsp, &rel) &&
        seen->rsp != 0 && !rel, "fault note has no private-stack rsp");
    kstack_lo = (uint64_t)td->td_kstack;
    kstack_hi = kstack_lo + (uint64_t)td->td_kstack_pages * PAGE_SIZE;
    iface_check(ctx, seen->rsp < kstack_lo || seen->rsp >= kstack_hi,
        "fault rsp lies in the native kernel stack, not the blob's private stack");
    ret = bf_find(line, line_len, " ret: +", false);
    iface_check(ctx, ret != NULL, "pad's stack walk found no blob return address");
    /* Registers at the fault, from the same trap frame (second note line). */
    regs = bf_find(line + line_len, length - (size_t)(line - log) - line_len,
        "core: FAULT regs rax=", false);
    if (!iface_check(ctx, regs != NULL, "fault register note missing"))
        return;
    regs_len = bf_line_length(regs, length - (size_t)(regs - log));
    if (iface_check(ctx, bf_field(regs, regs_len, "rax", &seen->rax, &rel),
        "fault register note has no rax") && spec->check_rax)
        iface_check(ctx, seen->rax == spec->rax && !rel,
            "rax does not hold the #GP asm's non-canonical address");
}

static uintptr_t
bf_onfault(struct thread *td)
{
    return ((uintptr_t)td->td_pcb->pcb_onfault);
}

static void
bf_fault_case(struct iface_context *ctx, const struct bf_fault_spec *spec)
{
    struct bf bf;
    struct lkl_ctl_test_fault_args fault;
    struct lkl_ctl_state_args state;
    struct bf_observed seen;
    char *log;
    size_t log_length;
    uintptr_t onfault_before;
    int error;

    bzero(&bf, sizeof(bf));
    bzero(&seen, sizeof(seen));
    bf.ctx = ctx;
    if (bf_checkpoint(&bf, IFACE_CASE_SETUP) || !bf_open(&bf))
        goto out;
    if (!iface_check(ctx, (bf_header(&bf)->flags & LKL_BLOB_F_CORE_TEST) != 0,
        "loaded blob is not a LKL_CORE_TEST build (no TEST_FAULT op)"))
        goto out;
    if (!iface_check(ctx, bf_header(&bf)->relocated_base == 0,
        "loader is not fresh (relocated already): kldunload/kldload it between cases"))
        goto out;
    if (bf_checkpoint(&bf, IFACE_CASE_FIXTURE) || !bf_init(&bf, false))
        goto out;
    if (bf_checkpoint(&bf, IFACE_CASE_FIXTURE) || !bf_boot(&bf))
        goto out;
    if (bf_checkpoint(&bf, IFACE_CASE_RUNNING))
        goto out;

    /* Guard contract: pcb_onfault is armed only inside the blob's entry frame
     * and restored by lkl_host_entry_run when the DEAD unwind lands in it. */
    onfault_before = bf_onfault(curthread);
    bzero(&fault, sizeof(fault));
    fault.size = sizeof(fault);
    fault.kind = spec->kind;
    error = bf_ctl(&bf, LKL_CTL_TEST_FAULT, &fault);
    if (bf_check(&bf, error,
        "TEST_FAULT did not return 0 after the contained fault (core not DEAD or caller not unwound)"))
        iface_check(ctx, fault.out_dead_reason == LKL_HOST_DEAD_FAULT,
            "TEST_FAULT dead reason is not LKL_HOST_DEAD_FAULT (pad did not pass 3)");
    iface_check(ctx, bf_onfault(curthread) == onfault_before,
        "pcb_onfault was not restored after the guarded unwind");
    error = bf_state(&bf, &state);
    if (bf_check(&bf, error, "STATE after the fault failed"))
        iface_check(ctx, state.state == LKL_STATE_DEAD &&
            state.dead_reason == LKL_HOST_DEAD_FAULT,
            "core is not DEAD with reason FAULT after the pad ran");
    log = bf_log_read(&bf, &log_length);
    if (log != NULL) {
        bf_check_note(&bf, spec, log, log_length, &seen);
        free(log, M_IFACETEST);
    }
    (void)bf_checkpoint(&bf, IFACE_CASE_FINISH);
out:
    /* Always: real HALT/teardown of whatever state the core is in, then the
     * loader lifecycle drain proof, then release of lease and module. */
    bf_cleanup(&bf);
    bf_finish(&bf);
    iface_check(ctx, bf.stop == 0,
        "case cancelled by the control plane before completion (cleanup drained)");
    if (ctx->result->detail[0] == '\0')
        snprintf(ctx->result->detail, sizeof(ctx->result->detail),
            "%s %s: trap=%#jx err=%#jx cr2=%#jx rax=%#jx dead=FAULT teardown drained",
            bf_tier(), spec->label, (uintmax_t)seen.trap, (uintmax_t)seen.err,
            (uintmax_t)seen.cr2, (uintmax_t)seen.rax);
}

/* ---- entry.S ---------------------------------------------------------------- */

/*
 * R_X86_64_RELATIVE table check.  matched counts slots equal to base+addend;
 * the text range (code + rodata) is never written after relocation, so there
 * every slot must match even after the core ran.
 */
struct bf_slots {
    uint64_t total, matched;
    uint64_t text_total, text_matched;
};

static void
bf_slots_scan(const uint8_t *image, const struct lkl_blob_header *h, struct bf_slots *s)
{
    const struct lkl_reloc *table;
    uint64_t i, slot, base;

    bzero(s, sizeof(*s));
    base = (uint64_t)(uintptr_t)image;
    table = (const struct lkl_reloc *)(image + h->reloc_off);
    for (i = 0; i < h->reloc_count; i++) {
        bcopy(image + table[i].offset, &slot, sizeof(slot));
        s->total++;
        if (slot == base + table[i].addend)
            s->matched++;
        if (table[i].offset >= h->text_off &&
            table[i].offset < h->text_off + h->text_size) {
            s->text_total++;
            if (slot == base + table[i].addend)
                s->text_matched++;
        }
    }
}

/*
 * An unrelocated copy of the blob image at another base.  It is never INITed
 * and only its entry gate and the pure STATE op run on it: no second core, no
 * kernel resource, nothing to drain; it is freed on every path.  It exists to
 * exercise lkl_core_relocate/lkl_reloc_gate failure and retry paths, which the
 * single live image can only take once.
 */
struct bf_scratch {
    void *raw;
    uint8_t *base;
};

static bool
bf_scratch_make(struct bf *bf, struct bf_scratch *s)
{
    const struct lkl_blob_header *h = bf_header(bf);

    s->raw = lkl_native_malloc(bf->image.total_size + LKL_BLOB_ALIGN - 1, M_LKL,
        M_WAITOK | M_EXEC | M_ZERO);
    if (!iface_check(bf->ctx, s->raw != NULL, "scratch blob copy allocation failed"))
        return (false);
    /* 11's roundup2 uses the alignment operand's integer-width mask. */
    s->base = (uint8_t *)roundup2((uintptr_t)s->raw, (uintptr_t)LKL_BLOB_ALIGN);
    bcopy(bf->image.base, s->base, h->image_size);
    return (true);
}

static void
bf_scratch_free(struct bf_scratch *s)
{
    if (s->raw != NULL)
        free(s->raw, M_LKL);
    s->raw = NULL;
    s->base = NULL;
}

/* One STATE call through the scratch copy's own lkl_blob_ctl, probed. */
static int
bf_scratch_state(struct bf *bf, struct bf_scratch *s, struct lkl_ctl_state_args *sa,
    struct bf_probe *probe)
{
    const struct lkl_blob_header *h = bf_header(bf);
    lkl_loader_test_ctl_fn entry;
    int error;

    entry = (lkl_loader_test_ctl_fn)(uintptr_t)(s->base + h->kctl_entry_off);
    bzero(probe, sizeof(*probe));
    bzero(sa, sizeof(*sa));
    sa->size = sizeof(*sa);
    sa->state = 0xdeadbeefU;		/* STATE must overwrite every output field */
    sa->dead_reason = 0xdeadbeefU;
    sa->boot_generation = 0xdeadbeefdeadbeefULL;
    error = iface_blob_call_probe((void *)entry, curthread, LKL_CTL_STATE, sa,
        LKL_CALL_KERNEL, probe);
    return (error);
}

static bool
bf_scratch_probe_ok(struct bf *bf, const struct bf_probe *p, const char *what)
{
    struct bf_job job;

    bzero(&job, sizeof(job));
    job.probe = *p;
    return (bf_probe_ok(bf, &job, what));
}

/* Corrupt one header field of the scratch copy; every such image must fail the gate. */
static bool
bf_scratch_reject(struct bf *bf, struct bf_scratch *s, size_t offset,
    size_t width, uint64_t value, const char *message)
{
    const struct lkl_blob_header *h = bf_header(bf);
    struct lkl_ctl_state_args sa;
    struct bf_probe probe;
    uint64_t saved;
    int error;
    bool ok;

    saved = 0;
    bcopy(s->base + offset, &saved, width);
    bcopy(&value, s->base + offset, width);
    error = bf_scratch_state(bf, s, &sa, &probe);
    bcopy(&saved, s->base + offset, width);
    ok = bf_scratch_probe_ok(bf, &probe, "scratch entry did not execute");
    ok = ok && iface_check(bf->ctx, error == LKL_EINVAL, message);
    /* The pure validator writes nothing before it rejects: image == original. */
    ok = ok && iface_check(bf->ctx,
        bcmp(s->base, bf->image.base, h->image_size) == 0,
        "rejected relocation modified the scratch image");
    ok = ok && iface_check(bf->ctx, sa.state == 0xdeadbeefU,
        "gate-rejected entry still ran the control op");
    return (ok);
}

static void
bf_entry_scratch(struct bf *bf)
{
    struct iface_context *ctx = bf->ctx;
    const struct lkl_blob_header *h = bf_header(bf);
    struct bf_scratch s;
    struct lkl_ctl_state_args sa;
    struct bf_probe probe;
    struct bf_slots before, after;
    struct lkl_reloc *last;
    struct lkl_reloc saved;
    uint64_t base;
    int error;

    bzero(&s, sizeof(s));
    if (!bf_scratch_make(bf, &s))
        return;
    base = (uint64_t)(uintptr_t)s.base;
    /* Header checks the gate must reject (all before any slot is written). */
    if (!bf_scratch_reject(bf, &s, __offsetof(struct lkl_blob_header, magic),
        sizeof(h->magic), h->magic ^ 1, "bad magic was not rejected with EINVAL"))
        goto out;
    if (!bf_scratch_reject(bf, &s, __offsetof(struct lkl_blob_header, version),
        sizeof(h->version), h->version + 1, "bad ABI version was not rejected with EINVAL"))
        goto out;
    if (!bf_scratch_reject(bf, &s, __offsetof(struct lkl_blob_header, image_size),
        sizeof(h->image_size), 16, "image_size below the 512-byte header minimum was accepted"))
        goto out;
    if (!bf_scratch_reject(bf, &s, __offsetof(struct lkl_blob_header, total_size),
        sizeof(h->total_size), h->image_size - 1, "total_size below image_size was accepted"))
        goto out;
    if (!bf_scratch_reject(bf, &s, __offsetof(struct lkl_blob_header, reloc_off),
        sizeof(h->reloc_off), h->image_size + 1, "reloc_off beyond the image was accepted"))
        goto out;
    if (!bf_scratch_reject(bf, &s, __offsetof(struct lkl_blob_header, reloc_count),
        sizeof(h->reloc_count), (h->image_size - h->reloc_off) / sizeof(struct lkl_reloc) + 1,
        "a relocation count that overruns the image was accepted"))
        goto out;

    /*
     * A bad entry in the middle of application: the earlier slots are written,
     * the gate reports EINVAL, relocated_base stays 0 and the one-shot gate is
     * reopened, so the retry after repair must succeed (idempotent entries).
     */
    bf_slots_scan(s.base, h, &before);
    iface_check(ctx, before.matched == 0 && before.total == h->reloc_count,
        "unrelocated copy already matches its relocated values");
    last = (struct lkl_reloc *)(s.base + h->reloc_off) + (h->reloc_count - 1);
    saved = *last;
    last->addend = h->total_size + 1;
    error = bf_scratch_state(bf, &s, &sa, &probe);
    *last = saved;
    bf_scratch_probe_ok(bf, &probe, "scratch entry did not execute");
    iface_check(ctx, error == LKL_EINVAL, "an out-of-range addend was not rejected with EINVAL");
    iface_check(ctx, ((const struct lkl_blob_header *)s.base)->relocated_base == 0,
        "failed relocation published relocated_base");
    bf_slots_scan(s.base, h, &after);
    iface_check(ctx, after.matched + 1 == h->reloc_count,
        "relocation did not apply every entry before the bad one");

    /* Retry at this base: the gate must run again and now succeed. */
    error = bf_scratch_state(bf, &s, &sa, &probe);
    if (bf_scratch_probe_ok(bf, &probe, "scratch entry did not execute")) {
        iface_check(ctx, error == 0, "relocation retry after a failed attempt did not succeed");
        iface_check(ctx, sa.state == LKL_STATE_NONE && sa.dead_reason == 0 &&
            sa.boot_generation == 0, "STATE op args/result lost across the relocation gate");
    }
    iface_check(ctx, ((const struct lkl_blob_header *)s.base)->relocated_base == base,
        "relocated_base is not the scratch base");
    bf_slots_scan(s.base, h, &after);
    iface_check(ctx, after.matched == h->reloc_count && after.total == h->reloc_count,
        "not every R_X86_64_RELATIVE slot equals base+addend at the scratch base");
    /* Second entry is the gate-free fast path: it must not touch the slots. */
    error = bf_scratch_state(bf, &s, &sa, &probe);
    bf_scratch_probe_ok(bf, &probe, "scratch fast-path entry did not execute");
    iface_check(ctx, error == 0 && sa.state == LKL_STATE_NONE, "fast-path entry failed");
    bf_slots_scan(s.base, h, &before);
    iface_check(ctx, before.matched == h->reloc_count, "fast-path entry changed relocated slots");
out:
    bf_scratch_free(&s);
}

/* Fast-path (post-gate) probes of the live image: args and errors pass through. */
static void
bf_entry_live_fast(struct bf *bf)
{
    struct iface_context *ctx = bf->ctx;
    struct lkl_ctl_state_args sa;
    struct bf_job job;
    int error;

    bzero(&sa, sizeof(sa));
    sa.size = sizeof(sa);
    sa.state = 0xdeadbeefU;
    bzero(&job, sizeof(job));
    job.td = curthread;
    job.op = LKL_CTL_STATE;
    job.arg = &sa;
    job.callflags = LKL_CALL_KERNEL;
    error = bf->api->invoke(bf->lease, bf_job_run, &job);
    if (bf_probe_ok(bf, &job, "live STATE probe did not execute the entry")) {
        iface_check(ctx, job.probe.rc == 0 && error == 0 &&
            sa.state == LKL_STATE_BOOTING, "live STATE through the fast path is wrong");
    }
    /* op, then callflags, are validated by the C dispatcher: they must arrive. */
    bzero(&job, sizeof(job));
    job.td = curthread;
    job.op = LKL_CTL_OP_MAX;
    job.arg = &sa;
    job.callflags = LKL_CALL_KERNEL;
    (void)bf->api->invoke(bf->lease, bf_job_run, &job);
    if (bf_probe_ok(bf, &job, "live bad-op probe did not execute the entry"))
        iface_check(ctx, job.probe.rc == LKL_EINVAL, "op did not reach the dispatcher intact");
    bzero(&job, sizeof(job));
    job.td = curthread;
    job.op = LKL_CTL_STATE;
    job.arg = &sa;
    job.callflags = LKL_CALL_KERNEL + 1;
    (void)bf->api->invoke(bf->lease, bf_job_run, &job);
    if (bf_probe_ok(bf, &job, "live bad-callflags probe did not execute the entry"))
        iface_check(ctx, job.probe.rc == LKL_EINVAL, "callflags did not reach the dispatcher intact");
}

static void
bf_entry_case(struct iface_context *ctx)
{
    struct bf bf;
    const struct lkl_blob_header *h;
    struct bf_slots slots;
    uint64_t base;

    bzero(&bf, sizeof(bf));
    bzero(&slots, sizeof(slots));
    base = 0;
    bf.ctx = ctx;
    if (bf_checkpoint(&bf, IFACE_CASE_SETUP) || !bf_open(&bf))
        goto out;
    h = bf_header(&bf);
    base = (uint64_t)(uintptr_t)bf.image.base;
    if (!iface_check(ctx, h->relocated_base == 0 &&
        ((uintptr_t)bf.image.base & (LKL_BLOB_ALIGN - 1)) == 0,
        "loader is not fresh (relocated already): kldunload/kldload it between cases"))
        goto out;
    bf_slots_scan(bf.image.base, h, &slots);
    if (!iface_check(ctx, slots.matched == 0 && slots.total == h->reloc_count &&
        slots.total != 0, "unrelocated live image already matches its relocated values"))
        goto out;

    bf_entry_scratch(&bf);
    if (bf_checkpoint(&bf, IFACE_CASE_FIXTURE))
        goto out;

    /* Live image: the first entry is the relocation gate's slow path. */
    if (!bf_init(&bf, true))
        goto out;
    bf_slots_scan(bf.image.base, h, &slots);
    iface_check(ctx, slots.text_total != 0 && slots.text_matched == slots.text_total,
        "live text/rodata slots do not equal base+addend after the gate");
    if (bf_checkpoint(&bf, IFACE_CASE_RUNNING))
        goto out;
    bf_entry_live_fast(&bf);
    (void)bf_checkpoint(&bf, IFACE_CASE_FINISH);
out:
    bf_cleanup(&bf);
    bf_finish(&bf);
    iface_check(ctx, bf.stop == 0,
        "case cancelled by the control plane before completion (cleanup drained)");
    if (ctx->result->detail[0] == '\0')
        snprintf(ctx->result->detail, sizeof(ctx->result->detail),
            "%s entry gate: relocs=%ju text=%ju/%ju data=%ju base=%#jx; scratch rejects+retry ok",
            bf_tier(), (uintmax_t)slots.total, (uintmax_t)slots.text_matched,
            (uintmax_t)slots.text_total, (uintmax_t)(slots.matched - slots.text_matched),
            (uintmax_t)base);
}

/* ---- dispatch ----------------------------------------------------------------- */

/*
 * Runs on the persistent isolation supervisor (curthread == ctx->td, no locks).
 * ctx and its result are the job's copies; the control hold on them lasts until
 * this function returns, i.e. until the loader is really unloaded again, even if
 * the submitting CLI was killed or timed out.
 */
static int
blob_owned(struct iface_context *ctx)
{
    const char *id = ctx->result->id;
    struct proc *p = curproc;
    struct sysentvec *saved;
    bool retained;

    if (!iface_check(ctx, bf_native_profile_ready &&
        bf_native_profile.sv_table == sysent &&
        bf_native_profile.sv_size == SYS_MAXSYSCALL,
        "module was not loaded from the real native user syscall ABI"))
        return (EINVAL);
    PROC_LOCK(p);
    saved = p->p_sysent;
    p->p_sysent = &bf_native_profile;
    PROC_UNLOCK(p);

    if (strcmp(id, BF_ID_ENTRY) == 0)
        bf_entry_case(ctx);
    else if (strcmp(id, BF_ID_PAD) == 0)
        bf_fault_case(ctx, &bf_spec_pad);
    else
        bf_fault_case(ctx, &bf_spec_gp);
    /* Every case above completes real HALT/drain/unload before returning.
     * Restore the persistent supervisor even on failed/cancelled cases. */
    PROC_LOCK(p);
    retained = p->p_sysent == &bf_native_profile;
    p->p_sysent = saved;
    PROC_UNLOCK(p);
    iface_check(ctx, retained && p->p_sysent == saved,
        "blob fixture did not restore its owned worker syscall ABI");
    return (0);
}

int
iface_run_blob(const char *id, struct iface_context *ctx)
{
    if (strcmp(id, BF_ID_ENTRY) != 0 && strcmp(id, BF_ID_PAD) != 0 &&
        strcmp(id, BF_ID_GP) != 0)
        return (ENOENT);
    if (!iface_check(ctx, ctx->td == curthread,
        "blob cases require the invoking native thread"))
        return (EINVAL);
    if (!iface_check(ctx, ctx->result->phase == IFACE_PHASE_RUN,
        "blob cases have only the run phase"))
        return (EINVAL);
    /* Never BOOT/HALT on the ioctl thread: the CLI's wait stays cancellable. */
    return (iface_isolation_run_owned(ctx, blob_owned));
}
