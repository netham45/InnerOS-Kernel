/*
 * ps5_p3_return_host.c - the Linux-registers -> user-mode half of the core, run against the RETAIL 10.60 trapframe / pcb layout.
 *
 * What it proves (docs/ps5_p3/return_path.md): the REAL core/vec/vec_regs.c (lkl_vec_regs_to_tf / lkl_vec_regs_from_tf) and the REAL
 * core/proc/proc_start.c proc_frame_init, driven by the kabi the PS5 target fills from the golden firmware table, write a trapframe
 * and pcb that a model of Sony's 10.60 return-to-user code turns into the intended CPU state.
 *
 * The model (exit_model) is a transcription of the instructions of kernel_1060.bin at raw 0x2524d0-0x2526ed (the common user return:
 * AST loop, FULL_IRET segment/base reload, register restore, iretq), 0x252b44-0x252c97 (the syscall return: sysretq only with PCB_FULL_IRET
 * clear), 0x24fba0 (fork_trampoline) and 0x42be54-0x42be86 (the iretq fault fixup).  Its offsets are LITERALS below, independent of the
 * table the core uses; tests/ps5_p3_return_host.py re-derives every literal from the image (SKIP without the image).
 *
 * Built by tests/ps5_p3_return_host.py (never run on a console).  MUT_* macros select the mutants the script builds (each must fail).
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "proc_internal.h"
#include "ps5_fw_golden.h"

typedef uint8_t  U8;
typedef uint16_t U16;
typedef uint32_t U32;
typedef uint64_t U64;

/* ---- what the core links against ------------------------------------------------------------------------------------------------------ */

struct lkl_kimports lkl_core_imports;
struct lkl_kabi lkl_core_kabi;
struct lkl_vec_stats vec_stats;
unsigned long long vec_test_kernel_base = 0xffff800000000000ull;
static void *the_td;
static void *cur_td(void) { return the_td; }
void *(*vec_test_curthread)(void) = cur_td;
struct lkl_ktask *vec_ktask_of(void *td) { (void)td; return NULL; }
static int ia32_answer;
int lkl_ext_user_ia32_task(void *h) { (void)h; return ia32_answer; }
/* hidden-visibility symbols of the rest of core/proc that proc_start.c references but proc_frame_init never reaches */
struct proc_global proc_g;
const struct lkl_et_xstate_ops proc_xstate_ops;
void proc_lock(void) {}
void proc_unlock(void) {}
void proc_plock(void *proc) { (void)proc; }
void proc_punlock(void *proc) { (void)proc; }
void proc_ep_unlink(struct lkl_endpoint *ep) { (void)ep; }
void proc_kick_notifier(void *opaque) { (void)opaque; abort(); } /* a frame-only test must never publish a signal notifier */
int proc_inject_hit(unsigned step) { (void)step; return 0; }

/* ---- the PS5 kabi exactly as ps5_tables.c fills it ------------------------------------------------------------------------------------- */

