/*
 * ps5_epladder_host.c - host tests of core/target/ps5/ps5_epladder.c (stage 6, the endpoint-chain ladder) against a RECORDING MOCK KERNEL.
 *
 * The mock stands in for lkl_core_imports (fork1, cpu_fork_kthread_handler, thread lock/sched_add, vmspace_exec/free, vm_map_*, vmspace_acquire_ref, page_block_*, kern_sigaction, fpugetregs/fpusetregs,
 * exit1, kern_wait6, mtx_*), for Ps5Mem's pmap wrappers (ps5_mm_enter/remove, ps5_pte_*) and for the core's host layer (thread_create, wait, wake, kproc).  It keeps the little kernel state the ladder's
 * correctness depends on (vmspaces with reference counts and a resident count, the map lock, the TDP_EXECVMSPC flag, sigacts caught bits, the FPU save area) and counts VIOLATIONS of the kernel's rules
 * (double map lock, insert without the lock, an unaligned placeholder at destroy = audit F2, a mapped group freed, exit1 with TDP_EXECVMSPC set, a vmspace destroyed with pages mapped, ...).
 * Rung 6 adds a model of the user-mode run: when the child's start function RETURNS (instead of exit1) the model checks what Sony's return path (docs/ps5_p3/return_path.md, literal offsets) would load - cs/ss/rip/rsp/
 * rflags/segments/PCB_FULL_IRET, the program bytes behind a RX mapping, p_sysent = a Linux vector whose handlers are routed thunks - and then runs `syscall` entries into a dispatcher that answers -ENOSYS (no ktask)
 * until tdsignal(SIGKILL) arrives under the proc lock, when the process exits with status 9.
 * Every call is appended to an event log; each rung's exact call sequence, ordering (release BEFORE exit1 for rung 4, AFTER the reap for rung 41), result word and ring lines are checked, and failure injection at every
 * step checks the result code and that the child STILL ends in exit1 with nothing leaked.  tests/ps5_epladder_host.py builds this against the real ps5_epladder.c and against mutants of it that must all fail.
 */
#define _GNU_SOURCE
#include <stdarg.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include "ps5_fw_golden.h"
#include "ps5_epladder.h"
#include "ps5_mm_adapt.h"
#include "mm_pte.h"
#include "ps5_ad_fpu.h"
#include "ps5_cfi.h"
#include "lkl_keep.h"
#include "lkl_host.h"

/* the real core/vec/vec_regs.c (lkl_vec_regs_to_tf builds the first frame) is linked into this test with its host hooks */
struct lkl_vec_stats vec_stats;
unsigned long long vec_test_kernel_base = 0xffff800000000000ull;
static void *vec_cur(void);
void *(*vec_test_curthread)(void) = vec_cur;
struct lkl_ktask *vec_ktask_of(void *td);
struct lkl_keep lkl_keep;
struct lkl_kimports lkl_core_imports;
struct lkl_kabi lkl_core_kabi;
struct lkl_host_operations lkl_core_host_ops;
void *ps5_host_curthread;
unsigned ps5_epladder_host_xsize;

static int checks, failures, violations;
#define CHECK(c) do { checks++; if (!(c)) { failures++; printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)
#define CHECK_EQ(a, b) do { unsigned long long _a = (unsigned long long)(a), _b = (unsigned long long)(b); checks++; if (_a != _b) { failures++; printf("FAIL %s:%d: %s == %s (%#llx vs %#llx)\n", __FILE__, __LINE__, #a, #b, _a, _b); } } while (0)
#define VIOLATE(msg) do { violations++; printf("VIOLATION %s:%d: %s\n", __FILE__, __LINE__, msg); } while (0)

/* pinned independent of the code under test */
_Static_assert(LKL_TARGET_PMAP_GRANULE == 16384, "PS5 pmap granule");
#include "../core/vec/lkl_vec.h"
_Static_assert(LKL_VEC_TASK_SIZE == 0x00007ffffffff000ull, "EL_TASK_SIZE of ps5_epladder.c mirrors LKL_VEC_TASK_SIZE");

/* the result codes and steps are the console contract (docs/ps5_p3/epladder.md): pinned as literals */
_Static_assert(PS5_EPLADDER_OK == 0 && PS5_EPLADDER_NOHOST == 1 && PS5_EPLADDER_THREAD == 2 && PS5_EPLADDER_FORK == 3 && PS5_EPLADDER_CHILD == 4 && PS5_EPLADDER_REAP == 5 &&
               PS5_EPLADDER_RUNG == 6 && PS5_EPLADDER_UNSUPPORTED == 7, "result codes");
_Static_assert(PS5_ELS_EXEC == 10 && PS5_ELS_EXEC_VM == 11 && PS5_ELS_EXEC_BOUNDS == 12 && PS5_ELS_MAP_INSERT == 20 && PS5_ELS_MAP_RANGE == 21 && PS5_ELS_PMAP_ALLOC == 30 &&
               PS5_ELS_PMAP_REF == 31 && PS5_ELS_PMAP_ENTER == 32 && PS5_ELS_PMAP_PTE == 33 && PS5_ELS_PMAP_ACCESS == 36 && PS5_ELS_PMAP_REMOVE == 38 && PS5_ELS_PMAP_RESIDENT == 39 &&
               PS5_ELS_REL_REMOVE == 41 && PS5_ELS_REL_RESIDENT == 42 && PS5_ELS_SIG_ACT == 50 && PS5_ELS_SIG_CAUGHT == 51 && PS5_ELS_FPU_SET == 70 && PS5_ELS_FPU_GET == 71 &&
               PS5_ELS_FPU_COMPARE == 72 && PS5_ELS_FPU_MXCSR == 73 && PS5_ELS_FPU_ZERO == 74 && PS5_ELS_FPU_SIZE == 75, "steps");
_Static_assert(PS5_ELS_USER_VEC == 80 && PS5_ELS_USER_MAP == 81 && PS5_ELS_USER_FRAME == 82 && PS5_ELS_USER_ENTRIES == 83 && PS5_ELS_USER_STATUS == 84 && PS5_EPLADDER_RUNG_USER == 6 &&
               PS5_EPLADDER_UVA == 0x7fffffff0000ull, "rung 6 steps");
_Static_assert(PS5_STAGE_LADDER == 6 && PS5_E_EPLADDER == 29 && PS5_STAGE_CONTROL == 5 && PS5_STAGE_PROC == 4, "stage numbers");

/* ------------------------------------------------------------------ the ring ------------------------------------------------------------------ */
static char ring[1 << 18];
static size_t ringlen;
int lkl_printf(const char *fmt, ...)
{
    va_list ap;
    int n;

    va_start(ap, fmt);
    n = vsnprintf(ring + ringlen, sizeof(ring) - ringlen, fmt, ap);
    va_end(ap);
    {   /* the core's lkl_printf formats into a 200-byte buffer (core/host/host_log.c): a longer line is cut.  A kernel pointer prints 4 characters longer than a host one. */
        int np = 0;
        const char *q;

        for (q = fmt; *q; q++)
            if (q[0] == '%' && q[1] == 'p')
                np++;
        if (n + 4 * np > 190) {
            violations++;
            printf("VIOLATION line too long for the ring (%d chars + %d pointers): %s", n, np, fmt);
        }
    }
    if (n > 0 && ringlen + (size_t)n < sizeof(ring))
        ringlen += (size_t)n;
    return n;
}

/* ------------------------------------------------------------------ events ------------------------------------------------------------------ */
enum {
    E_MTXLOCK = 1, E_MTXUNLOCK, E_FORK1, E_CRED, E_CFH, E_TLOCK, E_SCHED, E_TUNLOCK, E_WAIT6, E_EXIT1,
    E_EXEC, E_VMFREE, E_MAPLOCK, E_MAPINS, E_MAPUNLOCK, E_ACQREF, E_PBALLOC, E_PBFREE, E_MMENTER, E_PTESET, E_MMREMOVE,
    E_SIGACT, E_SIGREAD, E_FPUSET, E_FPUGET, E_THREAD, E_PLOCK, E_PUNLOCK, E_TDSIG
};
static int evc[4096], eva[4096], nev;
static void ev(int code, int arg)
{
    if (nev < 4096) {
        evc[nev] = code;
        eva[nev] = arg;
        nev++;
    }
}

/* ------------------------------------------------------------------ the mock kernel ------------------------------------------------------------------ */
#define G 16384ull
#define UVA 0x7fffffff0000ull
#define NVM 24
struct vmx {
    unsigned char raw[0x400] __attribute__((aligned(16)));   /* struct vmspace: map min/max +0x20/+0x28, pmap +0x2e8, refcnt +0x2e0 */
    int used, destroyed, maplocked;
    int nent;
    unsigned long long es[4], ee[4];
    int grp_mapped;                 /* one group at UVA */
    unsigned char grp_acc[4];
    unsigned long long base_res;
};
static struct vmx vmx[NVM];
static struct vmx vmspace0;
static unsigned char proc_raw[6][0x1000] __attribute__((aligned(16)));
static unsigned char td_raw[6][0x800] __attribute__((aligned(16)));
static unsigned char sigacts_raw[6][0x1000] __attribute__((aligned(16)));
static unsigned char lockobj[6][0x40] __attribute__((aligned(16)));
static unsigned char kstack[4][4 * 16384] __attribute__((aligned(16384)));
static unsigned char vec_native[0x120], vec_linux[0x120], vec_table[0x40];
static unsigned char pbdesc[0x80] __attribute__((aligned(16)));          /* the vm_page stand-in of the page-block group: phys_addr at +0x38 */
#define O_VM_PAGE_PHYS 0x38
static unsigned char cred_obj[0x100];
static unsigned char pasid_state[0x61000] __attribute__((aligned(16)));
static unsigned char dev_a[0x6100] __attribute__((aligned(16))), dev_b[0x6100] __attribute__((aligned(16)));
static unsigned char proc_pasid[0x1000] __attribute__((aligned(16)));
static unsigned char pbmem[64 * 1024] __attribute__((aligned(16384)));
static unsigned char *image;
#define IMAGE_BYTES 0x3500000ull
#define TEXT_BASE_OFFSET 0

#define KPROC (proc_raw[0])
#define KTD (td_raw[0])
#define P2 (proc_raw[1])
#define TD2 (td_raw[1])
#define W64(p, off) (*(unsigned long long *)((unsigned char *)(p) + (off)))
#define W32(p, off) (*(unsigned *)((unsigned char *)(p) + (off)))
#define W8(p, off) (*(unsigned char *)((unsigned char *)(p) + (off)))

/* Sony 10.60 offsets (the same values ps5_tables.c puts in the kabi) */
#define O_P_SYSENT 0xa00
#define O_P_VMSPACE 0x200
#define O_P_SIGACTS 0xa8
#define O_P_PID 0xbc
#define O_P_UCRED 0x40
#define O_P_FLAG 0xb0
#define O_P_THREADS 0x10
#define O_P_EMULDATA 0xbb8
#define O_P_STATE 0xb8
#define O_TD_PROC 0x8
#define O_TD_STATE 0x400
#define O_TD_PFLAGS 0xec
#define O_TD_TID 0x9c
#define O_TD_RETVAL 0x408
#define O_TD_LOCK 0
#define O_TD_PCB 0x3f8
#define O_TD_FRAME 0x460
#define O_TD_KSTACK 0x470
#define O_TD_KSTACK_PAGES 0x478
#define O_TD_UCRED 0x140
#define O_TD_EMULDATA 0x518
#define O_PCB_SAVE 0x148
#define O_VM_PMAP 0x2e8
#define O_PM_STATS 0x50
#define O_VM_REFCNT 0x2e0
#define TDP_EXECVMSPC 0x40000000u

