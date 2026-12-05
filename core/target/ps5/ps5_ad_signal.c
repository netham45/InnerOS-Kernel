/*
 * ps5_ad_signal.c - see ps5_ad_signal.h and docs/ps5_ad/signal.md.  Position independent, no libc, no kernel call except through `struct ps5_sig_raw`.
 */
#include "ps5_ad_signal.h"
#include "ps5_fw.h"
#include "lkl_keep.h"

extern int lkl_printf(const char *fmt, ...) LKL_HIDDEN;

typedef ps5_u64 __attribute__((may_alias)) sig_u64a;
#define SIG_LOG_MAX 16u      /* refusal lines per kind: a refusal repeated by a loop must not flood the ring */

static struct ps5_sig_raw raw;
static struct ps5_sig_scratch scratch;
static struct ps5_ad_signal_stats stats;

void ps5_ad_signal_bind_raw(const struct ps5_sig_raw *r, const struct ps5_sig_scratch *s)
{
    raw = *r;
    if (s != 0)
        scratch = *s;
    else
        scratch.map = 0, scratch.unmap = 0, scratch.ctx = 0;
}

void ps5_ad_signal_bind(const struct ps5_bases *b, const struct ps5_sig_scratch *s)
{
    struct ps5_sig_raw r;

    r.tdsignal = (void (*)(void *, int))ps5_fw_text(PS5_FW_KIMPORTS_TDSIGNAL, b);
    r.sigaction = (int (*)(void *, struct ps5_sig_uap *))ps5_fw_text(PS5_FW_PS5_FUNC_SIGACTION, b);
    ps5_ad_signal_bind_raw(&r, s);
}

void ps5_ad_signal_set_scratch(const struct ps5_sig_scratch *s)
{
    if (s != 0)
        scratch = *s;
    else
        scratch.map = 0, scratch.unmap = 0, scratch.ctx = 0;
}

void ps5_ad_signal_install(struct lkl_kimports *imp)
{
    *(sig_u64a *)&imp->tdsignal = (ps5_u64)ps5_ki_tdsignal;
    *(sig_u64a *)&imp->kern_sigaction = (ps5_u64)ps5_ki_kern_sigaction;
}

void ps5_ad_signal_stats(struct ps5_ad_signal_stats *out)
{
    PS5_STATS_READ(out, stats);
}

static void *curthread(void)
{
#ifdef PS5_HOST_TEST
    return ps5_host_curthread;
#else
    void *td;

    __asm__ volatile("movq %%gs:0, %0" : "=r"(td));
    return td;
#endif
}

/* ---------------------------------------------------------------- tdsignal */

/*
 * Sony 0x5877a0 queues SI_KERNEL on the THREAD (td+0xa0) through the shared producer, which edits the pending sets and the thread's signal state with no
 * lock of its own: the process lock (proc+0x148) must be held by the caller (survey Q26: the target's own callers hold it).  A lock word that does not
 * name curthread as owner is therefore refused instead of racing with the signal delivery of the process.  A signal outside 1..128 is dropped by the
 * producer without a trace (0x586b0b-0x586b1d returns early); the adapter says so in the ring.
 */
void ps5_ki_tdsignal(void *td, int sig)
{
    const char *p;
    const volatile sig_u64a *lock;

    if (td == 0 || sig < 1 || (ps5_u32)sig > ps5_fw(PS5_FW_PS5_CONST_SIG_NSIG)) {
        if (PS5_STAT_INC(stats.tdsignal_refused) < SIG_LOG_MAX)
            lkl_printf("ps5: tdsignal refused td=%p sig=%d\n", td, sig);
        return;
    }
    p = *(const char *const volatile *)((const char *)td + ps5_fw(PS5_FW_KABI_OFFSET_THREAD_TD_PROC));
    if (p == 0) {
        if (PS5_STAT_INC(stats.tdsignal_refused) < SIG_LOG_MAX)
            lkl_printf("ps5: tdsignal refused td=%p has no proc\n", td);
        return;
    }
    lock = (const volatile sig_u64a *)(p + ps5_fw(PS5_FW_PS5_OFF_PROC_LOCK_WORD));
    if ((*lock & ~ps5_fw(PS5_FW_PS5_CONST_MTX_FLAGMASK)) != (ps5_u64)curthread()) {
        if (PS5_STAT_INC(stats.tdsignal_refused) < SIG_LOG_MAX)
            lkl_printf("ps5: tdsignal refused sig=%d: proc lock not held by curthread (word %llx) td=%p proc=%p curthread=%p\n", sig, (unsigned long long)*lock, td, (const void *)p, (void *)curthread());
        return;
    }
    PS5_STAT_INC(stats.tdsignal_calls);
    raw.tdsignal(td, sig);
}

