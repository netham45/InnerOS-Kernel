/* A guest thread spinning on sched_yield must give its PS5 CPU to a queued thread of an equal or better priority at once.  The real dispatcher (core/vec, the lease-free answer and the ordinary
 * entry, x86-64 and i386) in the mock FreeBSD world of core/vec/test/vec_host.c, the real PS5 priority policy under it (tests/ps5_sched_yield_cpu.c).  A release by itself does not yield. */
#define main vec_host_main                      /* the dispatcher test's mocks and helpers, not its tests */
#define vec_fast_try stub_vec_fast_try          /* ... and the real lease-free path (vec_fast.c) instead of its stubs */
#define vec_fast_try_ia32 stub_vec_fast_try_ia32
#define lkl_vec_fast_enable stub_fast_enable
#define lkl_vec_fastident_enable stub_fastident_enable
#define lkl_vec_fastident_enabled stub_fastident_enabled
#define lkl_vec_fast_quiesce stub_fast_quiesce
#define lkl_vec_fast_drained stub_fast_drained
#define lkl_vec_fast_stats_get stub_fast_stats_get
#include "../core/vec/test/vec_host.c"
#undef main
#undef lkl_vec_fast_enable
#include "ps5_sched_yield_cpu.h"
void lkl_vec_fast_enable(void);

/* what Linux says to the lease-free sched_yield (LKL_FAST_FUTEX_*): 0 = the guest runqueue holds only the caller, 7 = busy, take the ordinary entry */
static int g_gate, g_gate_calls;
int lkl_external_task_fast_yield(void *task) { (void)task; g_gate_calls++; return g_gate; }
int lkl_external_task_fast_bind(void *t, struct lkl_fast_bind *o) { (void)t; (void)o; return -11; }
int lkl_external_task_fast_recheck(void *t) { (void)t; return -11; }
int lkl_external_task_fast_ident(void *t, uint32_t nr, uint64_t *r) { (void)t; (void)nr; (void)r; return 1; }
int lkl_external_task_fast_futex_wake(void *t, unsigned long a, uint64_t *r) { (void)t; (void)a; (void)r; return 1; }
int lkl_external_task_fast_futex_wait(void *t, unsigned long a) { (void)t; (void)a; return 1; }
void lkl_external_futex_fast_enable(int on) { (void)on; }
void lkl_external_ident_enable(int on) { (void)on; }

static void linux_body(struct lkl_vec_regs *r) { cpu_token(); r->rax = 0; }

/* Call `nr` up to `calls` times with a thread of priority `queued` (0: none) waiting for the CPU; returns the call during which it ran. */
static unsigned long long spin(int ia32, int fast, uint64_t nr, unsigned queued, unsigned calls)
{
    static const uint8_t i80[] = { 0xcd, 0x80 };
    unsigned i;

    reset_world(); setup_frame(); umem_clear();
    if (ia32)
        umem_insn(0, 0x401000, i80, sizeof(i80));
    g_kt.linux_tid = 4243; g_kt.linux_tgid = 4242;
    g_ext[E_SYS].mutate = linux_body;
    g_gate = fast ? 0 : 7;
    g_gate_calls = 0;
    cpu_reset();
    if (queued)
        cpu_queue(queued);
    for (i = 1; i <= calls && !cpu_ran_at(); i++) {
        cpu_call(i);
        setup_frame();
        g_nlock = 0;                        /* the mock's log of the sendsig locks */
        g_tf.tf_rax = nr;
        if (ia32) {
            ksiginfo_t k;

            g_tf.tf_cs = 0x87; g_tf.tf_err = 0x402;
            mk_ksi(&k, 11, 1, 9, 0); lkl_sv_sendsig(NULL, &k, NULL);
        } else {
            CHECK_EQ(lkl_dispatch(&g_td, NULL), LKL_VEC_EJUSTRETURN);
        }
        CHECK_EQ(g_tf.tf_rax, 0);
        cpu_return();
    }
    return cpu_ran_at();
}