static struct {
    int fork_rc, cred_rc, exec_rc, exec_same_vm, insert_rc, acq_null, pballoc_null, enter_rc, pteset_rc, pte_stuck_rx, remove_extra_res;
    int sig_rc, sig_rc_at, sig_miss_caught_at, sig_bad_oact_at;
    int fpuset_rc, fpuget_rc, fpu_no_mask, fpu_zero_set_rc, fpu_set_rc_at;
    int vec_unrouted;                         /* rung 6: 1 no vector, 2 dispatcher slot, 3..6 fetch/retval/sendsig/trap field wrong, 7 a thunk missing */
    int user_with_task, kill_ignored, user_noentries, exit_status, dmap_null, tdsignal_noop;
    int wait_rc, never_runs, exit1_noop, thread_fail, thread_never, no_host, no_kproc, caller_not_kproc;
    int kproc_flag;
    unsigned long long maxuser, native_maxuser;
    int no_linux_vec;
    unsigned xsize, xsave;
    unsigned long long xcr0;
    unsigned mxcsr_mask, cap;
} inj;

static struct {
    void (*child_fn)(void *);
    void *child_arg;
    int tlock_depth, ntlock;
    int mtx_depth;
    int exited, reaped, reparented, ran, pending;
    int pb_outstanding, pb_mapped;
    int nvm;
    int fpuset_calls, nsigact;
    int sig_calls[130];
    unsigned long long sig_handler[130];
    unsigned sig_flags[130];
    unsigned long long insert_start, insert_end;
    int insert_calls;
    unsigned long long exec_min, exec_max;
    int exec_calls;
    unsigned fpu_live_xbv;
    unsigned char live_legacy[512], live_ymm[256];
    int mm_enters, mm_removes;
    unsigned long long vmfree_arg[8];
    int nvmfree;
    unsigned long long pbalign;
    unsigned mx_in[8], extlen_in[8];
    unsigned long long xbv_in[8];
    /* rung 6 */
    int is6, user, killed, plock_depth, tdsig_calls, tdsig_sig;
    unsigned long long syscalls, no_task;
    int status;
    unsigned long long user_rax;
    unsigned user_pcb_flags;
} W;

static void *new_vm(void)
{
    int i;

    for (i = 0; i < NVM; i++) {
        if (!vmx[i].used) {
            memset(&vmx[i], 0, sizeof(vmx[i]));
            vmx[i].used = 1;
            W32(vmx[i].raw, O_VM_REFCNT) = 1;
            W64(vmx[i].raw, O_VM_PMAP + O_PM_STATS) = 1;           /* the empty pmap's top-level page */
            vmx[i].base_res = 1;
            W.nvm++;
            return vmx[i].raw;
        }
    }
    VIOLATE("vmspace pool exhausted");
    return NULL;
}

static struct vmx *vm_of(void *vm)
{
    int i;

    if (vm == vmspace0.raw)
        return &vmspace0;
    for (i = 0; i < NVM; i++)
        if (vmx[i].raw == vm)
            return &vmx[i];
    return NULL;
}

static struct vmx *vm_of_pmap(void *pmap)
{
    return vm_of((unsigned char *)pmap - O_VM_PMAP);
}

static unsigned long long *resp(struct vmx *v)
{
    return (unsigned long long *)(v->raw + O_VM_PMAP + O_PM_STATS);
}

static void recount(struct vmx *v)
{
    *resp(v) = v->base_res + (v->grp_mapped ? 4 : 0);        /* the group and the three page-table pages behind it */
}

static void destroy_vm(struct vmx *v)
{
    int i;

    for (i = 0; i < v->nent; i++)
        if ((v->es[i] & (G - 1)) || (v->ee[i] & (G - 1)))
            VIOLATE("vmspace destroyed with a placeholder entry that is not 16 KiB aligned (audit F2)");
    if (v->grp_mapped)
        VIOLATE("vmspace destroyed with a user group still mapped in its pmap");
    if (v->maplocked)
        VIOLATE("vmspace destroyed with its map locked");
    v->destroyed = 1;
    v->used = 0;
    W.nvm--;
}

static void deref_vm(struct vmx *v)
{
    unsigned rc = W32(v->raw, O_VM_REFCNT);

    if (rc == 0) {
        VIOLATE("vmspace reference count underflow");
        return;
    }
    W32(v->raw, O_VM_REFCNT) = rc - 1;
    if (rc == 1)
        destroy_vm(v);
}

static unsigned long long route_thunk(unsigned id)
{
    if (inj.vec_unrouted == 7 && id == PS5_ROUTE_RETVAL)
        return 0;                                             /* the route is not installed */
    return 0x2b5000ull + 0x40ull * id;
}
unsigned long long ps5_cfi_thunk(unsigned id) { return route_thunk(id); }
static void *vec_cur(void) { return ps5_host_curthread; }
struct lkl_ktask *vec_ktask_of(void *td) { (void)td; return NULL; }
void lkl_vec_stats_get(struct lkl_vec_stats *out)
{
    memset(out, 0, sizeof(*out));
    out->syscalls = W.syscalls;
    out->no_task = W.no_task;
}
static void *m_dmap(ps5_u64 pa) { return inj.dmap_null ? NULL : (void *)(unsigned long)pa; }
static const struct ps5_mm_raw raw_mm = { .dmap = m_dmap };
const struct ps5_mm_raw *ps5_mm_raw_get(void) { return &raw_mm; }

static void world_reset(void)
{
    memset(&W, 0, sizeof(W));
    memset(vmx, 0, sizeof(vmx));
    memset(&vmspace0, 0, sizeof(vmspace0));
    W32(vmspace0.raw, O_VM_REFCNT) = 1000;
    vmspace0.used = 1;
    memset(proc_raw, 0, sizeof(proc_raw));
    memset(td_raw, 0, sizeof(td_raw));
    memset(sigacts_raw, 0, sizeof(sigacts_raw));
    memset(lockobj, 0, sizeof(lockobj));
    memset(kstack, 0, sizeof(kstack));
    memset(vec_native, 0, sizeof(vec_native));
    memset(vec_linux, 0, sizeof(vec_linux));
    memset(vec_table, 0, sizeof(vec_table));
    memset(pbdesc, 0, sizeof(pbdesc));
    memset(pasid_state, 0, sizeof(pasid_state));
    memset(dev_a, 0, sizeof(dev_a));
    memset(dev_b, 0, sizeof(dev_b));
    memset(proc_pasid, 0, sizeof(proc_pasid));
    nev = 0;
    ringlen = 0;
    ring[0] = 0;
    /* kproc and its thread */
    W32(KPROC, O_P_PID) = 90;
    W32(KPROC, O_P_FLAG) = 0x204;
    W64(KPROC, O_P_SYSENT) = (unsigned long long)(unsigned long)vec_native;
    W64(KPROC, O_P_SIGACTS) = (unsigned long long)(unsigned long)sigacts_raw[0];
    W64(KPROC, O_P_UCRED) = (unsigned long long)(unsigned long)cred_obj;
    W8(KPROC, 0x589) = 0x5a;                                  /* kproc gate byte: recognisable in the ring */
    W64(KPROC, O_P_VMSPACE) = (unsigned long long)(unsigned long)vmspace0.raw;
    W32(sigacts_raw[0], 0xca0) = 1u | 4u;                     /* ps_flag: PS_NOCLDWAIT | PS_CLDSIGIGN (the kproc as kproc_create leaves it) */
    if (inj.kproc_flag)
        W32(sigacts_raw[0], 0xca0) = (unsigned)inj.kproc_flag;
    W64(KTD, O_TD_PROC) = (unsigned long long)(unsigned long)KPROC;
    W64(KTD, O_TD_UCRED) = (unsigned long long)(unsigned long)cred_obj;
    W64(vec_native, 0x68) = 0;
    W64(vec_native, 0x70) = inj.native_maxuser;
    W64(vec_linux, 0x68) = 0;
    W64(vec_linux, 0x70) = inj.maxuser ? inj.maxuser : 0x800000000000ull;
    /* the Linux vector as ps5_linux_vec_route leaves it: sv_table, and the dispatcher slot / fetch / retval / sendsig / trap fields = the thunks of their routes */
    W64(vec_linux, 8) = (unsigned long long)(unsigned long)vec_table;
    W64(vec_table, 8) = route_thunk(PS5_ROUTE_DISPATCH);
    W64(vec_linux, 176) = route_thunk(PS5_ROUTE_FETCH);
    W64(vec_linux, 168) = route_thunk(PS5_ROUTE_RETVAL);
    W64(vec_linux, 48) = route_thunk(PS5_ROUTE_SENDSIG);
    W64(vec_linux, 240) = route_thunk(PS5_ROUTE_TRAP);
    if (inj.vec_unrouted == 2) W64(vec_table, 8) = 0x1234;
    if (inj.vec_unrouted == 3) W64(vec_linux, 176) = (unsigned long long)(unsigned long)vec_native;
    if (inj.vec_unrouted == 4) W64(vec_linux, 168) = 0x5555;
    if (inj.vec_unrouted == 5) W64(vec_linux, 48) = 0x5555;
    if (inj.vec_unrouted == 6) W64(vec_linux, 240) = 0x5555;
    W.syscalls = 1000;                                        /* the dispatcher counters before the child: the ladder must report the DELTA */
    W.no_task = 500;
    memset((void *)&lkl_keep, 0, sizeof(lkl_keep));
    lkl_keep.host_up = inj.no_host ? 0 : 1;
    lkl_keep.linux64_vec = inj.no_linux_vec ? 0 : (unsigned long long)(unsigned long)vec_linux;
    ps5_host_curthread = KTD;
    ps5_epladder_host_xsize = inj.xsize ? inj.xsize : 832;
    /* kernel globals for the rung-1 reads: PASID process, PASID state with a bitmap and two devices, max_threads_per_proc */
    W32(proc_pasid, O_P_PID) = 4321;
    W64(image, 0x3424620) = (unsigned long long)(unsigned long)proc_pasid;
    W64(image, 0x33ed8f0) = (unsigned long long)(unsigned long)pasid_state;
    W64(pasid_state, 0x60948) = 0x1f;
    W64(pasid_state, 0x60950) = 0x3;
    W64(pasid_state, 0xb8) = (unsigned long long)(unsigned long)dev_a;
    W64(dev_a, 0) = (unsigned long long)(unsigned long)dev_b;
    W32(dev_a, 0x6084) = 1;
    W32(dev_b, 0x6084) = 0;
    W32(image, 0x1a9e1b8) = 512;
}

