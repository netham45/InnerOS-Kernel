#ifndef LKL_PF_H
#define LKL_PF_H

#ifndef PF_PERIOD_MS
#define PF_PERIOD_MS 4000
#endif
#ifndef PF_WINDOW_MS
#define PF_WINDOW_MS 125
#endif
#ifndef PF_MAX_LINES
#define PF_MAX_LINES 4000
#endif
#ifndef PF_TSC_KHZ
#define PF_TSC_KHZ 1596300
#endif
#define PF_PERIOD_TSC (PF_PERIOD_MS * 1ULL * PF_TSC_KHZ)
#define PF_WINDOW_TSC (PF_WINDOW_MS * 1ULL * PF_TSC_KHZ)
#define PF_PATH_MAX 4096 /* bytes including NUL */

/* Game-agnostic boot default (the compositor/Wine plumbing). The game processes come from
 * `pf_targets=` on the kernel command line (INNEROS_PF_TARGETS), which replaces this list. */
#ifndef PF_TARGET_COMMS
#define PF_TARGET_COMMS "wineserver,Xwayland,kwin_wayland"
#endif

#if defined(LKL_PF) && LKL_PF
/* Packed bridge between the guest syscall entry and its owning native vec. */
enum lkl_pf_sys_stage {
    LKL_PF_SYS_WAIT, LKL_PF_SYS_BIND, LKL_PF_SYS_IMPORT, LKL_PF_SYS_PREBODY,
    LKL_PF_SYS_HANDLER, LKL_PF_SYS_EXPORT, LKL_PF_SYS_UNBIND, LKL_PF_SYS_RELEASE,
    LKL_PF_SYS_VEC_PRE, LKL_PF_SYS_VEC_POST, LKL_PF_SYS_SECCOMP, LKL_PF_SYS_RUNNING,
};

struct lkl_pf_sys_stages {
    unsigned long long words[3];
    unsigned int flags;
};

static inline void lkl_pf_sys_duration(struct lkl_pf_sys_stages *out,
                                       enum lkl_pf_sys_stage stage,
                                       unsigned long long ns)
{
    unsigned int unit_shift = stage == LKL_PF_SYS_WAIT ||
        stage == LKL_PF_SYS_HANDLER || stage == LKL_PF_SYS_RUNNING ? 7 : 5;
    unsigned int shift = (stage & 3) * 16;
    unsigned long long half = 1ULL << (unit_shift - 1);
    unsigned long long value = ns > (0xfffeULL << unit_shift) - half ?
        0xfffe : (ns + half) >> unit_shift;
    unsigned long long *word = &out->words[stage >> 2];

    *word = (*word & ~(0xffffULL << shift)) | (value << shift);
    if (value == 0xfffe)
        out->flags |= 1u << 13;
}
#endif

#if defined(LKL_PF) && LKL_PF
enum lkl_pf_fault_stage {
    LKL_PF_FAULT_TOKEN, LKL_PF_FAULT_BIND, LKL_PF_FAULT_MMAP,
    LKL_PF_FAULT_PROJ_LOCK, LKL_PF_FAULT_MM, LKL_PF_FAULT_PROJECT,
    LKL_PF_FAULT_BACKOFF, LKL_PF_FAULT_INVALIDATE, LKL_PF_FAULT_PREFAULT,
    LKL_PF_FAULT_TAIL, LKL_PF_FAULT_STAGE_COUNT,
};

/* Host stack storage lent to the synchronous guest fault entry. Each leg
 * accumulates exact ns across retries; quantize once when emitting. */
struct lkl_pf_fault {
    unsigned long long ns[LKL_PF_FAULT_STAGE_COUNT], start;
    unsigned int gtid, btid, vm_fault;
    unsigned char vma_class, map_shortage;
};

static inline void lkl_pf_fault_add(struct lkl_pf_fault *pf,
                                   enum lkl_pf_fault_stage stage,
                                   unsigned long long start,
                                   unsigned long long end)
{
    if (start && end >= start)
        pf->ns[stage] += end - start;
}
#endif

/* Also staged into the guest kernel to share the window configuration.
 * Guest callers use the host-op wrappers in <asm/lkl_pf.h>. */
#ifndef __KERNEL__
#include <stdint.h>

struct lkl_pf_record {
    uint64_t t0, t1;
    uint32_t kind, tid;
    uint64_t a, b, c;
};
_Static_assert(sizeof(struct lkl_pf_record) == 48, "PF record layout");

