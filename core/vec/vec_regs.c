/*
 * vec_regs.c - trapframe <-> struct lkl_vec_regs (= struct lkl_ext_user_regs) and the FreeBSD -> Linux
 * signal/trap number translations.  Pure functions of the kabi table: host-unit-tested.
 *
 * Trapframe field widths (sys/x86/include/frame.h, both tiers): the GPRs, rip, rsp, rflags, cs, ss, err
 * and addr are 64-bit (register_t); trapno and flags are 32-bit; fs/gs/es/ds are 16-bit.
 */
#include "vec_internal.h"

int vec_fsgsbase_cache = -1;          /* see vec_internal.h vec_fsgsbase_enabled() */

#ifdef LKL_VEC_TEST
/* The host-test hook declared in vec_internal.h; defined here (not in a test file) so every host test that links vec_regs.c resolves it.  Test builds only. */
void (*vec_test_base_stored)(void *pcb);
void (*vec_test_sync_bases)(void *pcb);
unsigned long (*vec_test_read_cr4)(void);
int vec_test_fsgsbase_enabled(void) { return vec_fsgsbase_enabled(); }   /* the inline of vec_internal.h, callable from the test */
#endif

/* Native selector -> the Linux image: the base-driven selector and the null selector both read as 0 (Linux shows fs=0 for a thread whose base is set by
 * arch_prctl); anything else is a real selector (an LDT selector the guest loaded) and is shown as is.  (Null maps to itself.) */
static inline u64
vec_sel_to_linux(u16 sel, u64 std)
{
    return sel == (u16)std ? 0 : sel;
}

unsigned int
lkl_vec_ldt_entries(void)
{
    u32 n = VK->k_LDT_MAX;

    if (n == 0)
        return LKL_VEC_LDT_DEFAULT;
    return n < 4 ? 4 : n > 8192 ? 8192 : n;
}

/*
 * FS base watch (docs/KERNEL_LKL_KPI.md, the Borderlands 4 "Background Work" fault loop: a first read at 0xffffffffffffffe8 is %fs:-0x18 with an FS base of 0).  The core is the only writer of a
 * guest thread's pcb_fsbase (lkl_vec_regs_to_tf: the base the guest asked for), so the value read at the next entry must be the value the last return left there.  `fsbase_exit` is that value; an
 * entry that finds another one records the event in the thread's ktask (nothing is printed here: this is the trap path) and vec_handle logs it ("core: vec fsbase moved").  Without CR4.FSGSBASE
 * (the PS5 kernel never sets it) nobody else may change a base, so any change counts; with it, user wrfsbase is legal and only a base that became 0 counts.
 */
static void
vec_fsbase_entry(const void *pcb, u64 fs_base)
{
    void *td;
    struct lkl_ktask *kt;

#ifdef LKL_VEC_TEST
    return;                         /* the host test's mock threads carry no ktask: the watch is exercised by the VM tier and the console */
#endif
    td = vec_curthread();
    if (td == NULL || TD_PCB(td) != pcb)
        return;
    kt = vec_ktask_of(td);
    if (kt == NULL || !kt->fsbase_known || kt->fsbase_exit == fs_base)
        return;
    if (vec_fsgsbase_enabled() && fs_base != 0)
        return;
    kt->fsbase_was = kt->fsbase_exit;
    kt->fsbase_now = fs_base;
    __atomic_store_n(&kt->fsbase_event, 1, __ATOMIC_RELEASE);
}

static void
vec_fsbase_exit(const void *pcb)
{
    void *td;
    struct lkl_ktask *kt;

#ifdef LKL_VEC_TEST
    return;
#endif
    td = vec_curthread();
    if (td == NULL || TD_PCB(td) != pcb)
        return;
    kt = vec_ktask_of(td);
    if (kt == NULL)
        return;
    kt->fsbase_exit = FLD64(pcb, VK->pcb_pcb_fsbase);
    kt->fsbase_known = 1;
}