/* ---- imports ---- */
static void m_mtx_lock(void *w, int opts, const char *f, int l)
{
    (void)opts; (void)f; (void)l;
    if ((unsigned char *)w == P2 + 0x130 + 0x18) {             /* the child's proc lock: proc+p_mtx+mtx_lock */
        ev(E_PLOCK, 0);
        if (W.plock_depth++)
            VIOLATE("proc lock taken recursively");
        return;
    }
    ev(E_MTXLOCK, 0);
    if ((unsigned char *)w != sigacts_raw[0] + 0xcc0)
        VIOLATE("kproc sigacts lock word is not sigacts+0xca8+0x18");
    W.mtx_depth++;
}
static void m_mtx_unlock(void *w, int opts, const char *f, int l)
{
    (void)opts; (void)f; (void)l;
    if ((unsigned char *)w == P2 + 0x130 + 0x18) {
        ev(E_PUNLOCK, 0);
        if (--W.plock_depth < 0)
            VIOLATE("proc unlock without lock");
        return;
    }
    ev(E_MTXUNLOCK, 0);
    if (--W.mtx_depth < 0)
        VIOLATE("sigacts unlock without lock");
}

static int m_fork1(void *td, void *req)
{
    unsigned char *r = req;
    void **procp = *(void **)(r + 16);
    void *vm;

    ev(E_FORK1, 0);
    if (td != KTD || W64(td, O_TD_PROC) != (unsigned long long)(unsigned long)KPROC)
        VIOLATE("fork1 not called from a kproc thread");
    if (*(unsigned *)r != ((1u << 4) | (1u << 12) | (1u << 17)))
        VIOLATE("fork1 flags are not RFPROC|RFCFDG|RFSTOPPED");
    if (inj.fork_rc)
        return inj.fork_rc;
    W32(P2, O_P_PID) = 111;
    W64(P2, O_P_SYSENT) = W64(KPROC, O_P_SYSENT);
    W64(P2, O_P_THREADS) = (unsigned long long)(unsigned long)TD2;
    W64(P2, O_P_SIGACTS) = (unsigned long long)(unsigned long)sigacts_raw[1];
    memcpy(sigacts_raw[1], sigacts_raw[0], 0x1000);
    W8(P2, 0x589) = 0;
    W32(P2, O_P_FLAG) = 0x1;
    vm = new_vm();
    W64(P2, O_P_VMSPACE) = (unsigned long long)(unsigned long)vm;
    W64(TD2, O_TD_PROC) = (unsigned long long)(unsigned long)P2;
    W32(TD2, O_TD_TID) = 100112;
    W32(TD2, O_TD_STATE) = 0;
    W64(TD2, O_TD_LOCK) = (unsigned long long)(unsigned long)lockobj[1];
    W64(TD2, O_TD_KSTACK) = (unsigned long long)(unsigned long)kstack[0];
    W32(TD2, O_TD_KSTACK_PAGES) = 4;
    W64(TD2, O_TD_PCB) = (unsigned long long)(unsigned long)(kstack[0] + 4 * 16384 - 0x800);
    W64(TD2, O_TD_FRAME) = W64(TD2, O_TD_PCB) - 0x110;
    memset((void *)(unsigned long)W64(TD2, O_TD_FRAME), 0xa5, 0x110);          /* cpu_fork copied the creator's frame: junk that the rung-6 frame must not keep */
    W64((unsigned char *)(unsigned long)W64(TD2, O_TD_PCB), O_PCB_SAVE) = W64(TD2, O_TD_PCB) + 0x1c0;
    *procp = P2;
    return 0;
}
static int m_cred(void *p, void *td, void *cred)
{
    ev(E_CRED, 0);
    if (p != P2 || td != TD2 || cred != cred_obj)
        VIOLATE("endpoint_cred_set arguments");
    return inj.cred_rc;
}
static void m_cfh(void *td, void (*fn)(void *), void *arg)
{
    ev(E_CFH, 0);
    if (td != TD2)
        VIOLATE("cpu_fork_kthread_handler for another thread");
    W.child_fn = fn;
    W.child_arg = arg;
}
static void model_enter_user(void);
static void m_tlock(void *td, int opts, const char *f, int l)
{
    (void)opts; (void)f; (void)l;
    ev(E_TLOCK, 0);
    if (td != TD2)
        VIOLATE("thread_lock of another thread");
    W.tlock_depth++;
    W.ntlock++;
}
static void m_tunlock(void *lockword, int opts, const char *f, int l)
{
    (void)opts; (void)f; (void)l;
    ev(E_TUNLOCK, 0);
    if ((unsigned char *)lockword != lockobj[1] + 0x18)
        VIOLATE("thread unlock on the wrong lock word (td_lock + mtx_lock)");
    W.tlock_depth--;
    if (W.pending && W.tlock_depth == 0) {
        void *saved = ps5_host_curthread;

        W.pending = 0;
        W.ran = 1;
        ps5_host_curthread = TD2;                               /* the child runs here, to completion, as the thread itself */
        W.child_fn(W.child_arg);
        ps5_host_curthread = saved;
        if (W.is6 && !W.exited)
            model_enter_user();                                 /* the start function RETURNED: the thread is in user mode */
    }
}
static void m_sched_add(void *td, int flags)
{
    ev(E_SCHED, 0);
    if (td != TD2 || W.tlock_depth != 1)
        VIOLATE("sched_add without the thread lock held");
    if (W32(td, O_TD_STATE) != 2)
        VIOLATE("sched_add on a thread that is not CAN_RUN");
    if (flags != 0)
        VIOLATE("sched_add flags");
    if (inj.never_runs)
        return;
    W.pending = 1;                                              /* the thread runs once the caller drops its thread lock */
}

static void vmspace_exit(void *proc)
{
    struct vmx *v = vm_of((void *)(unsigned long)W64(proc, O_P_VMSPACE));

    if (v == NULL || v == &vmspace0)
        return;
    W64(proc, O_P_VMSPACE) = (unsigned long long)(unsigned long)vmspace0.raw;
    deref_vm(v);                                                /* refcount >= 2: only the process's reference goes; 1: destroy */
}

static void m_tdsignal(void *td, int sig)
{
    ev(E_TDSIG, 0);
    W.tdsig_calls++;
    W.tdsig_sig = sig;
    if (td != TD2)
        VIOLATE("tdsignal for a thread that is not the child's");
    if (W.plock_depth != 1)
        VIOLATE("tdsignal without the proc lock (the adapter refuses; the kernel's producer has no lock of its own)");
    if (sig != 9)
        VIOLATE("the ladder must kill with SIGKILL");
    if (!inj.kill_ignored && sig == 9)
        W.killed = 1;
}

/* ---- the user-mode model (rung 6): what the kernel's return path and a `syscall` loop do with the state the child left ---- */
static const unsigned char prog_literal[9] = { 0xb8, 0x2a, 0, 0, 0, 0x0f, 0x05, 0xeb, 0xf7 };
static void model_enter_user(void)
{
    unsigned char *frame = (unsigned char *)(unsigned long)W64(TD2, O_TD_FRAME), *pcb = (unsigned char *)(unsigned long)W64(TD2, O_TD_PCB);
    struct vmx *v = vm_of((void *)(unsigned long)W64(P2, O_P_VMSPACE));
    int i;

    /* Sony's common return 0x2524d0-0x2526ed with literal offsets: iretq loads cs/ss/rip/rflags/rsp from the frame; PCB_FULL_IRET selects the fs/gs/es/ds + base reload (tf_flags & 1) */
    if (W64(frame, 0xf0) != 0x43) VIOLATE("first frame: cs is not the 64-bit user code selector 0x43");
    if (W64(frame, 0x108) != 0x3b) VIOLATE("first frame: ss is not the user data selector 0x3b");
    if (W64(frame, 0xe8) != UVA) VIOLATE("first frame: rip is not the program");
    if (W64(frame, 0x100) < UVA || W64(frame, 0x100) >= UVA + G) VIOLATE("first frame: rsp is outside the program group");
    if ((W64(frame, 0xf8) & ~0x40dd5ull) != 0x202) VIOLATE("first frame: rflags carries IOPL/NT/RF/VM bits or lost IF");
    if (!(W32(frame, 0x88) & 1)) VIOLATE("first frame: TF_HASSEGS clear (the return path would load 0x3b/0x13/0x1b defaults, not a fault, but the frame is not what proc_frame_init builds)");
    if (!(W32(pcb, 0x100) & 1)) VIOLATE("first frame: PCB_FULL_IRET clear: the return would skip the segment/base reload");
    if (*(unsigned short *)(frame + 0x7c) != 0x13 || *(unsigned short *)(frame + 0x7e) != 0x1b || *(unsigned short *)(frame + 0x8c) != 0x3b || *(unsigned short *)(frame + 0x8e) != 0x3b)
        VIOLATE("first frame: fs/gs/es/ds are not 0x13/0x1b/0x3b/0x3b");
    if (W32(frame, 0x88) & 8) VIOLATE("first frame: tf_flags would restore the MSR block");
    for (i = 0; i < 0x110; i++) {                                           /* nothing outside the fields the core writes */
        const int written = (i >= 0 && i < 0x78) || (i >= 0x7c && i < 0x80) || (i >= 0x88 && i < 0x90) || (i >= 0xe8 && i < 0x110);

        if (!written && frame[i] != 0) {
            VIOLATE("first frame: a field outside the core's set is not zero");
            break;
        }
    }
    if (W64(P2, O_P_SYSENT) != (unsigned long long)(unsigned long)vec_linux) VIOLATE("user mode entered with the native p_sysent: the first syscall would run Sony's table");
    if (v == NULL || !v->grp_mapped) VIOLATE("user mode entered without the program mapped");
    else for (i = 0; i < 4; i++)
        if (v->grp_acc[i] != 5) { VIOLATE("the program group is not RX in every 4 KiB slot"); break; }
    if (memcmp(pbmem, prog_literal, sizeof(prog_literal)) != 0) VIOLATE("the program bytes are not `mov eax, 0x2a; syscall; jmp .-9`");
    W.user = 1;
}
static void user_step(void)
{
    int i;

    if (!W.user)
        return;
    if (W.killed) {                                                         /* the AST runs at the next kernel entry: sigexit -> exit1 */
        vmspace_exit(P2);
        W32(P2, O_P_STATE) = 2;
        W.exited = 1;
        W.user = 0;
        W.status = inj.exit_status ? inj.exit_status : 9;
        return;
    }
    for (i = 0; i < 4; i++) {                                               /* syscall -> amd64_syscall -> p_sysent's fetch + dispatcher -> lkl_dispatch: no ktask -> -ENOSYS, FULL_IRET */
        if (W64(P2, O_P_SYSENT) != (unsigned long long)(unsigned long)vec_linux)
            VIOLATE("a user syscall entered the kernel with a non-Linux p_sysent");
        if (!inj.user_noentries) {
            W.syscalls++;
            if (!inj.user_with_task)
                W.no_task++;                                    /* user_with_task: a Linux task answered (not the ENOSYS path this rung is about) */
        }
        W.user_rax = (unsigned long long)-38;
    }
}