static void fill_kabi(void)
{
    struct lkl_kabi *abi = &lkl_core_kabi;

    memset(abi, 0, sizeof(*abi));
    abi->magic = LKL_KABI_MAGIC;
    abi->version = LKL_KABI_VERSION;
    abi->size = sizeof(*abi);
    abi->target_major = 11;
    abi->target_flags = LKL_KABI_T_PS5;
#define X(s, f) abi->s##_##f = LKL_KABI_ABSENT;
    LKL_KABI_OFFSETS(X)
    LKL_KABI_OPTIONAL_OFFSETS(X)
#undef X
#define X(s, f, id) abi->s##_##f = ps5_fw(id);
    PS5_FW_KABI_OFFSET_FIELDS(X)
#undef X
#define X(s, id) abi->sizeof_##s = ps5_fw(id);
    PS5_FW_KABI_SIZE_FIELDS(X)
#undef X
#define X(c) abi->k_##c = ps5_fw(PS5_FW_KABI_CONSTANT_##c);
    X(LKL_KICK_SIG) X(MAXCOMLEN) X(PCATCH) X(PCB_FULL_IRET)
    X(PS_NOCLDWAIT) X(P_HADTHREADS) X(SA_NODEFER) X(SO_RCV)
    X(SO_SND) X(SRQ_HOLDTD) X(SYSENT_NARG_SIZE) X(SY_THR_STATIC)
    X(TDP_EXECVMSPC) X(TDS_CAN_RUN) X(TF_HASSEGS) X(T_PAGEFLT)
    X(UCODESEL) X(UDATASEL) X(UFSSEL) X(UGSSEL) X(UIO_SYSSPACE)
#undef X
    abi->k_SYSENT_FLAGS_SIZE = ps5_fw(PS5_FW_PS5_CONST_SYSENT_FLAGS_SIZE);
    abi->k_M_EXEC = ps5_fw(PS5_FW_PS5_CONST_M_EXEC);
    abi->k_LDT_MAX = 0;
#ifdef MUT_TF_RIP
    abi->trapframe_tf_rip = 0xe0;
#endif
#ifdef MUT_TF_CS
    abi->trapframe_tf_cs = 0xe8;
#endif
#ifdef MUT_TF_RFLAGS
    abi->trapframe_tf_rflags = 0xf0;
#endif
#ifdef MUT_TF_RSP
    abi->trapframe_tf_rsp = 0xf8;
#endif
#ifdef MUT_TF_FLAGS
    abi->trapframe_tf_flags = 0x84;
#endif
#ifdef MUT_TF_FS
    abi->trapframe_tf_fs = 0x7e;
#endif
#ifdef MUT_UCODESEL
    abi->k_UCODESEL = 0x33;
#endif
#ifdef MUT_UDATASEL
    abi->k_UDATASEL = 0x2b;
#endif
#ifdef MUT_FULL_IRET
    abi->k_PCB_FULL_IRET = 2;
#endif
#ifdef MUT_PCB_FSBASE
    abi->pcb_pcb_fsbase = 0x48;
#endif
#ifdef MUT_SIZEOF_TF
    abi->sizeof_trapframe = 0xe8;
#endif
#ifdef MUT_PCB_FLAGS
    abi->pcb_pcb_flags = 0x104;
#endif
}

/* ---- the literals, from the disassembly of kernel_1060.bin ----------------------------------------------------------------------------- */

enum {
    L_RDI = 0x00, L_RSI = 0x08, L_RDX = 0x10, L_RCX = 0x18, L_R8 = 0x20, L_R9 = 0x28, L_RAX = 0x30, L_RBX = 0x38, L_RBP = 0x40, L_R10 = 0x48,
    L_R11 = 0x50, L_R12 = 0x58, L_R13 = 0x60, L_R14 = 0x68, L_R15 = 0x70, L_TRAPNO = 0x78, L_FS = 0x7c, L_GS = 0x7e, L_ADDR = 0x80, L_FLAGS = 0x88,
    L_ES = 0x8c, L_DS = 0x8e, L_ERR = 0xe0, L_RIP = 0xe8, L_CS = 0xf0, L_RFLAGS = 0xf8, L_RSP = 0x100, L_SS = 0x108, L_SIZE = 0x110,
    L_PCB_FLAGS = 0x100, L_PCB_FSBASE = 0x40, L_PCB_GSBASE = 0x48, L_PCB_SAVE = 0x148,
    L_TD_FRAME = 0x460, L_TD_PCB = 0x3f8,
};
#define SEL_UCODE 0x43u
#define SEL_UDATA 0x3bu
#define SEL_UFS   0x13u
#define SEL_UGS   0x1bu
#define FULL_IRET 1u
#define TFL_HASSEGS 1u
#define TFL_MSRS  8u
#define USER_MASK 0x40dd5ull        /* CF PF AF ZF SF TF DF OF AC */
#define TASK_SIZE 0x00007ffffffff000ull

static int fails;
#define CHECK(c, ...) do { if (!(c)) { fails++; printf("FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)

