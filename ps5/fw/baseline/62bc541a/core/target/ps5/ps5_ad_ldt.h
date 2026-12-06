/*
 * ps5_ad_ldt.h - PS5 (retail 10.60) binding of the core's OPTIONAL import `ldt_set` (lkl_kimports.h v4): overwrite entries [start, start+num) of the calling
 * process' LDT with 8-byte hardware descriptors, allocating the process LDT on first use.  Evidence: docs/ps5_ad/ldt.md.  Owner: Ia32Exec2.
 *
 * Sony's kernel keeps FreeBSD's per-process LDT (proc+0xb48 = proc_ldt {u64 ldt_base; int refcnt at +8}, proc+0xb50 = its 16-byte system descriptor, GDT slot 0x58) but its
 * sysarch refuses the LDT operations, so `amd64_set_ldt` (the validating front end the native loader thunk calls on 11.4/14.4) does not exist.  What exists is the back end:
 *     0x4b9390  struct proc_ldt *user_ldt_alloc(struct proc *p, int force)      dt_lock held on entry and on return (it drops it around the allocation); installs the LDT
 *                                                                                 on the CURRENT CPU when p is curproc (critical section, lldt 0x58); no IPI for other CPUs
 *     0x4b9620  int  amd64_set_ldt_data(td, start, num, kernel descs)            unchecked, unlocked copy into the process LDT (always 0)
 *     0x3a1c2f0 dt_lock (sleep mutex: 0x4eec40 lock / 0x4ef1d0 unlock, args (&lock, 0, 0, 0))
 *     0x1aa2018 max_ldt_segment (int, 1024 in the image; the sysctl is read-only)
 * The adapter is FreeBSD's amd64_set_ldt for an explicit range: range check against max_ldt_segment, the descriptor access-violation checks (system types EACCES, a present
 * descriptor must be DPL 3, a conforming code segment must be present; a system-null entry is stored with its present bit cleared), dt_lock around alloc + store, PCB_FULL_IRET.
 * Not done (see the doc): the all-CPU LDTR refresh FreeBSD's allocator does with smp_rendezvous: other CPUs running a thread of the process pick the LDT up at their next switch-in.
 */
#ifndef PS5_AD_LDT_H
#define PS5_AD_LDT_H

#include "ps5_abi.h"

struct lkl_kimports;

#define PS5_LDT_RAW_ALLOC       0x4b9390ull   /* struct proc_ldt *(proc, force): dt_lock held */
#define PS5_LDT_RAW_STORE       0x4b9620ull   /* int (td, start, num, kernel descs) */
#define PS5_LDT_RAW_MTX_LOCK    0x4eec40ull   /* void (lock word, 0, 0, 0) */
#define PS5_LDT_RAW_MTX_UNLOCK  0x4ef1d0ull
#define PS5_LDT_RAW_DT_LOCK     0x3a1c2f0ull  /* data: the dt_lock mutex */
#define PS5_LDT_RAW_MAX_LDT     0x1aa2018ull  /* data: int max_ldt_segment */

#define PS5_LDT_TD_PROC         0x8u
#define PS5_LDT_TD_PCB          0x3f8u
#define PS5_LDT_PCB_FLAGS       0x100u
#define PS5_LDT_PCBF_FULL_IRET  1u
#define PS5_LDT_PROC_LDT        0xb48u        /* proc+0xb48: struct proc_ldt * (NULL = no private LDT) */

#define PS5_LDT_CHUNK           64u           /* descriptors stored per raw call (a 512-byte private copy: the system-null fix-up edits it) */
#define PS5_LDT_EINVAL          22
#define PS5_LDT_EACCES          13
#define PS5_LDT_ENOMEM          12

struct ps5_ldt_raw {
    void *(*alloc)(void *proc, int force);
    int (*store)(void *td, int start, int num, const void *descs);
    void (*mtx_lock)(void *word, int opts, const char *file, int line);
    void (*mtx_unlock)(void *word, int opts, const char *file, int line);
    void *dt_lock;
    const volatile int *max_ldt;
};

struct ps5_ldt_stats {
    ps5_u32 calls, stores, refused_range, refused_access, alloc_failed;
};

void ps5_ad_ldt_bind(const struct ps5_bases *b);
void ps5_ad_ldt_bind_raw(const struct ps5_ldt_raw *raw);          /* tests */
const struct ps5_ldt_raw *ps5_ad_ldt_raw_get(void);
void ps5_ad_ldt_stats(struct ps5_ldt_stats *out);

/* lkl_kimports-shaped: int ldt_set(void *td, u32 start, u32 num, const u64 *descs): 0 or a positive errno. */
int ps5_ki_ldt_set(void *td, ps5_u32 start, ps5_u32 num, const ps5_u64 *descs);

/* Host-test only: PS5_LDT_VERIFY_PROLOGUE=1 makes ps5_ad_ldt_install read both raw entries' bytes (allocator `push rbp; mov rbp,rsp; push r15`, store `push rbp; mov rbp,rsp; mov rax,[rdi+8]`) and
 * install ps5_ki_ldt_set only when both match.  Production (0, the default) installs unconditionally and does not read Sony kernel text, a conservative choice (kernel text can be read: ps5/KNOWN_FACTS.md 58; the g0 crash is unexplained, docs/PS5_FIRST_CORE_RUN.md 'g0 re-examined'). */
#ifndef PS5_LDT_VERIFY_PROLOGUE
#define PS5_LDT_VERIFY_PROLOGUE 0
#endif
void ps5_ad_ldt_install(struct lkl_kimports *imp);
#define PS5_LDT_ALLOC_PROLOGUE_BYTES { 0x55, 0x48, 0x89, 0xe5, 0x41, 0x57, 0x41, 0x56 }
#define PS5_LDT_STORE_PROLOGUE_BYTES { 0x55, 0x48, 0x89, 0xe5, 0x48, 0x8b, 0x47, 0x08 }
#define PS5_LDT_PROLOGUE_LEN 8u

#endif