static void m_exit1(void *td, int rv, int sig)
{
    void *proc = (void *)(unsigned long)W64(td, O_TD_PROC);
    unsigned fl;

    (void)rv; (void)sig;
    ev(E_EXIT1, 0);
    if (inj.exit1_noop)
        return;
    if (td != ps5_host_curthread)
        VIOLATE("exit1 of a thread that is not the current one");
    if (W32(td, O_TD_PFLAGS) & TDP_EXECVMSPC)
        VIOLATE("exit1 with TDP_EXECVMSPC still set");
    if (W.tlock_depth != 0)
        VIOLATE("exit1 with the thread lock held");
    vmspace_exit(proc);
    fl = W32((void *)(unsigned long)W64(KPROC, O_P_SIGACTS), 0xca0);
    if (fl & 5u)
        W.reparented = 1;                                       /* 10.60 exit1: the child goes to the reaper and is never reported to us */
    W32(proc, O_P_STATE) = 2;
    W.exited = 1;
}
static int m_wait6(void *td, int idtype, long long id, int *status, int options, void *wr, void *si)
{
    (void)wr; (void)si;
    ev(E_WAIT6, 0);
    if (inj.wait_rc)
        return inj.wait_rc;
    if (idtype != 0 || id != 111 || options != (16 | 1))
        VIOLATE("kern_wait6 arguments are not (P_PID, 111, WEXITED|WNOHANG)");
    W64(td, O_TD_RETVAL) = 0;
    if (W.reparented)
        return 10;                                              /* ECHILD */
    if (W.exited && !W.reaped) {
        W.reaped = 1;
        W64(td, O_TD_RETVAL) = 111;
        *status = W.status;
    }
    return 0;
}

static int m_exec(void *proc, unsigned long long minuser, unsigned long long maxuser)
{
    void *old = (void *)(unsigned long)W64(proc, O_P_VMSPACE), *nvm;

    ev(E_EXEC, 0);
    W.exec_calls++;
    W.exec_min = minuser;
    W.exec_max = maxuser;
    if (proc != (void *)(unsigned long)W64(ps5_host_curthread, O_TD_PROC))
        VIOLATE("vmspace_exec for a process that is not the caller's");
    if (W32(ps5_host_curthread, O_TD_PFLAGS) & TDP_EXECVMSPC)
        VIOLATE("vmspace_exec recursed (TDP_EXECVMSPC still set)");
    if (inj.exec_rc)
        return inj.exec_rc;
    if (inj.exec_same_vm)
        return 0;
    nvm = new_vm();
    {
        struct vmx *v = vm_of(nvm);

        W64(nvm, 0x20) = minuser;
        W64(nvm, 0x28) = maxuser;
        (void)v;
    }
    (void)old;
    W64(proc, O_P_VMSPACE) = (unsigned long long)(unsigned long)nvm;
    W32(ps5_host_curthread, O_TD_PFLAGS) |= TDP_EXECVMSPC;
    return 0;
}
static void m_vmfree(void *vm)
{
    struct vmx *v = vm_of(vm);

    ev(E_VMFREE, v ? (int)(v - vmx) : -1);
    if (W.nvmfree < 8)
        W.vmfree_arg[W.nvmfree++] = (unsigned long long)(unsigned long)vm;
    if (v == NULL || v == &vmspace0 || !v->used) {
        VIOLATE("vmspace_free of an unknown or dead vmspace");
        return;
    }
    deref_vm(v);
}
static void m_maplock(void *map, const char *f, int l)
{
    struct vmx *v = vm_of(map);

    (void)f; (void)l;
    ev(E_MAPLOCK, 0);
    if (v == NULL || v->maplocked)
        VIOLATE("vm_map_lock_ on an unknown map or twice");
    else
        v->maplocked = 1;
}
static void m_mapunlock(void *map, const char *f, int l)
{
    struct vmx *v = vm_of(map);

    (void)f; (void)l;
    ev(E_MAPUNLOCK, 0);
    if (v == NULL || !v->maplocked)
        VIOLATE("vm_map_unlock_ without the lock");
    else
        v->maplocked = 0;
}
static int m_insert(void *map, void *obj, unsigned long long off, unsigned long long start, unsigned long long end, unsigned char prot, unsigned char max, int cow)
{
    struct vmx *v = vm_of(map);

    ev(E_MAPINS, 0);
    W.insert_calls++;
    W.insert_start = start;
    W.insert_end = end;
    if (v == NULL || !v->maplocked) {
        VIOLATE("vm_map_insert without the map lock");
        return 1;
    }
    if (obj != NULL || off != 0 || prot != 0 || max != 0 || cow != 0)
        VIOLATE("vm_map_insert is not an object-less NONE/NONE entry without MAP_NOFAULT");
    if (inj.insert_rc)
        return inj.insert_rc;
    if (start >= end || start < W64(v->raw, 0x20) || end > W64(v->raw, 0x28))
        return 1;                                                 /* KERN_INVALID_ADDRESS */
    if (v->nent >= 4)
        return 3;
    v->es[v->nent] = start;
    v->ee[v->nent] = end;
    v->nent++;
    return 0;
}
static void *m_acqref(void *proc)
{
    struct vmx *v = vm_of((void *)(unsigned long)W64(proc, O_P_VMSPACE));

    ev(E_ACQREF, 0);
    if (inj.acq_null || v == NULL)
        return NULL;
    W32(v->raw, O_VM_REFCNT) += 1;
    return v->raw;
}
static void *m_pballoc(unsigned long npages, unsigned long align)
{
    ev(E_PBALLOC, 0);
    if (npages != 4 || align != G)
        VIOLATE("page_block_alloc is not (4 pages, 16 KiB)");
    if (inj.pballoc_null)
        return NULL;
    W.pb_outstanding++;
    memset(pbmem, 0, sizeof(pbmem));
    *(unsigned long long *)(pbdesc + O_VM_PAGE_PHYS) = (unsigned long long)(unsigned long)pbmem;
    return pbdesc;
}
static void m_pbfree(void *d, unsigned long n)
{
    ev(E_PBFREE, 0);
    if (d != pbdesc || n != 4)
        VIOLATE("page_block_free of something that was not allocated");
    if (W.pb_mapped)
        VIOLATE("page_block_free of a group a pmap still maps");
    W.pb_outstanding--;
}
int ps5_mm_enter(void *pmap, ps5_u64 va, void *desc, ps5_u32 prot, ps5_u32 flags)
{
    struct vmx *v = vm_of_pmap(pmap);

    (void)flags;
    ev(E_MMENTER, 0);
    W.mm_enters++;
    if (v == NULL || (va & (G - 1)) || desc != pbdesc || (prot & ~7u) || !(prot & 1))
        VIOLATE("ps5_mm_enter contract (pmap, 16 KiB aligned va, the allocated group, R|W|X mask with R)");
    if (inj.enter_rc)
        return inj.enter_rc;
    if (v->grp_mapped)
        VIOLATE("ps5_mm_enter over a mapped group");
    v->grp_mapped = 1;
    W.pb_mapped = 1;
    memset(v->grp_acc, prot, 4);
    recount(v);
    return 0;
}
int ps5_mm_remove(void *pmap, ps5_u64 sva, ps5_u64 eva)
{
    struct vmx *v = vm_of_pmap(pmap);

    ev(E_MMREMOVE, 0);
    W.mm_removes++;
    if (v == NULL)
        VIOLATE("ps5_mm_remove on an unknown pmap");
    if ((sva & (G - 1)) || (eva & (G - 1)) || eva <= sva)
        return 22;
    if (v && v->grp_mapped && UVA >= sva && UVA + G <= eva) {
        v->grp_mapped = 0;
        W.pb_mapped = 0;
    }
    if (v) {
        recount(v);
        if (inj.remove_extra_res)
            *resp(v) += (unsigned)inj.remove_extra_res;
    }
    return 0;
}
unsigned ps5_pte_access(ps5_u64 pte)
{
    return (pte & 1) ? (unsigned)((pte >> 56) & 7) : 0;
}
int ps5_pte_read(void *pmap, ps5_u64 va, ps5_u64 pte[4], unsigned *acc)
{
    struct vmx *v = vm_of_pmap(pmap);
    unsigned i;

    if (v == NULL || va != UVA || !v->grp_mapped)
        return -2;
    *acc = 0;
    for (i = 0; i < 4; i++) {
        pte[i] = 0x2000000000000001ull | ((ps5_u64)v->grp_acc[i] << 56);        /* V always set (hole encoding); the access sits in bits 56..58 of this mock's PTE */
        if (v->grp_acc[i])
            *acc |= 1u << i;
    }
    return 0;
}
int ps5_pte_set(void *pmap, ps5_u64 va, unsigned slot_mask, const unsigned char want[4], unsigned *acc)
{
    struct vmx *v = vm_of_pmap(pmap);
    unsigned i, changed = 0;

    ev(E_PTESET, 0);
    if (inj.pteset_rc)
        return inj.pteset_rc;
    if (v == NULL || va != UVA || !v->grp_mapped)
        return -2;
    for (i = 0; i < 4; i++) {
        unsigned w = want[i];

        if (!(slot_mask & (1u << i)))
            continue;
        if (inj.pte_stuck_rx && w == 5)
            w = v->grp_acc[i];
        if (v->grp_acc[i] != w) {
            v->grp_acc[i] = (unsigned char)w;
            changed++;
        }
    }
    *acc = 0;
    for (i = 0; i < 4; i++)
        if (v->grp_acc[i])
            *acc |= 1u << i;
    return (int)changed;
}

/* signals: sigacts of the calling process, caught set at +0xc60 */
static int m_sigaction(void *td, int sig, const void *act, void *oact, int flags)
{
    void *proc = (void *)(unsigned long)W64(td, O_TD_PROC);
    unsigned char *sa = (unsigned char *)(unsigned long)W64(proc, O_P_SIGACTS);
    const unsigned long long *a = act;
    unsigned long long *o = oact;

    ev(oact != NULL && act == NULL ? E_SIGREAD : E_SIGACT, sig);
    W.nsigact++;
    if (td != ps5_host_curthread || flags != 0)
        VIOLATE("kern_sigaction: not the current thread / flags");
    if (sig < 1 || sig > 128)
        return 22;
    if (inj.sig_rc && (inj.sig_rc_at == 0 || inj.sig_rc_at == sig))
        return inj.sig_rc;
    if (act != NULL && (sig == 9 || sig == 17))
        return 22;
    if (oact != NULL) {
        memset(o, 0, 32);
        o[0] = W.sig_handler[sig];
        *(unsigned *)((unsigned char *)o + 8) = W.sig_flags[sig];
        if (inj.sig_bad_oact_at == sig)
            o[0] ^= 0x10;
    }
    if (act != NULL) {
        unsigned long long bit = 1ull << ((sig - 1) & 63);
        unsigned off = 0xc60 + ((sig - 1) / 64) * 8;

        W.sig_calls[sig]++;
        W.sig_handler[sig] = a[0];
        W.sig_flags[sig] = *(const unsigned *)((const unsigned char *)a + 8);
        if (a[0] >= 2 && inj.sig_miss_caught_at != sig)
            W64(sa, off) |= bit;
        else
            W64(sa, off) &= ~bit;
    }
    return 0;
}