static void check_kabi_literals(void)
{
    const struct lkl_kabi *k = &lkl_core_kabi;
#define EQ(f, v) CHECK((U64)k->f == (U64)(v), "kabi %s = %#llx, disassembly says %#llx", #f, (unsigned long long)k->f, (unsigned long long)(v))
    EQ(trapframe_tf_rdi, L_RDI); EQ(trapframe_tf_rsi, L_RSI); EQ(trapframe_tf_rdx, L_RDX); EQ(trapframe_tf_rcx, L_RCX);
    EQ(trapframe_tf_r8, L_R8); EQ(trapframe_tf_r9, L_R9); EQ(trapframe_tf_rax, L_RAX); EQ(trapframe_tf_rbx, L_RBX);
    EQ(trapframe_tf_rbp, L_RBP); EQ(trapframe_tf_r10, L_R10); EQ(trapframe_tf_r11, L_R11); EQ(trapframe_tf_r12, L_R12);
    EQ(trapframe_tf_r13, L_R13); EQ(trapframe_tf_r14, L_R14); EQ(trapframe_tf_r15, L_R15);
    EQ(trapframe_tf_trapno, L_TRAPNO); EQ(trapframe_tf_fs, L_FS); EQ(trapframe_tf_gs, L_GS); EQ(trapframe_tf_addr, L_ADDR);
    EQ(trapframe_tf_flags, L_FLAGS); EQ(trapframe_tf_es, L_ES); EQ(trapframe_tf_ds, L_DS); EQ(trapframe_tf_err, L_ERR);
    EQ(trapframe_tf_rip, L_RIP); EQ(trapframe_tf_cs, L_CS); EQ(trapframe_tf_rflags, L_RFLAGS); EQ(trapframe_tf_rsp, L_RSP);
    EQ(trapframe_tf_ss, L_SS); EQ(sizeof_trapframe, L_SIZE);
    EQ(pcb_pcb_flags, L_PCB_FLAGS); EQ(pcb_pcb_fsbase, L_PCB_FSBASE); EQ(pcb_pcb_gsbase, L_PCB_GSBASE); EQ(pcb_pcb_save, L_PCB_SAVE);
    EQ(thread_td_frame, L_TD_FRAME); EQ(thread_td_pcb, L_TD_PCB);
    EQ(k_UCODESEL, SEL_UCODE); EQ(k_UDATASEL, SEL_UDATA); EQ(k_UFSSEL, SEL_UFS); EQ(k_UGSSEL, SEL_UGS);
    EQ(k_PCB_FULL_IRET, FULL_IRET); EQ(k_TF_HASSEGS, TFL_HASSEGS);
#undef EQ
}

/* ---- the machine: a thread, its trapframe (with canary) and pcb -------------------------------------------------------------------------- */

struct machine {
    U8 *td, *frame_mem, *frame, *pcb;
};

#define CANARY 0xc3
static void m_init(struct machine *m)
{
    m->td = calloc(1, 0x800);
    m->frame_mem = calloc(1, L_SIZE + 64);
    m->frame = m->frame_mem;
    m->pcb = calloc(1, 0x400);
    memset(m->frame_mem + L_SIZE, CANARY, 64);
    *(U8 **)(m->td + L_TD_FRAME) = m->frame;
    *(U8 **)(m->td + L_TD_PCB) = m->pcb;
    the_td = m->td;
}
static void m_free(struct machine *m) { free(m->td); free(m->frame_mem); free(m->pcb); }
static int canary_ok(const struct machine *m)
{
    for (int i = 0; i < 64; i++)
        if (m->frame_mem[L_SIZE + i] != CANARY)
            return 0;
    return 1;
}
#define R64(b, o) (*(U64 *)((b) + (o)))
#define R32(b, o) (*(U32 *)((b) + (o)))
#define R16(b, o) (*(U16 *)((b) + (o)))

/* the frame a trap / syscall entry stub leaves (0x252aa0..0x252b0d, 0x24ee7b): user selectors, HASSEGS, pcb PCB_FULL_IRET clear (0x252971) */
static void m_entry_frame(struct machine *m)
{
    R64(m->frame, L_CS) = SEL_UCODE; R64(m->frame, L_SS) = SEL_UDATA; R32(m->frame, L_FLAGS) = TFL_HASSEGS;
    R16(m->frame, L_FS) = (U16)SEL_UFS; R16(m->frame, L_GS) = (U16)SEL_UGS; R16(m->frame, L_ES) = (U16)SEL_UDATA; R16(m->frame, L_DS) = (U16)SEL_UDATA;
    R64(m->frame, L_RFLAGS) = 0x246;
    R32(m->pcb, L_PCB_FLAGS) = 0;
}