void
lkl_vec_regs_from_tf(const void *tf, const void *pcb, u64 orig_rax, struct lkl_vec_regs *o)
{
#define G(f) o->f = TF64(tf, tf_##f)
    G(r15); G(r14); G(r13); G(r12); G(rbp); G(rbx); G(r11); G(r10); G(r9); G(r8);
    G(rax); G(rcx); G(rdx); G(rsi); G(rdi);
    o->orig_rax = orig_rax;
    G(rip); G(cs); G(rflags); G(rsp); G(ss);
#undef G
    vec_sync_user_bases((void *)pcb);       /* take the LIVE bases (user wrfsbase/wrgsbase) before reading the pcb's */
    o->fs_base = FLD64(pcb, VK->pcb_pcb_fsbase);
    o->gs_base = FLD64(pcb, VK->pcb_pcb_gsbase);
    vec_fsbase_entry(pcb, o->fs_base);
    o->fs = vec_sel_to_linux(FLD16(tf, VK->trapframe_tf_fs), VK->k_UFSSEL);
    o->gs = vec_sel_to_linux(FLD16(tf, VK->trapframe_tf_gs), VK->k_UGSSEL);
    if (o->cs != VK->k_UCODESEL) {
        struct lkl_ktask *kt = vec_ktask_of(vec_curthread());

        if (kt != NULL && kt->ia32_process) {
            o->fs = FLD16(tf, VK->trapframe_tf_fs);
            o->gs = FLD16(tf, VK->trapframe_tf_gs);
        }
    }
}