/* FPU: the adapter + Sony setter/getter as one model (docs/ps5_ad/fpu.md): MXCSR masked, header gap fill on get */
void ps5_ad_fpu_info(struct ps5_ad_fpu_info *out)
{
    out->xsave = inj.xsave ? 0 : 1;
    out->mxcsr_mask = inj.mxcsr_mask ? inj.mxcsr_mask : 0xffbf;
    out->save_capacity = inj.cap ? inj.cap : 0x400;
    out->xcr0 = inj.xcr0 ? inj.xcr0 : 7;
}
static unsigned char *save_area(void *td)
{
    unsigned char *pcb = (unsigned char *)(unsigned long)W64(td, O_TD_PCB);

    return (unsigned char *)(unsigned long)W64(pcb, O_PCB_SAVE);
}
static int m_fpuset(void *td, void *addr, char *ext, unsigned long extlen)
{
    struct ps5_ad_fpu_info fi;
    unsigned char *s = save_area(td), img[512];
    unsigned mx;

    ev(E_FPUSET, 0);
    ps5_ad_fpu_info(&fi);
    if (W.fpuset_calls < 8) {                                   /* what the ladder handed to the adapter: MXCSR of the legacy image, the extension header's xstate_bv and length */
        W.mx_in[W.fpuset_calls] = *(unsigned *)((unsigned char *)addr + 24);
        W.extlen_in[W.fpuset_calls] = ext ? (unsigned)extlen : 0xffffffffu;
        W.xbv_in[W.fpuset_calls] = ext ? *(unsigned long long *)ext : ~0ull;
    }
    W.fpuset_calls++;
    if (td != ps5_host_curthread)
        VIOLATE("fpusetregs on another thread");
    if (inj.fpuset_rc && (inj.fpu_set_rc_at == 0 || inj.fpu_set_rc_at == W.fpuset_calls))
        return inj.fpuset_rc;
    memcpy(img, addr, 512);
    mx = *(unsigned *)(img + 24);
    if (!inj.fpu_no_mask)
        mx &= fi.mxcsr_mask;
    *(unsigned *)(img + 24) = mx;
    if (ext != NULL) {
        unsigned long long xbv = *(unsigned long long *)ext;

        if (!fi.xsave)
            return 45;
        if (extlen < 64 || extlen > fi.save_capacity - 512 || (xbv & ~fi.xcr0))
            return 22;
        memcpy(s, img, 512);
        *(unsigned long long *)(s + 512) = xbv;
        memset(s + 576, 0, 256);
        if (extlen > 64)
            memcpy(s + 576, ext + 64, extlen - 64 > 256 ? 256 : extlen - 64);
        if (!(xbv & 1)) { memset(s, 0, 24); s[0] = 0x7f; s[1] = 0x03; }              /* INIT state of the components XSTATE_BV leaves out (XRSTOR) */
        if (!(xbv & 2)) memset(s + 160, 0, 256);
        if (!(xbv & 4)) memset(s + 576, 0, 256);
    } else {
        if (extlen != 0)
            VIOLATE("fpusetregs with a NULL extension and a length");
        memcpy(s, img, 512);
    }
    return 0;
}
static int m_fpuget(void *td)
{
    struct ps5_ad_fpu_info fi;

    ev(E_FPUGET, 0);
    ps5_ad_fpu_info(&fi);
    if (inj.fpuget_rc)
        return inj.fpuget_rc;
    if (fi.xsave)
        *(unsigned long long *)(save_area(td) + 512) = fi.xcr0 & 7;
    return 0x20001;
}

/* host layer */
void *lkl_host_kproc(void)
{
    return inj.no_kproc ? NULL : KPROC;
}
int lkl_host_wait_ms(lkl_u32 *word, lkl_u32 val, lkl_u32 timeout_ms)
{
    (void)word; (void)val; (void)timeout_ms;
    user_step();                                                /* time passes: a child in user mode runs / takes its pending kill */
    return 0;                                                   /* the waits are bounded loops: the mock never sleeps */
}
void lkl_host_wake(const void *word)
{
    (void)word;
}
static lkl_thread_t m_thread_create(void (*f)(void *), void *arg)
{
    ev(E_THREAD, 0);
    if (inj.thread_fail)
        return 0;
    if (inj.thread_never)
        return 1;
    if (inj.caller_not_kproc)
        ps5_host_curthread = td_raw[3];                         /* a thread of some other process */
    f(arg);
    return 1;
}
static int m_thread_join(lkl_thread_t t)
{
    (void)t;
    return 0;
}

/* ------------------------------------------------------------------ the harness ------------------------------------------------------------------ */
static void bind_imports(void)
{
    memset(&lkl_core_imports, 0, sizeof(lkl_core_imports));
    lki->mtx_lock_flags_ = m_mtx_lock;
    lki->mtx_unlock_flags_ = m_mtx_unlock;
    lki->fork1 = m_fork1;
    lki->endpoint_cred_set = m_cred;
    lki->cpu_fork_kthread_handler = m_cfh;
    lki->thread_lock_flags_ = m_tlock;
    lki->mtx_unlock_spin_flags_ = m_tunlock;
    lki->sched_add = m_sched_add;
    lki->exit1 = m_exit1;
    lki->tdsignal = m_tdsignal;
    lki->kern_wait6 = m_wait6;
    lki->vmspace_exec = m_exec;
    lki->vmspace_free = m_vmfree;
    lki->vm_map_lock_ = m_maplock;
    lki->vm_map_unlock_ = m_mapunlock;
    lki->vm_map_insert = m_insert;
    lki->vmspace_acquire_ref = m_acqref;
    lki->page_block_alloc = m_pballoc;
    lki->page_block_free = m_pbfree;
    lki->kern_sigaction = m_sigaction;
    lki->fpusetregs = m_fpuset;
    lki->fpugetregs = m_fpuget;
    memset(&lkl_core_kabi, 0, sizeof(lkl_core_kabi));
    kab->proc_p_sysent = O_P_SYSENT; kab->proc_p_vmspace = O_P_VMSPACE; kab->proc_p_sigacts = O_P_SIGACTS; kab->proc_p_pid = O_P_PID; kab->proc_p_ucred = O_P_UCRED;
    kab->proc_p_flag = O_P_FLAG; kab->proc_p_threads = O_P_THREADS; kab->proc_p_emuldata = O_P_EMULDATA;
    kab->thread_td_proc = O_TD_PROC; kab->thread_td_state = O_TD_STATE; kab->thread_td_pflags = O_TD_PFLAGS; kab->thread_td_tid = O_TD_TID; kab->thread_td_retval = O_TD_RETVAL;
    kab->thread_td_lock = O_TD_LOCK; kab->thread_td_pcb = O_TD_PCB; kab->thread_td_frame = O_TD_FRAME; kab->thread_td_kstack = O_TD_KSTACK; kab->thread_td_kstack_pages = O_TD_KSTACK_PAGES;
    kab->thread_td_ucred = O_TD_UCRED; kab->thread_td_emuldata = O_TD_EMULDATA;
    kab->pcb_pcb_save = O_PCB_SAVE; kab->vmspace_vm_map = 0; kab->vmspace_vm_pmap = O_VM_PMAP; kab->pmap_pm_stats = O_PM_STATS;
    kab->sysentvec_sv_minuser = 0x68; kab->sysentvec_sv_maxuser = 0x70;
    kab->proc_p_mtx = 0x130; kab->vm_page_phys_addr = O_VM_PAGE_PHYS;
    kab->sysentvec_sv_table = 8; kab->sysentvec_sv_fetch_syscall_args = 176; kab->sysentvec_sv_set_syscall_retval = 168; kab->sysentvec_sv_sendsig = 48; kab->sysentvec_sv_trap = 240; kab->sysent_sy_call = 8;
    kab->sizeof_trapframe = 0x110; kab->pcb_pcb_flags = 0x100; kab->pcb_pcb_fsbase = 0x40; kab->pcb_pcb_gsbase = 0x48;
    kab->trapframe_tf_rdi = 0; kab->trapframe_tf_rsi = 8; kab->trapframe_tf_rdx = 16; kab->trapframe_tf_rcx = 24; kab->trapframe_tf_r8 = 32; kab->trapframe_tf_r9 = 40; kab->trapframe_tf_rax = 48;
    kab->trapframe_tf_rbx = 56; kab->trapframe_tf_rbp = 64; kab->trapframe_tf_r10 = 72; kab->trapframe_tf_r11 = 80; kab->trapframe_tf_r12 = 88; kab->trapframe_tf_r13 = 96; kab->trapframe_tf_r14 = 104;
    kab->trapframe_tf_r15 = 112; kab->trapframe_tf_trapno = 120; kab->trapframe_tf_fs = 124; kab->trapframe_tf_gs = 126; kab->trapframe_tf_addr = 128; kab->trapframe_tf_flags = 136;
    kab->trapframe_tf_es = 140; kab->trapframe_tf_ds = 142; kab->trapframe_tf_err = 224; kab->trapframe_tf_rip = 232; kab->trapframe_tf_cs = 240; kab->trapframe_tf_rflags = 248; kab->trapframe_tf_rsp = 256;
    kab->trapframe_tf_ss = 264;
    kab->k_UCODESEL = 67; kab->k_UDATASEL = 59; kab->k_UFSSEL = 19; kab->k_UGSSEL = 27; kab->k_PCB_FULL_IRET = 1; kab->k_TF_HASSEGS = 1; kab->k_LDT_MAX = 0;
    kab->sigacts_ps_flag = 0xca0; kab->sigacts_ps_mtx = 0xca8; kab->mtx_mtx_lock = 0x18;
    kab->sizeof_fork_req = 48; kab->fork_req_fr_flags = 0; kab->fork_req_fr_pages = 4; kab->fork_req_fr_procp = 16;
    kab->sizeof_sigaction = 32; kab->sigaction_sa_handler = 0; kab->sigaction_sa_flags = 8;
    kab->k_PS_NOCLDWAIT = 1; kab->k_TDS_CAN_RUN = 2; kab->k_SRQ_HOLDTD = 0; kab->k_SA_NODEFER = 0x10; kab->k_TDP_EXECVMSPC = TDP_EXECVMSPC;
    memset(&lkl_core_host_ops, 0, sizeof(lkl_core_host_ops));
    lkl_core_host_ops.thread_create = m_thread_create;
    lkl_core_host_ops.thread_join = m_thread_join;
}

static ps5_u32 run(unsigned rung)
{
    struct ps5_bases b;
    ps5_u32 r;

    world_reset();
    W.is6 = rung == 6;
    bind_imports();
    b.text = (ps5_u64)(unsigned long)image;
    b.data = b.text;
    ps5_epladder_bases(&b);
    r = ps5_epladder(KTD, rung);
    return r;
}

static void clear_inj(void)
{
    memset(&inj, 0, sizeof(inj));
}