/* ---- Sony's return path, as disassembled -------------------------------------------------------------------------------------------------- */

struct cpu {
    U64 gpr[15];            /* rdi rsi rdx rcx r8 r9 rax rbx rbp r10 r11 r12 r13 r14 r15 */
    U64 rip, cs, rflags, rsp, ss;
    U16 fs, gs, es, ds;
    U64 fsbase, gsbase;     /* the user's bases once in user mode (GS: KERNEL_GS_BASE before swapgs) */
    int seg_loaded;         /* 0x2524fb..0x2525a5 ran (PCB_FULL_IRET set) */
    int msrs_restored;      /* tf_flags & 8: MSRs 0xc0000110-117 written from frame+0xa0..0xd8 */
    int iretq_gp;           /* iretq faulted: the 0x42be54 fixup re-enters trap() as a user #GP (trapno 9) at the frame's rip */
};

static U64 ldt_base_of(U16 sel) { return 0x10000ull * (sel >> 3) + 0xa5000; }    /* the hardware descriptor base of a user LDT selector in these tests */

static int canonical(U64 a) { return ((int64_t)(a << 16) >> 16) == (int64_t)a; }

static void exit_model(const U8 *tf, const U8 *pcb, const struct cpu *live, struct cpu *o)
{
    U32 pflags = R32(pcb, L_PCB_FLAGS), tflags = R32(tf, L_FLAGS);
    U16 fs = R16(tf, L_FS), gs = R16(tf, L_GS), es = R16(tf, L_ES), ds = R16(tf, L_DS);

    *o = *live;                                         /* what the CPU holds when nothing below runs */
    o->seg_loaded = o->msrs_restored = o->iretq_gp = 0;
    if (R64(tf, L_CS) & 3) {                            /* 0x2524d8: user return */
        if (pflags & FULL_IRET) {                       /* 0x252512 */
            o->seg_loaded = 1;
            if (!(tflags & TFL_HASSEGS)) {              /* 0x252523 -> 0x2526ef */
                ds = es = (U16)SEL_UDATA;
                fs = (U16)SEL_UFS;
                gs = (U16)SEL_UGS;
            }
            o->fs = fs;                                 /* 0x252539 mov fs, eax */
            o->fsbase = fs == SEL_UFS ? R64(pcb, L_PCB_FSBASE) : ldt_base_of(fs);       /* 0x25253b cmp ax,0x13; wrmsr FSBASE <- pcb+0x40 */
            o->gs = gs;                                 /* 0x252564 mov gs, esi */
            o->gsbase = gs == SEL_UGS ? R64(pcb, L_PCB_GSBASE) : ldt_base_of(gs);       /* 0x25257c cmp si,0x1b; KERNEL_GS_BASE <- pcb+0x48 */
            o->es = es;                                 /* 0x252597 */
            o->ds = ds;                                 /* 0x25259e */
        }
        if (tflags & TFL_MSRS)                          /* 0x2525a5 */
            o->msrs_restored = 1;
    }
    for (int i = 0; i < 15; i++)                        /* 0x25268e..0x2526d3: every GPR from the frame (iretq path loads all of them) */
        o->gpr[i] = R64(tf, i * 8);
    o->rip = R64(tf, L_RIP); o->cs = R64(tf, L_CS); o->rflags = R64(tf, L_RFLAGS); o->rsp = R64(tf, L_RSP); o->ss = R64(tf, L_SS);
    o->iretq_gp = !canonical(o->rip);                   /* iretq #GP on a non-canonical RIP: 0x42be54-0x42be86 -> doreti_iret_fault 0x252720 */
}

/* The syscall return (0x252b44): sysretq unless PCB_FULL_IRET, and it zeroes r8-r10 and rebuilds rcx/r11 from rip/rflags. */
static int syscall_exit_is_sysret(const U8 *pcb) { return !(R32(pcb, L_PCB_FLAGS) & FULL_IRET); }

/* ---- the writers under test ------------------------------------------------------------------------------------------------------------ */

static int hook_seen, hook_full_iret_at_store;
static void on_base_stored(void *pcb)
{
    hook_seen++;
    hook_full_iret_at_store &= (R32((U8 *)pcb, L_PCB_FLAGS) & FULL_IRET) != 0;      /* literal flag offset/value: the bit must already be set when a base lands */
}