int
lkl_vec_regs_to_tf(void *tf, void *pcb, const struct lkl_vec_regs *in, unsigned ia32_process)
{
    int rejected = 0;

#define S(f) TF64(tf, tf_##f) = in->f
    S(r15); S(r14); S(r13); S(r12); S(rbp); S(rbx); S(r11); S(r10); S(r9); S(r8);
    S(rax); S(rcx); S(rdx); S(rsi); S(rdi);
    S(rip); S(rsp);
#undef S
    /* Linux regs->flags is not trusted: iretq from CPL0 loads IOPL/NT/VM, so keep only the user bits. */
    TF64(tf, tf_rflags) = (in->rflags & LKL_VEC_RFLAGS_USER) | LKL_VEC_RFLAGS_FIXED;
    /* cs/ss: the native 64-bit user selector or an LDT selector (compat-mode code; Linux validated it against the mm's LDT).  Anything else - Linux's own
     * constants (0x33/0x2b: the Linux side uses them before a task's first entry), a selector of another table - keeps the entry's selector and is counted
     * (sel_rejects), but is NOT an error of the write-back (the return value counts refused bases only): the selector the hardware has is always valid. */
    if (in->cs != TF64(tf, tf_cs)) {
        if (in->cs == VK->k_UCODESEL || (in->cs <= 0xffff && LKL_VEC_SEL_IS_LDT((u32)in->cs)))
            TF64(tf, tf_cs) = in->cs;
        else
            VEC_STAT(sel_rejects);
    }
    if (in->ss != TF64(tf, tf_ss)) {
        if (in->ss == VK->k_UDATASEL || (in->ss <= 0xffff && LKL_VEC_SEL_IS_LDT((u32)in->ss)))
            TF64(tf, tf_ss) = in->ss;
        else
            VEC_STAT(sel_rejects);
    }

    /* Sysret would zero r8-r10 and load rcx/r11 from rip/rflags: always leave through the full iret path.
     *
     * This MUST come before pcb_fsbase/pcb_gsbase are touched below, and the fence is what keeps the compiler from sinking it: the syscall entry cleared
     * PCB_FULL_IRET and the live FSBASE/KGSBASE MSRs still hold the user's current bases, and this code runs preemptible.  cpu_switch (11.4 and 14.4) on a
     * switch-out with PCB_FULL_IRET CLEAR saves the live MSR bases into pcb_fsbase/pcb_gsbase and sets the flag (so the exit path reloads them); a switch-out
     * between the pcb_fsbase store and a later flag-set therefore overwrote the new base with the stale live one (arch_prctl(ARCH_SET_FS) lost: the next
     * %fs:0x10 of a fresh ld.so read address 0x10, "gpgv segfault at 10 in ld-linux ip+0x13eeb").  With the flag already set cpu_switch skips the save. */
    __atomic_fetch_or(&FLD32(pcb, VK->pcb_pcb_flags), VK->k_PCB_FULL_IRET, __ATOMIC_SEQ_CST);

    /* fs/gs bases reach the CPU through pcb_fsbase/pcb_gsbase when tf_fs/tf_gs hold the user selectors
     * (amd64/exception.S ld_fs/ld_gs), exactly as sysarch(AMD64_SET_FSBASE) does. */
    if (in->fs_base != FLD64(pcb, VK->pcb_pcb_fsbase)) {
        if (in->fs_base < LKL_VEC_TASK_SIZE) {
            FLD64(pcb, VK->pcb_pcb_fsbase) = in->fs_base;
            VEC_BASE_STORED(pcb);
            if (in->cs != VK->k_UCODESEL && in->fs_base <= 0xffffffffull && VI->update_gdt_fsbase != NULL) {
                void *td = vec_curthread();
                if (TD_PCB(td) == pcb)
                    VI->update_gdt_fsbase(td, (u32)in->fs_base);
            }
        } else {
            rejected++;
            VEC_STAT(base_rejects);
        }
    }
    if (in->gs_base != FLD64(pcb, VK->pcb_pcb_gsbase)) {
        if (in->gs_base < LKL_VEC_TASK_SIZE) {
            FLD64(pcb, VK->pcb_pcb_gsbase) = in->gs_base;
            VEC_BASE_STORED(pcb);
            if (in->cs != VK->k_UCODESEL && in->gs_base <= 0xffffffffull && VI->update_gdt_gsbase != NULL) {
                void *td = vec_curthread();
                if (TD_PCB(td) == pcb)
                    VI->update_gdt_gsbase(td, (u32)in->gs_base);
            }
        } else {
            rejected++;
            VEC_STAT(base_rejects);
        }
    }
    /* fs/gs: 0 = base-driven (the standard selector: the base reaches the CPU from pcb_fsbase/pcb_gsbase); an LDT selector loads its descriptor, whose base
     * Linux put into fs_base/gs_base above (so FreeBSD's own post-selector wrmsr of pcb_fsbase on 14.4 writes the same value). */
    /* ELF32 exec's null FS must stay null: a native FS32 selector would falsely advertise a preloader-owned Linux TLS slot. */
    if (ia32_process && in->fs == 0)
        FLD16(tf, VK->trapframe_tf_fs) = 0;
    else if (in->fs == 0 || in->fs == VK->k_UFSSEL)
        FLD16(tf, VK->trapframe_tf_fs) = (u16)VK->k_UFSSEL;
    else if (in->fs <= 0xffff && LKL_VEC_SEL_IS_LDT((u32)in->fs))
        FLD16(tf, VK->trapframe_tf_fs) = (u16)in->fs;
    else {
        FLD16(tf, VK->trapframe_tf_fs) = (u16)VK->k_UFSSEL;
        VEC_STAT(sel_rejects);
    }
    if (in->gs == 0 || in->gs == VK->k_UGSSEL)
        FLD16(tf, VK->trapframe_tf_gs) = (u16)VK->k_UGSSEL;
    else if (in->gs <= 0xffff && LKL_VEC_SEL_IS_LDT((u32)in->gs))
        FLD16(tf, VK->trapframe_tf_gs) = (u16)in->gs;
    else {
        FLD16(tf, VK->trapframe_tf_gs) = (u16)VK->k_UGSSEL;
        VEC_STAT(sel_rejects);
    }
    vec_fsbase_exit(pcb);
    return rejected;
}

/* ---- debug registers ---------------------------------------------------------------------------- */

#define DR7_RESERVED 0xfc00ull          /* kept as cpu_switch keeps them */
#define DR6_CLEAR    0xffff0ff0ull
#ifdef LKL_VEC_TEST
u64 vec_test_dr[8];
#define READ_DR(n)     vec_test_dr[n]
#define WRITE_DR(n, v) (vec_test_dr[n] = (v))
#else
#define READ_DR(n)     ({ u64 v_; __asm__ volatile("movq %%db" #n ", %0" : "=r"(v_)); v_; })
#define WRITE_DR(n, v) __asm__ volatile("movq %0, %%db" #n : : "r"((u64)(v)))
#endif

/*
 * While PCB_DBREGS is set, cpu_switch keeps the debug registers with the thread: it saves them and switches the breakpoints off when the thread leaves the CPU, and loads them when it
 * returns.  So the bit is set before the first breakpoint is switched on and cleared after the last one is off, and what is written in between may be interrupted anywhere.
 */