/* expected call sequence */
static int xc[4096], xn;
static void xadd(int code) { xc[xn++] = code; }
static void xrep(int code, int n) { while (n-- > 0) xadd(code); }
static void parent_prefix(void)
{
    xn = 0;
    xadd(E_THREAD);
    xadd(E_MTXLOCK); xadd(E_MTXUNLOCK); xadd(E_FORK1); xadd(E_CRED); xadd(E_CFH); xadd(E_TLOCK); xadd(E_SCHED); xadd(E_TUNLOCK);
}
static void child_events(unsigned level, int after)
{
    if (level >= 2) { xadd(E_EXEC); xadd(E_VMFREE); }
    if (level >= 3) { xadd(E_MAPLOCK); xadd(E_MAPINS); xadd(E_MAPUNLOCK); }
    if (level >= 4) {
        xadd(E_ACQREF); xadd(E_PBALLOC); xadd(E_MMENTER); xrep(E_PTESET, 3);
        if (!after) { xadd(E_MMREMOVE); xadd(E_PBFREE); xadd(E_VMFREE); }
    }
    if (level >= 5) { xrep(E_SIGACT, 124); xrep(E_SIGREAD, 7); }
    if (level >= 7) { int k; for (k = 0; k < 4; k++) { xadd(E_FPUSET); xadd(E_FPUGET); } }
}
static void expect_rung6(void)
{
    parent_prefix();
    xadd(E_EXEC); xadd(E_VMFREE); xadd(E_MAPLOCK); xadd(E_MAPINS); xadd(E_MAPUNLOCK);
    xrep(E_SIGACT, 124); xrep(E_SIGREAD, 7);
    xadd(E_ACQREF); xadd(E_PBALLOC); xadd(E_MMENTER); xadd(E_PTESET); xadd(E_PLOCK); xadd(E_PUNLOCK);       /* the program group, RX, p_sysent under the proc lock */
    xadd(E_PLOCK); xadd(E_TDSIG); xadd(E_PUNLOCK);                                                       /* the parent: SIGKILL under the proc lock */
    xadd(E_WAIT6);                                                                                       /* no exit1 call: the kernel's exit path ran the exit */
    xadd(E_MMREMOVE); xadd(E_PBFREE); xadd(E_VMFREE);                                                    /* the release AFTER the reap */
}
static void expect_full(unsigned rung)
{
    const unsigned level = rung == 41 ? 4 : rung;
    const int after = rung == 41;

    parent_prefix();
    child_events(level, after);
    xadd(E_EXIT1);
    xadd(E_WAIT6);
    if (after) { xadd(E_MMREMOVE); xadd(E_PBFREE); xadd(E_VMFREE); }
}
static int seq_equal(const char *what)
{
    int i, ok = nev == xn;

    for (i = 0; ok && i < nev; i++)
        if (evc[i] != xc[i])
            ok = 0;
    checks++;
    if (!ok) {
        failures++;
        printf("FAIL %s: call sequence differs (got %d events, expected %d)\n  got:", what, nev, xn);
        for (i = 0; i < nev && i < 60; i++)
            printf(" %d", evc[i]);
        printf("\n  exp:");
        for (i = 0; i < xn && i < 60; i++)
            printf(" %d", xc[i]);
        printf("\n");
    }
    return ok;
}
static int alive_vms(void)
{
    int i, n = 0;

    for (i = 0; i < NVM; i++)
        if (vmx[i].used)
            n++;
    return n;
}
static void common_clean(const char *what)
{
    int i, locked = 0;

    for (i = 0; i < NVM; i++)
        if (vmx[i].maplocked)
            locked++;
    checks++;
    if (alive_vms() != 0 || W.pb_outstanding != 0 || W.pb_mapped || locked || W.tlock_depth != 0 || W.mtx_depth != 0) {
        failures++;
        printf("FAIL %s: leak/imbalance: live vmspaces %d, page blocks %d, mapped %d, map locks %d, thread lock depth %d, sigacts lock depth %d\n", what, alive_vms(), W.pb_outstanding, W.pb_mapped, locked,
               W.tlock_depth, W.mtx_depth);
    }
    CHECK_EQ(W32((void *)(unsigned long)W64(KPROC, O_P_SIGACTS), 0xca0) & 5, 0);          /* the kproc's NOCLDWAIT/CLDSIGIGN were cleared */
}
static int ring_has(const char *s)
{
    checks++;
    if (!strstr(ring, s)) {
        failures++;
        printf("FAIL ring lacks: %s\n", s);
        return 0;
    }
    return 1;
}
static int ring_lacks(const char *s)
{
    checks++;
    if (strstr(ring, s)) {
        failures++;
        printf("FAIL ring has: %s\n", s);
        return 0;
    }
    return 1;
}

#define RESULT(code, step, detail) ((ps5_u32)(code) | ((ps5_u32)(step) << 8) | ((ps5_u32)(detail) << 16))

/* ------------------------------------------------------------------ the tests ------------------------------------------------------------------ */
static void test_success(void)
{
    static const unsigned rungs[] = { 1, 2, 3, 4, 5, 7, 41 };
    unsigned i;
    int v0;

    for (i = 0; i < sizeof(rungs) / sizeof(rungs[0]); i++) {
        const unsigned rung = rungs[i], level = rung == 41 ? 4 : rung;
        char name[32];

        clear_inj();
        v0 = violations;
        snprintf(name, sizeof(name), "rung %u", rung);
        CHECK_EQ(run(rung), 0);
        expect_full(rung);
        seq_equal(name);
        common_clean(name);
        CHECK_EQ(violations, v0);
        CHECK_EQ(W.reaped, 1);
        CHECK_EQ(W.tlock_depth, 0);
        CHECK_EQ(W.ntlock, 1);
        ring_has("ps5: epladder r1: kproc proc=");
        ring_has("gate[+0x589]=0x5a");                       /* the kproc's byte as the mock holds it */
        ring_has("r1: before-run child proc=");
        ring_has("r1: before-run child thread=");
        ring_has("kstack=");
        ring_has("pcb is inside the stack, pcb+0x1c0 (fpu save) is inside the stack");
        ring_has("r1: [0x3424620] PASID-bind process=");
        ring_has("pid=4321");
        ring_has("bitmap=000000000000001f 0000000000000003 0000000000000000 used=7 of 192 devices=2 active=1");
        ring_has("max_threads_per_proc=512");
        ring_has("r1: after-exit child proc=");
        ring_has("fork1 rc=0 child proc=");
        ring_has("endpoint_cred_set rc=0");
        ring_has("reaped pid 111 status 0 after");
        if (level >= 2) {
            ring_has("r2: vmspace_exec(proc=");
            ring_has("minuser=0, maxuser=0x800000000000)");
            ring_has("r2: vmspace_exec rc=0");
            ring_has("r2: vmspace_free(old ");
            CHECK_EQ(W.exec_calls, 1);
            CHECK_EQ(W.exec_min, 0);
            CHECK_EQ(W.exec_max, 0x800000000000ull);
        } else {
            CHECK_EQ(W.exec_calls, 0);
            ring_lacks("r2:");
        }
        if (level >= 3) {
            ring_has("r3: vm_map_insert rc=0");
            CHECK_EQ(W.insert_start, 0x4000);                /* the F2-fixed bounds: 16 KiB aligned both ends */
            CHECK_EQ(W.insert_end, 0x800000000000ull);
        } else {
            CHECK_EQ(W.insert_calls, 0);
        }
        if (level >= 4) {
            ring_has("r4: ps5_mm_enter(va 0x7fffffff0000, R) rc=0 resident=5");
            if (rung != 41)
                ring_has("r4: ps5_mm_remove(0, 2^47) rc=0; resident before=5 after=1 baseline=1");
            CHECK_EQ(W.mm_enters, 1);
            CHECK_EQ(W.mm_removes, 1);
        }
        if (rung == 41) {
            ring_has("r4: release deferred to after exit1 (rung 41)");
            ring_has("r41: ps5_mm_remove(0, 2^47) rc=0; resident before=5 after=1 baseline=1");
            ring_has("r41: page_block_free(");
            ring_has("r41: vmspace_free(");
        } else if (level >= 4) {
            ring_has("r4: page_block_free(");
            ring_has("r4: vmspace_free(");
            ring_lacks("r41:");
        }
        if (level >= 5) {
            ring_has("r5: 124 kern_sigaction calls, 0 refused");
            ring_has("0 of 124 registered signals missing, 0 unexpected new bits");
            ring_has("r5: oact readback sig 126 rc=0");
            CHECK_EQ(W.nsigact, 131);
            for (int s = 1; s <= 128; s++)
                CHECK_EQ(W.sig_calls[s], (s <= 126 && s != 9 && s != 17) ? 1 : 0);
        }
        if (level >= 7) {
            ring_has("r7: default: image read back identical");
            ring_has("r7: reserved-MXCSR: set 0x80011f80, read back 0x1f80, expected 0x1f80");
            ring_has("r7: zero-header: read back");
            ring_has("the legacy image differs from the one passed");
            ring_has("r7: round trips ok");
            CHECK_EQ(W.fpuset_calls, 4);
            CHECK_EQ(W.mx_in[0], 0x1f80);                       /* default image */
            CHECK_EQ(W.mx_in[1], 0x80011f80u);                  /* reserved MXCSR bits handed to the adapter, which masks them */
            CHECK_EQ(W.mx_in[2], 0x1f80);
            CHECK_EQ(W.mx_in[3], 0x1f80);
            CHECK_EQ(W.xbv_in[0], 7);                           /* Linux's default xstate_bv: x87|SSE|AVX */
            CHECK_EQ(W.xbv_in[1], 7);
            CHECK_EQ(W.xbv_in[2], 0);                           /* the zero header */
            CHECK_EQ(W.xbv_in[3], 7);
            CHECK_EQ(W.extlen_in[0], 832 - 512);
            CHECK_EQ(W.extlen_in[2], 64);
            CHECK_EQ(W.extlen_in[3], 832 - 512);
        }
        ring_has("child: rung");
        ring_has("exit1");
    }
}

static void fails(const char *what, unsigned rung, ps5_u32 want);
/* ---- rung 6: the first user entry ---- */
static int count_ev(int code)
{
    int i, n = 0;

    for (i = 0; i < nev; i++)
        n += evc[i] == code;
    return n;
}

static void test_rung6(void)
{
    int v0;

    clear_inj();
    v0 = violations;
    CHECK_EQ(run(6), 0);
    expect_rung6();
    seq_equal("rung 6");
    common_clean("rung 6");
    CHECK_EQ(violations, v0);
    CHECK_EQ(W.reaped, 1);
    CHECK_EQ(W.is6, 1);
    CHECK_EQ(W.user, 0);
    CHECK_EQ(W.killed, 1);
    CHECK_EQ(W.tdsig_calls, 1);
    CHECK_EQ(W.tdsig_sig, 9);
    CHECK_EQ(W.plock_depth, 0);
    CHECK_EQ(count_ev(E_EXIT1), 0);                          /* the child did not exit1 itself: it returned into user mode and the kill ended it */
    CHECK_EQ(W.syscalls - 1000, 40);                         /* 10 x 20 ms of the mock's clock, 4 entries per step: the DELTA of the counters is what is reported */
    CHECK_EQ(W.no_task - 500, 40);
    CHECK_EQ(W64(P2, O_P_SYSENT), (unsigned long long)(unsigned long)vec_linux);
    CHECK_EQ(W.nsigact, 131);
    CHECK_EQ(W.mm_enters, 1);
    CHECK_EQ(W.mm_removes, 1);
    CHECK_EQ(memcmp(pbmem, prog_literal, 9), 0);
    ring_has("ps5: epladder rung 6 (level 6, release after the reap)");
    ring_has("r2: vmspace_exec(proc=");
    ring_has("r3: vm_map_insert rc=0");
    ring_has("r5: 124 kern_sigaction calls, 0 refused");
    ring_has("r6: vmspace_acquire_ref(proc ");
    ring_has("r6: ps5_mm_enter(va 0x7fffffff0000, RW) rc=0 resident=5");
    ring_has("r6: program written through the DMAP alias");
    ring_has("b8 2a 00 00 00 0f 05 eb f7");
    ring_has("r6: ps5_pte_set(RX, mask 0xf) rc=");
    ring_has("r6: RX: PTEs ");
    ring_has("r6: p_sysent = the Linux vector ");
    ring_has("r6: first frame: rip=0x7fffffff0000 rsp=0x7fffffff3f00 cs=0x43 ss=0x3b rflags=0x202 tf_flags=0x1 pcb_flags=0x1 fs=0x13 gs=0x1b (bases refused 0)");
    ring_has("child: rung 6 ready; returning into user mode at 0x7fffffff0000");
    ring_has("r6: after 200 ms in user mode: dispatcher entries=40 no_task=40; tdsignal(");
    ring_has("reaped pid 111 status 0x9 after");
    ring_has("r6: ps5_mm_remove(0, 2^47) rc=0; resident before=5 after=1 baseline=1");
    ring_has("r6: page_block_free(");
    ring_has("r6: vmspace_free(");
    ring_has("r6: user mode entered: dispatcher entries=40 (no_task=40), killed, reaped");
    ring_lacks("child: rung 6 finished");
    ring_lacks("r4:");
    ring_lacks("r41:");
    /* the counters of an earlier run do not leak into this one: the delta is taken from the value before the child could run */
    clear_inj();
    CHECK_EQ(run(6), 0);
    ring_has("dispatcher entries=40 (no_task=40)");
}