static struct lkl_vec_regs base_regs(void)
{
    struct lkl_vec_regs r;

    memset(&r, 0, sizeof(r));
    r.r15 = 0x1515; r.r14 = 0x1414; r.r13 = 0x1313; r.r12 = 0x1212; r.rbp = 0x7ffffffdeff0; r.rbx = 0xb1b1;
    r.r11 = 0x1111; r.r10 = 0x1010; r.r9 = 0x909; r.r8 = 0x808; r.rax = 0xa0a; r.rcx = 0xc0c; r.rdx = 0xd0d; r.rsi = 0x5151; r.rdi = 0xd1d1;
    r.rip = 0x401000; r.rsp = 0x7ffffffde000; r.rflags = 0x246;
    r.cs = 0x33; r.ss = 0x2b;                           /* Linux's own constants: what a task holds before its first entry */
    r.fs_base = 0x7ffff7d8a740; r.gs_base = 0;
    return r;
}

static void expect_gprs(const struct cpu *c, const struct lkl_vec_regs *r, const char *what)
{
    const U64 want[15] = { r->rdi, r->rsi, r->rdx, r->rcx, r->r8, r->r9, r->rax, r->rbx, r->rbp, r->r10, r->r11, r->r12, r->r13, r->r14, r->r15 };

    for (int i = 0; i < 15; i++)
        CHECK(c->gpr[i] == want[i], "%s: gpr[%d] = %#llx, want %#llx", what, i, (unsigned long long)c->gpr[i], (unsigned long long)want[i]);
}

/* proc_frame_init on a frame the creator left full of junk, a pcb that is a copy of the creator's (cpu_fork bcopy: fsbase/gsbase junk, FULL_IRET set or clear). */
static void test_first_entry(unsigned pcb_flags_before)
{
    struct machine m;
    struct lkl_endpoint ep;
    struct lkl_vec_regs r = base_regs();
    struct cpu live, out;
    int rc;

    m_init(&m);
    memset(m.frame, 0xa5, L_SIZE);
    R32(m.pcb, L_PCB_FLAGS) = pcb_flags_before;
    R64(m.pcb, L_PCB_FSBASE) = 0x1111111111111111ull;
    R64(m.pcb, L_PCB_GSBASE) = 0x2222222222222222ull;
    memset(&ep, 0, sizeof(ep));
    ep.regs = r;
    ia32_answer = 0;
    hook_seen = 0; hook_full_iret_at_store = 1;
    rc = proc_frame_init(&ep, m.td);
    CHECK(rc == 0, "proc_frame_init failed: %d", rc);
    CHECK(canary_ok(&m), "proc_frame_init wrote past sizeof_trapframe");
    CHECK(hook_seen >= 1 && hook_full_iret_at_store, "pcb base stored without PCB_FULL_IRET already set (hook_seen=%d)", hook_seen);
    CHECK(R32(m.pcb, L_PCB_FLAGS) & FULL_IRET, "first entry leaves PCB_FULL_IRET clear: the user would return by sysret / without the segment+base reload");
    CHECK(!syscall_exit_is_sysret(m.pcb), "a first-entry pcb takes the sysret exit");
    /* nothing of the creator's frame survives outside the fields the core writes */
    for (int o = 0; o < L_SIZE; o++) {
        int written = (o >= L_RDI && o < L_TRAPNO) || (o >= L_FS && o < L_FS + 4) || (o >= L_FLAGS && o < L_FLAGS + 4) ||
                      (o >= L_ES && o < L_ES + 4) || (o >= L_RIP && o < L_SIZE);
        if (!written && m.frame[o] != 0)
            CHECK(0, "creator junk survived in the first frame at +%#x (= %#x)", o, m.frame[o]);
    }
    CHECK(R32(m.frame, L_FLAGS) == TFL_HASSEGS, "tf_flags = %#x, want TF_HASSEGS only (bit 8 would restore the debug MSRs from junk)", R32(m.frame, L_FLAGS));
    memset(&live, 0x5a, sizeof(live));
    exit_model(m.frame, m.pcb, &live, &out);
    CHECK(out.seg_loaded, "return skipped the segment/base reload");
    CHECK(!out.msrs_restored, "return restored the MSR block");
    CHECK(!out.iretq_gp, "iretq faults on a first frame");
    CHECK(out.rip == r.rip && out.rsp == r.rsp, "rip/rsp = %#llx/%#llx", (unsigned long long)out.rip, (unsigned long long)out.rsp);
    CHECK(out.cs == SEL_UCODE && out.ss == SEL_UDATA, "cs/ss = %#llx/%#llx, want 0x43/0x3b", (unsigned long long)out.cs, (unsigned long long)out.ss);
    CHECK(out.rflags == 0x246, "rflags = %#llx, want 0x246", (unsigned long long)out.rflags);
    CHECK(out.fs == SEL_UFS && out.gs == SEL_UGS && out.es == SEL_UDATA && out.ds == SEL_UDATA, "segs fs/gs/es/ds = %#x/%#x/%#x/%#x", out.fs, out.gs, out.es, out.ds);
    CHECK(out.fsbase == r.fs_base, "FS base = %#llx, want %#llx", (unsigned long long)out.fsbase, (unsigned long long)r.fs_base);
    CHECK(out.gsbase == 0, "GS base = %#llx, want 0 (the creator's pcb_gsbase leaked)", (unsigned long long)out.gsbase);
    expect_gprs(&out, &r, "first entry");
    m_free(&m);
}