void
lkl_vec_set_traps(const struct lkl_native_thread *id, const struct lkl_vec_traps *traps)
{
    void *td = vec_curthread();
    struct lkl_ktask *kt;
    u32 *word;
    u64 off;

    if (!vec_native_is_self(id, td) || (kt = vec_ktask_of(td)) == NULL)
        return;
    word = &FLD32(TD_PCB(td), VK->k_PCB_DBREGS_WORD);
    if (traps->dr7 & 0xff) {
        __atomic_fetch_or(word, VK->k_PCB_DBREGS, __ATOMIC_SEQ_CST);
        off = READ_DR(7) & DR7_RESERVED;
        WRITE_DR(7, off);
        WRITE_DR(0, traps->dr[0]);
        WRITE_DR(1, traps->dr[1]);
        WRITE_DR(2, traps->dr[2]);
        WRITE_DR(3, traps->dr[3]);
        WRITE_DR(6, DR6_CLEAR);
        WRITE_DR(7, off | traps->dr7);
        kt->debugregs = 1;
    } else if (kt->debugregs) {
        WRITE_DR(7, READ_DR(7) & DR7_RESERVED);
        __atomic_fetch_and(word, ~VK->k_PCB_DBREGS, __ATOMIC_SEQ_CST);
        kt->debugregs = 0;
    }
    /* A call the core answers copies to user memory by its user address, which a breakpoint may be watching: Linux's own copies never do. */
    kt->direct_only = kt->debugregs || traps->direct_start != 0 || traps->direct_len != ~0ull;
    kt->direct_start = traps->direct_start;
    kt->direct_len = kt->debugregs ? 0 : traps->direct_len;
}

/* The DR6 of the debug exception this thread has just taken (never 0), or 0 when it has no debug registers. */
u32
vec_debug_status(const struct lkl_ktask *kt)
{
    u32 dr6;

    if (!kt->debugregs)
        return 0;
    dr6 = (u32)READ_DR(6);
    WRITE_DR(6, DR6_CLEAR);             /* the CPU only ever adds bits */
    return dr6;
}

/* ---- FreeBSD -> Linux numbers ----------------------------------------------------------------- */

int
lkl_vec_signal_to_linux(int s)
{
    switch (s) {
    case 7:  return 7;      /* SIGEMT: no Linux equivalent, report as SIGBUS */
    case 10: return 7;      /* SIGBUS */
    case 12: return 31;     /* SIGSYS */
    default: return s;      /* SIGILL 4, SIGTRAP 5, SIGFPE 8, SIGSEGV 11 are identical */
    }
}

int
lkl_vec_code_to_linux(int bsd_signo, int code)
{
    if (bsd_signo == 8) {                   /* SIGFPE: FPE_INTOVF/FPE_INTDIV are 1/2 on FreeBSD, 2/1 on Linux */
        if (code == 1)
            return 2;
        if (code == 2)
            return 1;
    }
    return code;
}

/* sys/x86/include/trap.h T_* -> x86 exception vector (the table of amd64/linux/linux_sysvec.c). */
int
lkl_vec_trapno_to_linux(int t)
{
    static const signed char map[] = {
        -1, 6, -1, 3, -1, -1, 16, -1, -1, 13,      /* 0..9:  T_PRIVINFLT 1, T_BPTFLT 3, T_ARITHTRAP 6, T_PROTFLT 9 */
        1, -1, 14, -1, 17, -1, -1, -1, 0, 2,       /* 10..19: T_TRCTRAP, T_PAGEFLT 12, T_ALIGNFLT 14, T_DIVIDE 18, T_NMI */
        4, 5, 7, 8, 9, 10, 11, 12, 18, 19,         /* 20..29: OFLOW BOUND DNA DOUBLEFLT FPOPFLT TSSFLT SEGNPFLT STKFLT MCHK XMMFLT */
        15                                         /* 30: T_RESERVED */
    };

    if (t < 0 || (unsigned)t >= sizeof(map))
        return 255;                                 /* LINUX_T_UNKNOWN */
    return map[t] < 0 ? 255 : map[t];
}