/* a rung-6 failure after the child entered user mode: killed and reaped anyway, the group released */
static void fails6(const char *what, ps5_u32 want)
{
    const int v0 = violations;
    ps5_u32 r = run(6);

    checks++;
    if (r != want) {
        failures++;
        printf("FAIL %s: result %08x, expected %08x\n", what, r, want);
    }
    CHECK_EQ(violations, v0);
    CHECK_EQ(W.tdsig_calls, 1);                              /* the child is ALWAYS killed once it ran in user mode */
    CHECK_EQ(count_ev(E_EXIT1), 0);
    CHECK_EQ(W.reaped, 1);
    common_clean(what);
}

static void test_rung6_failures(void)
{
    /* the vector is not usable by a user process: refused BEFORE p_sysent changes (a syscall with an unrouted slot is the CFI violation handler and a ud2) */
    clear_inj(); inj.no_linux_vec = 1; inj.native_maxuser = 0x800000000000ull;
    fails("no Linux vector", 6, RESULT(PS5_EPLADDER_RUNG, PS5_ELS_USER_VEC, 1));
    CHECK_EQ(W.pb_outstanding, 0);
    CHECK_EQ(W64(P2, O_P_SYSENT), (unsigned long long)(unsigned long)vec_native);
    clear_inj(); inj.vec_unrouted = 2;
    fails("dispatcher slot not routed", 6, RESULT(PS5_EPLADDER_RUNG, PS5_ELS_USER_VEC, 2));
    CHECK_EQ(W64(P2, O_P_SYSENT), (unsigned long long)(unsigned long)vec_native);
    clear_inj(); inj.vec_unrouted = 3;
    fails("fetch not routed", 6, RESULT(PS5_EPLADDER_RUNG, PS5_ELS_USER_VEC, 3));
    clear_inj(); inj.vec_unrouted = 4;
    fails("retval not routed", 6, RESULT(PS5_EPLADDER_RUNG, PS5_ELS_USER_VEC, 4));
    clear_inj(); inj.vec_unrouted = 5;
    fails("sendsig not routed", 6, RESULT(PS5_EPLADDER_RUNG, PS5_ELS_USER_VEC, 5));
    clear_inj(); inj.vec_unrouted = 6;
    fails("trap not routed", 6, RESULT(PS5_EPLADDER_RUNG, PS5_ELS_USER_VEC, 6));
    clear_inj(); inj.vec_unrouted = 7;
    fails("a route missing (thunk 0)", 6, RESULT(PS5_EPLADDER_RUNG, PS5_ELS_USER_VEC, 4));
    ring_has("check 4 (1 vector 2 dispatcher 3 fetch 4 retval 5 sendsig 6 trap)");
    ring_has("r6: CFI routes missing? the stage must PREPARE with routes for rung 6");
    /* the program group */
    clear_inj(); inj.maxuser = 0x100000ull;
    fails("placeholder below the program group", 6, RESULT(PS5_EPLADDER_RUNG, PS5_ELS_MAP_RANGE, 22));
    clear_inj(); inj.acq_null = 1;
    fails("acquire_ref NULL", 6, RESULT(PS5_EPLADDER_RUNG, PS5_ELS_PMAP_REF, 22));
    clear_inj(); inj.pballoc_null = 1;
    fails("page_block_alloc NULL", 6, RESULT(PS5_EPLADDER_RUNG, PS5_ELS_PMAP_ALLOC, 12));
    clear_inj(); inj.enter_rc = 12;
    fails("pmap_enter fails", 6, RESULT(PS5_EPLADDER_RUNG, PS5_ELS_USER_MAP, 12));
    CHECK_EQ(W.mm_removes, 1);                               /* the parent's release removes whatever the failing enter may have left */
    CHECK_EQ(W64(P2, O_P_SYSENT), (unsigned long long)(unsigned long)vec_native);
    clear_inj(); inj.dmap_null = 1;
    fails("no DMAP alias", 6, RESULT(PS5_EPLADDER_RUNG, PS5_ELS_USER_MAP, 14));
    clear_inj(); inj.pteset_rc = -22;
    fails("pte_set fails", 6, RESULT(PS5_EPLADDER_RUNG, PS5_ELS_PMAP_PTE, 22));
    CHECK_EQ(W64(P2, O_P_SYSENT), (unsigned long long)(unsigned long)vec_native);
    clear_inj(); inj.pte_stuck_rx = 1;
    fails("RX not applied", 6, RESULT(PS5_EPLADDER_RUNG, PS5_ELS_PMAP_ACCESS, (6u << 8) | (0u << 4) | 3));
    ring_has("r6: RX: slot 0 grants access 3, wanted 5");
    CHECK_EQ(W64(P2, O_P_SYSENT), (unsigned long long)(unsigned long)vec_native);
    clear_inj(); inj.remove_extra_res = 1;
    fails6("resident differs after the remove", RESULT(PS5_EPLADDER_RUNG, PS5_ELS_REL_RESIDENT, 1));
    ring_has("r6: ps5_mm_remove(0, 2^47) rc=0; resident before=5 after=2 baseline=1");
    /* parent side */
    clear_inj(); inj.user_noentries = 1;
    fails6("the dispatcher was never entered", RESULT(PS5_EPLADDER_RUNG, PS5_ELS_USER_ENTRIES, 0));
    ring_has("dispatcher entries=0 no_task=0; tdsignal(");
    ring_lacks("user mode entered");
    clear_inj(); inj.user_with_task = 1;
    fails6("entries but none without a ktask", RESULT(PS5_EPLADDER_RUNG, PS5_ELS_USER_ENTRIES, 40));
    ring_has("dispatcher entries=40 no_task=0; tdsignal(");
    clear_inj(); inj.exit_status = 11;
    fails6("the child died of another signal", RESULT(PS5_EPLADDER_RUNG, PS5_ELS_USER_STATUS, 11));
    ring_has("r6: the child did not die of SIGKILL: wait status 0xb");
    {   /* the kill has no effect: the child is not a zombie 3 s later; the rung says so and releases NOTHING (the group may still be mapped) */
        clear_inj(); inj.kill_ignored = 1;
        CHECK_EQ(run(6), RESULT(PS5_EPLADDER_CHILD, 4, 0));
        ring_has("r6: the child is still not a zombie 3000 ms after SIGKILL");
        CHECK_EQ(W.tdsig_calls, 1);
        CHECK_EQ(W.reaped, 0);
        CHECK_EQ(W.mm_removes, 0);
        CHECK_EQ(W.pb_outstanding, 1);
        CHECK_EQ(W.user, 1);                                 /* still spinning: the report is the only thing the rung can do */
        CHECK_EQ(count_ev(E_PBFREE), 0);
        CHECK_EQ(count_ev(E_WAIT6), 0);
    }
    /* a child that failed BEFORE user mode is never killed (it exits itself) */
    clear_inj(); inj.vec_unrouted = 2;
    run(6);
    CHECK_EQ(W.tdsig_calls, 0);
    CHECK_EQ(count_ev(E_TDSIG), 0);
    /* the ring tag of rung 4's PTE lines is not left at r6 by an earlier rung 6 */
    clear_inj();
    CHECK_EQ(run(4), 0);
    ring_has("r4: RX: PTEs ");
    ring_lacks("r6:");
}

static void test_fork_vector_fallbacks(void)
{
    clear_inj();
    inj.maxuser = 0x7ffffffff000ull;                         /* not a granule multiple: the placeholder end is clamped DOWN to a 16 KiB boundary (the F2 rule) */
    CHECK_EQ(run(3), 0);
    CHECK_EQ(W.exec_max, 0x7ffffffff000ull);
    CHECK_EQ(W.insert_start, 0x4000);
    CHECK_EQ(W.insert_end, 0x7fffffffc000ull);
    common_clean("clamped maxuser");
    /* without the core's Linux vector the child's own p_sysent is read */
    clear_inj();
    inj.no_linux_vec = 1;
    inj.native_maxuser = 0x800000000000ull;
    CHECK_EQ(run(2), 0);
    ring_has("from the child vector");
    CHECK_EQ(W.exec_max, 0x800000000000ull);
    /* ... and a vector without a user range is refused BEFORE vmspace_exec */
    clear_inj();
    inj.no_linux_vec = 1;
    inj.native_maxuser = 0;
    CHECK_EQ(run(2), RESULT(PS5_EPLADDER_RUNG, PS5_ELS_EXEC_BOUNDS, 22));
    CHECK_EQ(W.exec_calls, 0);
    common_clean("no user range");
    /* a placeholder that would end below the rung-4 group */
    clear_inj();
    inj.maxuser = 0x100000ull;
    CHECK_EQ(run(4), RESULT(PS5_EPLADDER_RUNG, PS5_ELS_MAP_RANGE, 22));
    common_clean("placeholder below the group");
    clear_inj();
    inj.maxuser = 0x4000;
    CHECK_EQ(run(3), RESULT(PS5_EPLADDER_RUNG, PS5_ELS_EXEC_BOUNDS, 22));
    CHECK_EQ(W.exec_calls, 0);
    common_clean("maxuser below two granules");
}

/* a failing step: the result word, and the child STILL exits (exit1 present, thread lock balanced, nothing leaked) */
static void fails(const char *what, unsigned rung, ps5_u32 want)
{
    const int v0 = violations;
    ps5_u32 r = run(rung);

    checks++;
    if (r != want) {
        failures++;
        printf("FAIL %s: result %08x, expected %08x\n", what, r, want);
    }
    CHECK_EQ(violations, v0);
    {
        int i, ex = 0, w6 = 0;

        for (i = 0; i < nev; i++) {
            ex += evc[i] == E_EXIT1;
            w6 += evc[i] == E_WAIT6;
        }
        checks++;
        if (ex != 1 || w6 < 1) {
            failures++;
            printf("FAIL %s: exit1 %d times, kern_wait6 %d times\n", what, ex, w6);
        }
    }
    common_clean(what);
}