/* The write-back at a syscall / fault return (lkl_vec_regs_to_tf on a live frame): fuzzed Linux register images. */
static U64 rng = 0x9e3779b97f4a7c15ull;
static U64 rnd(void) { rng ^= rng << 13; rng ^= rng >> 7; rng ^= rng << 17; return rng; }

static void test_writeback_fuzz(void)
{
    for (int it = 0; it < 4000; it++) {
        struct machine m;
        struct lkl_vec_regs r = base_regs();
        struct cpu live, out;
        U64 selr = rnd();
        int rc;

        m_init(&m);
        /* the entry stub's frame: HASSEGS, user selectors, pcb flag CLEAR (0x252971 clears it at every syscall entry) */
        R64(m.frame, L_CS) = SEL_UCODE; R64(m.frame, L_SS) = SEL_UDATA; R32(m.frame, L_FLAGS) = TFL_HASSEGS;
        R16(m.frame, L_FS) = (U16)SEL_UFS; R16(m.frame, L_GS) = (U16)SEL_UGS; R16(m.frame, L_ES) = (U16)SEL_UDATA; R16(m.frame, L_DS) = (U16)SEL_UDATA;
        R64(m.frame, L_RFLAGS) = 0x246;
        R64(m.pcb, L_PCB_FSBASE) = rnd() & (TASK_SIZE - 1); R64(m.pcb, L_PCB_GSBASE) = rnd() & (TASK_SIZE - 1);
        R32(m.pcb, L_PCB_FLAGS) = 0;
        for (lkl_u64 *p = &r.r15; p <= &r.rdi; p++)
            *p = rnd();
        r.rip = rnd(); r.rsp = rnd(); r.rflags = rnd();
        switch (selr & 3) { case 0: r.cs = SEL_UCODE; break; case 1: r.cs = 0x33; break; case 2: r.cs = rnd() & 0xffff; break; default: r.cs = 0x0f; break; }
        switch ((selr >> 2) & 3) { case 0: r.ss = SEL_UDATA; break; case 1: r.ss = 0x2b; break; case 2: r.ss = rnd() & 0xffff; break; default: r.ss = 0x17; break; }
        switch ((selr >> 4) & 3) { case 0: r.fs = 0; break; case 1: r.fs = SEL_UFS; break; case 2: r.fs = rnd() & 0xffff; break; default: r.fs = 0x0f; break; }
        switch ((selr >> 6) & 3) { case 0: r.gs = 0; break; case 1: r.gs = SEL_UGS; break; case 2: r.gs = rnd() & 0xffff; break; default: r.gs = 0x17; break; }
        r.fs_base = (selr >> 8) & 1 ? rnd() & (TASK_SIZE - 1) : rnd();
        r.gs_base = (selr >> 9) & 1 ? rnd() & (TASK_SIZE - 1) : rnd();
        hook_seen = 0; hook_full_iret_at_store = 1;
        rc = lkl_vec_regs_to_tf(m.frame, m.pcb, &r, 0);
        CHECK(canary_ok(&m), "write-back wrote past the frame");
        CHECK(hook_full_iret_at_store, "a base was stored before PCB_FULL_IRET was set");
        CHECK(R32(m.pcb, L_PCB_FLAGS) & FULL_IRET, "write-back left PCB_FULL_IRET clear (it %s the sysret exit)", syscall_exit_is_sysret(m.pcb) ? "takes" : "does not take");
        CHECK(!syscall_exit_is_sysret(m.pcb), "write-back leaves the sysret exit possible");
        memset(&live, 0x77, sizeof(live));
        exit_model(m.frame, m.pcb, &live, &out);
        CHECK(!(out.rflags & ~(USER_MASK | 0x202)), "rflags %#llx carries bits outside the user mask (IOPL/NT/RF/VM/ID?)", (unsigned long long)out.rflags);
        CHECK((out.rflags & 0x202) == 0x202, "rflags %#llx lost IF/bit1", (unsigned long long)out.rflags);
        CHECK((out.rflags & USER_MASK) == (r.rflags & USER_MASK), "rflags user bits %#llx != Linux %#llx", (unsigned long long)(out.rflags & USER_MASK), (unsigned long long)(r.rflags & USER_MASK));
        CHECK(out.cs == SEL_UCODE || ((out.cs & 7) == 7 && (out.cs >> 3) < 512), "cs %#llx is neither the user code selector nor an LDT selector", (unsigned long long)out.cs);
        CHECK(out.ss == SEL_UDATA || ((out.ss & 7) == 7 && (out.ss >> 3) < 512), "ss %#llx is neither the user data selector nor an LDT selector", (unsigned long long)out.ss);
        CHECK(out.fs == SEL_UFS || ((out.fs & 7) == 7 && (out.fs >> 3) < 512), "fs %#x invalid", out.fs);
        CHECK(out.gs == SEL_UGS || ((out.gs & 7) == 7 && (out.gs >> 3) < 512), "gs %#x invalid", out.gs);
        CHECK(out.es == SEL_UDATA && out.ds == SEL_UDATA, "es/ds = %#x/%#x", out.es, out.ds);
        CHECK(out.seg_loaded, "segment/base reload skipped");
        CHECK(!out.msrs_restored, "MSR block restore requested");
        CHECK(out.rip == r.rip && out.rsp == r.rsp, "rip/rsp not written");
        expect_gprs(&out, &r, "write-back");
        /* a base that Linux handed over reaches the CPU when its selector is the base-driven one (selector 0x13/0x1b) */
        if (out.fs == SEL_UFS) {
            U64 want = r.fs_base < TASK_SIZE ? r.fs_base : R64(m.pcb, L_PCB_FSBASE);
            CHECK(out.fsbase == want, "FS base %#llx, want %#llx", (unsigned long long)out.fsbase, (unsigned long long)want);
            CHECK(out.fsbase < TASK_SIZE, "a non-user FS base %#llx reached the CPU", (unsigned long long)out.fsbase);
        }
        if (out.gs == SEL_UGS) {
            U64 want = r.gs_base < TASK_SIZE ? r.gs_base : R64(m.pcb, L_PCB_GSBASE);
            CHECK(out.gsbase == want, "GS base %#llx, want %#llx", (unsigned long long)out.gsbase, (unsigned long long)want);
            CHECK(out.gsbase < TASK_SIZE, "a non-user GS base %#llx reached the CPU", (unsigned long long)out.gsbase);
        }
        CHECK((r.fs_base < TASK_SIZE && r.gs_base < TASK_SIZE) == (rc == 0), "rejected-base count %d for fs_base %#llx gs_base %#llx", rc, (unsigned long long)r.fs_base, (unsigned long long)r.gs_base);
        /* iretq: a non-canonical RIP is the fixup's business, and only that one; everything else must not fault */
        CHECK(out.iretq_gp == !canonical(r.rip), "iretq_gp %d for rip %#llx", out.iretq_gp, (unsigned long long)r.rip);
        m_free(&m);
    }
}