int main(void)
{
    static const char *const abi_name[] = { "x86-64", "i386" }, *const path_name[] = { "ordinary entry", "lease-free" };
    int ia32, fast;

    mock_fill_kabi(&lkl_core_kabi);
    lkl_core_imports.magic = LKL_KIMPORTS_MAGIC; lkl_core_imports.version = LKL_KIMPORTS_VERSION;
    lkl_core_imports.exit1 = (void *)m_exit1; lkl_core_imports.tdsignal = (void *)m_tdsignal;
    lkl_core_imports.mtx_lock_flags_ = (void *)m_mtx_lock; lkl_core_imports.mtx_unlock_flags_ = (void *)m_mtx_unlock;
    lkl_core_imports.tdfind = m_tdfind;
    lkl_core_imports.copyin = (void *)m_copyin;
    lkl_core_imports.copyout = (void *)m_copyout;
    vec_test_curthread = curthread_mock;
    cpu_boot();
    lkl_vec_fast_enable();
    lkl_vec_fastfutex_enable();

    for (ia32 = 0; ia32 < 2; ia32++) {
        const uint64_t yield_nr = ia32 ? LKL_IA32_NR_SCHED_YIELD : LKL_NR_SCHED_YIELD, getpid_nr = ia32 ? LKL_IA32_NR_GETPID : LKL_NR_GETPID;

        for (fast = 0; fast < 2; fast++) {
            static const unsigned runs_at_once[] = { 740, 720, 700 };
            unsigned long long at;
            unsigned q;

            for (q = 0; q < 3; q++) {       /* an equal thread, a better one of the same bitmap word and one of the word below */
                at = spin(ia32, fast, yield_nr, runs_at_once[q], 3 * CPU_SLICE_CALLS);
                if (at != 1)
                    printf("%s sched_yield, %s: the thread queued at %u ran at call %llu\n", abi_name[ia32], path_name[fast], runs_at_once[q], at);
                CHECK_EQ(at, 1);
                CHECK_EQ(g_gate_calls, 1);                              /* the path meant: the gate is asked once ... */
                CHECK_EQ(g_ext[E_SYS].calls, fast ? 0 : 1);            /* ... and only a busy guest runqueue enters Linux */
            }
            CHECK_EQ(spin(ia32, fast, yield_nr, 750, 3 * CPU_SLICE_CALLS), 0);     /* a worse thread does not get the CPU ... */
            CHECK_EQ(cpu_kern_yields(), 0);                                        /* ... and nothing was asked of the scheduler */
            CHECK_EQ(spin(ia32, fast, yield_nr, 800, 100), 0);                     /* a worse thread in a higher bitmap word */
            CHECK_EQ(cpu_kern_yields(), 0);
            CHECK_EQ(spin(ia32, fast, yield_nr, 0, 100), 0);                       /* nothing queued */
            CHECK_EQ(cpu_kern_yields(), 0);
        }
        /* any other call releases the token without a yield: an equal thread waits for the slice */
        CHECK_EQ(spin(ia32, 0, getpid_nr, 740, 3 * CPU_SLICE_CALLS), CPU_SLICE_CALLS);
        CHECK_EQ(cpu_kern_yields(), 0);
    }
    /* what a thread that spins on a guest lock asks: is a thread that may hold it (a token holder's 680 to the last guest priority) in line for this CPU? */
    {
        static const struct { unsigned pri; int answer; } line[] = { { 0, 0 }, { 680, 1 }, { 700, 1 }, { 740, 1 }, { 767, 1 }, { 768, 0 }, { 900, 0 }, { 68, 0 } };
        unsigned i;

        for (i = 0; i < sizeof(line) / sizeof(line[0]); i++) {
            cpu_reset();
            if (line[i].pri)
                cpu_queue(line[i].pri);
            CHECK_EQ(lkl_host_pri_hook(&g_td, LKL_PRI_ROLE_QUEUED), line[i].answer);
            CHECK_EQ(cpu_kern_yields(), 0);
        }
    }
    if (g_failed) {
        printf("ps5_sched_yield_host: %d checks, %d failed\n", g_checks, g_failed);
        return 1;
    }
    printf("ps5_sched_yield_host: %d checks ok\n", g_checks);
    return 0;
}