/* ---------------------------------------------------------------- kern_sigaction */

static int sigaction_refuse(const char *why, int sig)
{
    if (PS5_STAT_INC(stats.sigaction_refused) < SIG_LOG_MAX)
        lkl_printf("ps5: kern_sigaction refused sig=%d: %s\n", sig, why);
    return LKL_ENOSYS;
}

static void copy_act(volatile unsigned char *dst, const volatile unsigned char *src)
{
    ps5_u32 i;

    for (i = 0; i < ps5_fw(PS5_FW_KABI_SIZE_SIGACTION); i++)
        dst[i] = src[i];
}

/* The scratch geometry the copyin/copyout of the Sony body needs: same page offset for both addresses, the used bytes inside one 16 KiB page, 8-byte
 * alignment, and the end of the user range below the limit its range check enforces. */
static int geometry_ok(void *kva, ps5_u64 uva)
{
    ps5_u64 page = ps5_fw(PS5_FW_PS5_SIZE_SIG_PAGE);
    ps5_u64 use = 2 * ps5_fw(PS5_FW_KABI_SIZE_SIGACTION);
    ps5_u64 off = uva & (page - 1);

    return kva != 0 && uva != 0 && ((ps5_u64)kva & (page - 1)) == off && (off & 7) == 0 &&
           off + use <= page && uva + use <= ps5_fw(PS5_FW_PS5_CONST_SIG_USER_LIMIT) && uva + use > uva;
}

/*
 * kern_sigaction(td, sig, act, oact, flags): both pointers are KERNEL pointers (struct sigaction, 0x20 bytes).  The Sony body takes user pointers, so the
 * action is copied into the scratch page, the uap points into it, and the old action is copied back out.  flags must be 0 (FreeBSD's KSA_FREEBSD4/KSA_OSIGSET
 * select 4.x/old-sigset layouts the Sony body has no equivalent of).  The body locks proc+0x148 and sigacts+0xcc0 itself (0x58374c, 0x583773): the caller
 * must hold neither.  A request without act and oact needs no user memory and goes straight to the body (it only validates the signal number).
 */
int ps5_ki_kern_sigaction(void *td, int sig, const void *act, void *oact, int flags)
{
    struct ps5_sig_uap uap;
    void *kva = 0;
    ps5_u64 uva = 0;
    int err;

    if (td == 0)
        return sigaction_refuse("no thread", sig);
    if (flags != 0)
        return sigaction_refuse("flags other than 0 have no Sony equivalent", sig);
    uap.sig = (ps5_u32)sig;
    uap.pad = 0;
    uap.act = 0;
    uap.oact = 0;
    if (act == 0 && oact == 0) {
        PS5_STAT_INC(stats.sigaction_calls);
        return raw.sigaction(td, &uap);
    }
    if (scratch.map == 0 || scratch.unmap == 0)
        return sigaction_refuse("no scratch page supplied by the core", sig);
    err = scratch.map(scratch.ctx, &kva, &uva);
    if (err != 0) {
        if (PS5_STAT_INC(stats.sigaction_refused) < SIG_LOG_MAX)
            lkl_printf("ps5: kern_sigaction sig=%d: scratch map failed errno %d\n", sig, err);
        return err;
    }
    PS5_STAT_INC(stats.scratch_maps);
    if (!geometry_ok(kva, uva)) {
        scratch.unmap(scratch.ctx);
        return sigaction_refuse("scratch page geometry outside the copyin/copyout contract", sig);
    }
    if (act != 0) {
        copy_act((volatile unsigned char *)kva, (const volatile unsigned char *)act);
        uap.act = uva;
    }
    if (oact != 0)
        uap.oact = uva + ps5_fw(PS5_FW_KABI_SIZE_SIGACTION);
    PS5_STAT_INC(stats.sigaction_calls);
    err = raw.sigaction(td, &uap);
    if (err == 0 && oact != 0)
        copy_act((volatile unsigned char *)oact,
                 (const volatile unsigned char *)kva + ps5_fw(PS5_FW_KABI_SIZE_SIGACTION));
    scratch.unmap(scratch.ctx);
    return err;
}