static void test_fixed_cases(void)
{
    struct machine m;
    struct lkl_vec_regs r = base_regs();
    struct cpu live, out;

    /* TF is a user bit: a single-step request survives, IOPL/NT/RF/VM/ID do not */
    m_init(&m);
    m_entry_frame(&m);
    r.rflags = 0x100 | 0x246 | 0x3000 | 0x4000 | 0x10000 | 0x20000 | 0x200000;
    (void)lkl_vec_regs_to_tf(m.frame, m.pcb, &r, 0);
    memset(&live, 0, sizeof(live));
    exit_model(m.frame, m.pcb, &live, &out);
    CHECK(out.rflags == (0x100 | 0x246), "TF/flag masking: rflags = %#llx, want 0x346", (unsigned long long)out.rflags);
    m_free(&m);

    /* non-canonical RIP: iretq faults and the 0x42be54 fixup (doreti_iret_fault) turns it into a user #GP at that rip: the core writes it unchanged */
    m_init(&m);
    m_entry_frame(&m);
    r = base_regs();
    r.rip = 0x0000800000000000ull;
    (void)lkl_vec_regs_to_tf(m.frame, m.pcb, &r, 0);
    memset(&live, 0, sizeof(live));
    exit_model(m.frame, m.pcb, &live, &out);
    CHECK(out.iretq_gp && R64(m.frame, L_RIP) == r.rip, "non-canonical rip not carried to the iretq fixup");
    m_free(&m);

    /* a null FS selector keeps the base-driven selector (the 64-bit process model); an LDT selector is loaded as is */
    m_init(&m);
    m_entry_frame(&m);
    r = base_regs();
    r.fs = 0x0f;                                        /* LDT slot 1, RPL 3 */
    r.fs_base = 0x12340000;
    (void)lkl_vec_regs_to_tf(m.frame, m.pcb, &r, 0);
    memset(&live, 0, sizeof(live));
    exit_model(m.frame, m.pcb, &live, &out);
    CHECK(out.fs == 0x0f && out.fsbase == ldt_base_of(0x0f), "LDT fs: sel %#x base %#llx", out.fs, (unsigned long long)out.fsbase);
    CHECK(R64(m.pcb, L_PCB_FSBASE) == 0x12340000, "pcb_fsbase of an LDT-selector task = %#llx", (unsigned long long)R64(m.pcb, L_PCB_FSBASE));
    m_free(&m);

    /* a base outside the user range: refused (count 1), the pcb keeps its old value, proc_frame_init reports the start failure */
    {
        struct lkl_endpoint ep;

        m_init(&m);
        memset(&ep, 0, sizeof(ep));
        ep.regs = base_regs();
        ep.regs.fs_base = 0xffff800000000000ull;
        ia32_answer = 0;
        R64(m.pcb, L_PCB_FSBASE) = 0x77;
        CHECK(proc_frame_init(&ep, m.td) != 0, "proc_frame_init accepted a kernel-range FS base");
        CHECK(R64(m.pcb, L_PCB_FSBASE) == 0x77, "a refused FS base was stored");
        m_free(&m);
    }

    /* the syscall exit stub (0x252b44) takes sysretq only with PCB_FULL_IRET clear: the model of "a frame nobody rewrote" */
    m_init(&m);
    m_entry_frame(&m);
    CHECK(syscall_exit_is_sysret(m.pcb), "model: a clear PCB_FULL_IRET must select sysretq");
    R32(m.pcb, L_PCB_FLAGS) = FULL_IRET;
    CHECK(!syscall_exit_is_sysret(m.pcb), "model: PCB_FULL_IRET must select iretq");
    m_free(&m);
}

int main(void)
{
    if (ps5_fw_bind_golden()) {
        fputs("failed to bind golden firmware table\n", stderr);
        return 1;
    }
    fill_kabi();
    vec_test_base_stored = on_base_stored;
    check_kabi_literals();
    if (fails == 0) {
        test_first_entry(0);
        test_first_entry(FULL_IRET);
        test_writeback_fuzz();
        test_fixed_cases();
    }
    printf("ps5_p3_return_host: %s (%d failures)\n", fails ? "FAIL" : "ok", fails);
    return fails ? 1 : 0;
}