struct lkl_ktask;
enum lkl_pf_role {
    LKL_PF_ROLE_GUEST_ENDPOINT = 256,
    LKL_PF_NATIVE_GPU_WORKER = 257,
    LKL_PF_NATIVE_GPU_BELL,
    LKL_PF_NATIVE_GPU_READBACK,
    LKL_PF_NATIVE_IRQ_PUMP,
    LKL_PF_NATIVE_COORDINATOR,
    LKL_PF_NATIVE_PRINTER,
    LKL_PF_NATIVE_TIMER_SOFTCLOCK,
};

#if defined(LKL_PF) && LKL_PF
uint64_t lkl_pf_now_ns(void);
/* Core BOOT pf= allow-list; absent means all five subsystems. */
#define LKL_PF_CORE_REC   1u
#define LKL_PF_CORE_PROF  2u
#define LKL_PF_CORE_COORD 4u
#define LKL_PF_CORE_HOSTWAIT 8u
#define LKL_PF_CORE_GASP  16u
int lkl_pf_core_enabled(unsigned bit);
uint64_t lkl_pf_tsc_ns(uint64_t tsc);
uint32_t lkl_pf_btid(void);
/* Samples the current FreeBSD thread's CPU clock at most once per active ms. */
void lkl_pf_thread_cpu_tick(unsigned role);
/* The caller must pin td, or otherwise know that it is still live. */
uint32_t lkl_pf_td_tid(unsigned long td);
/* Current raw-TSC gate; use before taking a fresh nanosecond stamp. */
int lkl_pf_active(void);
/* Saved host-ns timestamp membership in an armed capture window. */
int lkl_pf_on(uint64_t t);
/* Resolve a saved host-ns stamp to its TSC-domain window. */
uint64_t lkl_pf_window(uint64_t t);
/* The supplied endpoint or native thread must remain live through the read. */
int lkl_pf_target_for(const struct lkl_ktask *kt);
int lkl_pf_target_td(void *td);
int lkl_pf_current_target(void);
/* Window-boundary heartbeat progress words (ps5_pf.c).  The sampler and the coordinator publish where they are; the pf heartbeat thread prints them
 * beside the kernel lock words.  Callers outside ps5_pf.c take weak references so builds without the heartbeat still link.
 * stage: 0 idle, 1 per-CPU runstate (idx=cpu), 2 endpoint copy, 3 tdfind (idx/n/td/tid), 4 proc locked, 5 scan done. */
void lkl_pf_hb_coord(unsigned step);
void lkl_pf_hb_samp(unsigned stage, unsigned idx, unsigned n, const void *td, unsigned tid);
/* t0 selects the window, or t1 if t0's window is not accepting records.
 * A sampled span may begin before the window or end after it. */
void lkl_pf_rec(uint32_t kind, uint32_t tid, uint64_t t0, uint64_t t1,
                uint64_t a, uint64_t b, uint64_t c);
/* Stream until the small producer ring fills; overflow is counted per kind.
 * Short-bundle sampling remains available as a last resort. */
int lkl_pf_sample_bundle(uint64_t t0, uint64_t t1, unsigned ordinal, int error);
void lkl_pf_sample_drop(uint64_t t, unsigned count);
/* Intern a NUL-terminated path in t's window; 0 means unavailable. */
uint64_t lkl_pf_path(uint64_t t, const char *path);

/* Valid only inside the core printer's closed-window CPU resolver. */
void lkl_pf_closed_rec(uint32_t kind, uint32_t tid, uint64_t t0, uint64_t t1,
                       uint64_t a, uint64_t b, uint64_t c);
uint64_t lkl_pf_closed_path(uint64_t t, const char *path);
void lkl_pf_cpu_closed(uint64_t w, const struct lkl_pf_record *rows, unsigned count,
                       unsigned *stop);
#else
static inline uint64_t lkl_pf_now_ns(void) { return 0; }
static inline uint64_t lkl_pf_tsc_ns(uint64_t tsc) { return 0; }
static inline uint32_t lkl_pf_btid(void) { return 0; }
static inline uint32_t lkl_pf_td_tid(unsigned long td) { return 0; }
static inline void lkl_pf_thread_cpu_tick(unsigned role) { (void)role; }
static inline int lkl_pf_active(void) { return 0; }
static inline int lkl_pf_on(uint64_t t) { return 0; }
static inline uint64_t lkl_pf_window(uint64_t t) { return 0; }
static inline int lkl_pf_target_for(const struct lkl_ktask *kt) { return 0; }
static inline int lkl_pf_target_td(void *td) { return 0; }
static inline int lkl_pf_current_target(void) { return 0; }
static inline void lkl_pf_rec(uint32_t kind, uint32_t tid, uint64_t t0, uint64_t t1,
                              uint64_t a, uint64_t b, uint64_t c) {}
static inline uint64_t lkl_pf_path(uint64_t t, const char *path) { return 0; }
#endif
#endif /* !__KERNEL__ */

#endif /* LKL_PF_H */
