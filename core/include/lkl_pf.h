#ifndef LKL_PF_H
#define LKL_PF_H

#ifndef PF_PERIOD_MS
#define PF_PERIOD_MS 4000
#endif
#ifndef PF_WINDOW_MS
#define PF_WINDOW_MS 250
#endif
#ifndef PF_MAX_LINES
#define PF_MAX_LINES 4000
#endif
#define PF_PERIOD_NS (PF_PERIOD_MS * 1000000ULL)
#define PF_WINDOW_NS (PF_WINDOW_MS * 1000000ULL)
#define PF_PATH_MAX 4096 /* bytes including NUL */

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

#if defined(LKL_PF) && LKL_PF
uint64_t lkl_pf_now_ns(void);
uint64_t lkl_pf_tsc_ns(uint64_t tsc);
uint32_t lkl_pf_btid(void);
/* The caller must pin td, or otherwise know that it is still live. */
uint32_t lkl_pf_td_tid(unsigned long td);
int lkl_pf_on(uint64_t t);
static inline uint64_t lkl_pf_window(uint64_t t) { return t / PF_PERIOD_NS; }
/* t0 selects the window, or t1 if t0's window is not accepting records.
 * A sampled span may begin before the window or end after it. */
void lkl_pf_rec(uint32_t kind, uint32_t tid, uint64_t t0, uint64_t t1,
                uint64_t a, uint64_t b, uint64_t c);
/* Intern a NUL-terminated path in t's window; 0 means unavailable. */
uint64_t lkl_pf_path(uint64_t t, const char *path);

/* Valid only inside the core printer's closed-window CPU resolver. */
void lkl_pf_closed_rec(uint32_t kind, uint32_t tid, uint64_t t0, uint64_t t1,
                       uint64_t a, uint64_t b, uint64_t c);
uint64_t lkl_pf_closed_path(uint64_t t, const char *path);
void lkl_pf_cpu_closed(uint64_t w, const struct lkl_pf_record *rows, unsigned count);
#else
static inline uint64_t lkl_pf_now_ns(void) { return 0; }
static inline uint64_t lkl_pf_tsc_ns(uint64_t tsc) { return 0; }
static inline uint32_t lkl_pf_btid(void) { return 0; }
static inline uint32_t lkl_pf_td_tid(unsigned long td) { return 0; }
static inline int lkl_pf_on(uint64_t t) { return 0; }
static inline uint64_t lkl_pf_window(uint64_t t) { return 0; }
static inline void lkl_pf_rec(uint32_t kind, uint32_t tid, uint64_t t0, uint64_t t1,
                              uint64_t a, uint64_t b, uint64_t c) {}
static inline uint64_t lkl_pf_path(uint64_t t, const char *path) { return 0; }
#endif
#endif /* !__KERNEL__ */

#endif /* LKL_PF_H */