static void test_child_failures(void)
{
    /* rung 2: vmspace_exec refuses: nothing changed, the old vmspace is the exit1's business */
    clear_inj(); inj.exec_rc = 12;
    fails("exec ENOMEM", 2, RESULT(PS5_EPLADDER_RUNG, PS5_ELS_EXEC, 12));
    CHECK_EQ(W.nvmfree, 0);
    clear_inj(); inj.exec_rc = 12;
    fails("exec ENOMEM at rung 7", 7, RESULT(PS5_EPLADDER_RUNG, PS5_ELS_EXEC, 12));
    clear_inj(); inj.exec_same_vm = 1;
    fails("exec returned the same vmspace", 2, RESULT(PS5_EPLADDER_RUNG, PS5_ELS_EXEC_VM, 22));
    CHECK_EQ(W.nvmfree, 0);                                  /* never free the vmspace the process still uses */
    /* rung 3 */
    clear_inj(); inj.insert_rc = 1;
    fails("insert fails", 3, RESULT(PS5_EPLADDER_RUNG, PS5_ELS_MAP_INSERT, 1));
    CHECK_EQ(W.insert_calls, 1);
    clear_inj(); inj.insert_rc = 3;
    fails("insert overlaps", 4, RESULT(PS5_EPLADDER_RUNG, PS5_ELS_MAP_INSERT, 3));
    /* rung 4 */
    clear_inj(); inj.acq_null = 1;
    fails("acquire_ref NULL", 4, RESULT(PS5_EPLADDER_RUNG, PS5_ELS_PMAP_REF, 22));
    clear_inj(); inj.pballoc_null = 1;
    fails("page_block_alloc NULL", 4, RESULT(PS5_EPLADDER_RUNG, PS5_ELS_PMAP_ALLOC, 12));
    CHECK_EQ(W.mm_enters, 0);
    clear_inj(); inj.enter_rc = 12;
    fails("pmap_enter fails", 4, RESULT(PS5_EPLADDER_RUNG, PS5_ELS_PMAP_ENTER, 12));
    CHECK_EQ(W.mm_removes, 1);                               /* cleanup removes whatever the failing enter may have left */
    clear_inj(); inj.pteset_rc = -22;
    fails("pte_set fails", 5, RESULT(PS5_EPLADDER_RUNG, PS5_ELS_PMAP_PTE, 22));
    clear_inj(); inj.pte_stuck_rx = 1;
    fails("RX not applied", 4, RESULT(PS5_EPLADDER_RUNG, PS5_ELS_PMAP_ACCESS, (3u << 8) | (0u << 4) | 3));
    clear_inj(); inj.remove_extra_res = 1;
    fails("resident differs after remove", 4, RESULT(PS5_EPLADDER_RUNG, PS5_ELS_PMAP_RESIDENT, 1));
    ring_has("resident before=5 after=2 baseline=1");
    clear_inj(); inj.remove_extra_res = 1;
    fails("resident differs after remove, rung 41", 41, RESULT(PS5_EPLADDER_RUNG, PS5_ELS_REL_RESIDENT, 1));
    ring_has("r41: ps5_mm_remove(0, 2^47) rc=0; resident before=5 after=2 baseline=1");
    /* rung 5 */
    clear_inj(); inj.sig_rc = 78; inj.sig_rc_at = 0;
    fails("sigaction ENOSYS (no scratch)", 5, RESULT(PS5_EPLADDER_RUNG, PS5_ELS_SIG_ACT, 78));
    CHECK_EQ(W.nsigact, 8);                                  /* bounded: stops after 8 refusals */
    ring_has("8 refused (stopped after 8 refusals), first errno 78");
    clear_inj(); inj.sig_rc = 14; inj.sig_rc_at = 64;
    fails("sigaction EFAULT at one signal", 5, RESULT(PS5_EPLADDER_RUNG, PS5_ELS_SIG_ACT, 14));
    ring_has("kern_sigaction(sig 64) rc=14");
    clear_inj(); inj.sig_miss_caught_at = 20;
    fails("caught bit missing", 5, RESULT(PS5_EPLADDER_RUNG, PS5_ELS_SIG_CAUGHT, 1));
    ring_has("1 of 124 registered signals missing");
    clear_inj(); inj.sig_bad_oact_at = 65;
    fails("oact differs", 5, RESULT(PS5_EPLADDER_RUNG, PS5_ELS_SIG_CAUGHT, 1));
    /* rung 7 */
    clear_inj(); inj.fpuset_rc = 22;
    fails("fpusetregs refuses", 7, RESULT(PS5_EPLADDER_RUNG, PS5_ELS_FPU_SET, 22));
    clear_inj(); inj.fpuset_rc = 22; inj.fpu_set_rc_at = 2;
    fails("fpusetregs refuses the MXCSR case", 7, RESULT(PS5_EPLADDER_RUNG, PS5_ELS_FPU_MXCSR, 22));
    clear_inj(); inj.fpuset_rc = 22; inj.fpu_set_rc_at = 3;
    fails("fpusetregs refuses the zero header", 7, RESULT(PS5_EPLADDER_RUNG, PS5_ELS_FPU_ZERO, 22));
    clear_inj(); inj.fpuset_rc = 22; inj.fpu_set_rc_at = 4;
    fails("fpusetregs refuses the restore", 7, RESULT(PS5_EPLADDER_RUNG, PS5_ELS_FPU_COMPARE, (2u << 8) | 1));
    clear_inj(); inj.fpuget_rc = 22;
    fails("fpugetregs refuses", 7, RESULT(PS5_EPLADDER_RUNG, PS5_ELS_FPU_GET, 22));
    clear_inj(); inj.fpu_no_mask = 1;
    fails("MXCSR not masked", 7, RESULT(PS5_EPLADDER_RUNG, PS5_ELS_FPU_MXCSR, 0x100 | 0x80));  /* readback 0x80011f80: low byte 0x80 */
    ring_has("r7: reserved-MXCSR: set 0x80011f80, read back 0x80011f80, expected 0x1f80");
    clear_inj(); inj.xsize = 2048;
    fails("image larger than the save area", 7, RESULT(PS5_EPLADDER_RUNG, PS5_ELS_FPU_SIZE, 2048));
    CHECK_EQ(W.fpuset_calls, 0);
    clear_inj(); inj.xsize = 100;
    fails("image smaller than the legacy area", 7, RESULT(PS5_EPLADDER_RUNG, PS5_ELS_FPU_SIZE, 100));
    clear_inj(); inj.xsave = 1; inj.xsize = 512;             /* no XSAVE: a 512-byte image, NULL extension, no zero-header case */
    CHECK_EQ(run(7), 0);
    CHECK_EQ(W.fpuset_calls, 2);
    common_clean("no xsave");
}

static void test_parent_failures(void)
{
    clear_inj(); inj.fork_rc = 12;
    CHECK_EQ(run(2), RESULT(PS5_EPLADDER_FORK, 2, 12));
    ring_has("fork1 rc=12 child proc=");
    CHECK_EQ(W.child_fn == NULL, 1);
    CHECK_EQ(W.mtx_depth, 0);
    clear_inj(); inj.cred_rc = 22;
    CHECK_EQ(run(2), RESULT(PS5_EPLADDER_FORK, 3, 22));
    CHECK_EQ(W.child_fn == NULL, 1);                         /* never made runnable */
    clear_inj(); inj.never_runs = 1;
    CHECK_EQ(run(3), RESULT(PS5_EPLADDER_CHILD, 1, 0));
    CHECK_EQ(W.ran, 0);
    clear_inj(); inj.exit1_noop = 1;
    CHECK_EQ(run(1), RESULT(PS5_EPLADDER_CHILD, 3, 0));      /* the child ran and finished but never became a zombie */
    ring_has("did not reach the zombie state within 3 s");
    clear_inj(); inj.wait_rc = 10;
    CHECK_EQ(run(1), RESULT(PS5_EPLADDER_REAP, 1, 10));
    clear_inj(); inj.thread_fail = 1;
    CHECK_EQ(run(1), RESULT(PS5_EPLADDER_THREAD, 1, 12));
    clear_inj(); inj.thread_never = 1;
    CHECK_EQ(run(1), RESULT(PS5_EPLADDER_THREAD, 2, 0));
    clear_inj(); inj.no_host = 1;
    CHECK_EQ(run(1), RESULT(PS5_EPLADDER_NOHOST, 0, 0));
    CHECK_EQ(nev, 0);
    clear_inj(); inj.no_kproc = 1;
    CHECK_EQ(run(1), RESULT(PS5_EPLADDER_NOHOST, 1, 0));
    clear_inj(); inj.caller_not_kproc = 1;
    CHECK_EQ(run(1), RESULT(PS5_EPLADDER_NOHOST, 1, 0));
    CHECK_EQ(W.child_fn == NULL, 1);
    /* the kproc keeps its NOCLDWAIT when something else cleared nothing: a parent that does not clear it must be unable to reap (this is the mock's exit1 reparent rule) */
    clear_inj(); inj.kproc_flag = 1;
    CHECK_EQ(run(1), 0);                                     /* the ladder clears it, as do_fork does */
    ring_has("kproc sigacts flag 0x1 -> cleared");
}

static void test_unsupported(void)
{
    static const unsigned bad[] = { 0, 8, 9, 10, 40, 42, 100, 4095 };
    unsigned i;

    for (i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        clear_inj();
        CHECK_EQ(run(bad[i]), RESULT(PS5_EPLADDER_UNSUPPORTED, bad[i] & 0xff, bad[i]));
        CHECK_EQ(nev, 0);                                    /* nothing ran, not even the host thread */
        CHECK_EQ(W.child_fn == NULL, 1);
    }
    clear_inj();
    run(8);
    ring_has("rung 8 is not implemented (known rungs: 1 2 3 4 5 6 7 41)");
}

static void test_no_bases(void)
{
    struct ps5_bases b = { 0, 0 };

    clear_inj();
    world_reset();
    bind_imports();
    ps5_epladder_bases(&b);
    CHECK_EQ(ps5_epladder(KTD, 1), 0);
    ring_has("r1: kernel globals skipped");
    ring_lacks("PASID state");
}

int main(int argc, char **argv)
{
    if (ps5_fw_bind_golden() != 0) {
        fprintf(stderr, "failed to bind golden firmware table\n");
        return 2;
    }
    image = mmap(NULL, IMAGE_BYTES, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (image == MAP_FAILED) {
        perror("mmap");
        return 2;
    }
    if (argc == 3 && !strcmp(argv[1], "--ring")) {            /* dump the ring of one successful rung (docs/ps5_p3/epladder.md quotes these lines) */
        clear_inj();
        printf("result %08x\n%s", run((unsigned)atoi(argv[2])), ring);
        return 0;
    }
    test_success();
    test_rung6();
    test_rung6_failures();
    test_fork_vector_fallbacks();
    test_child_failures();
    test_parent_failures();
    test_unsupported();
    test_no_bases();
    printf("ps5_epladder_host: %d checks, %d failures, %d violations\n", checks, failures, violations);
    return failures != 0 || violations != 0;
}
