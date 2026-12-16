/*
 * ps5_ad_shmkq.h - adapters from the core's shared-memory object / kqueue imports to the Sony 10.60 entries (package shmkq).
 * Evidence for every constant: docs/ps5_ad/shmkq.md (instruction offsets of kernel_1060.bin, raw image offsets relative to the kernel TEXT base).
 *
 * Same contract as ps5_ad_fdnet.h: an adapter calls a few raw entries through `struct ps5_shmkq_raw` (bound to text base + raw offset by ps5_ad_shmkq_bind(), to mocks by
 * tests/ps5_ad_shmkq_host.c); a request the Sony shape cannot express is refused (ONE lkl_printf ring line, nothing called, the import's own failure value).
 *
 * ADAPTED: kern_ftruncate, shm_create, shm_file_info, kq_op.
 * REFUSED: shm_map, shm_unmap.  The 10.60 image has NO such function (uipc_shm.c's shm_map/shm_unmap were removed by the whole-program link: docs/ps5_ad/shmkq.md "shm_map").
 *   Both imports are OPTIONAL, so the refusal is their documented NULL slot: ps5_ad_shmkq_install() leaves them untouched (NULL), the core's own gates (window.c:256, dev_gpu.c:1835,
 *   dev_gpu_wl.c:418) then disable the shared-memory window / GPU device cleanly.  Installing a refusing stub instead would make those gates pass and fail later at run time.
 */
#ifndef PS5_AD_SHMKQ_H
#define PS5_AD_SHMKQ_H

#include "ps5_abi.h"

struct lkl_kimports;
struct lkl_kq_event;

/* Raw 10.60 entries (raw image offsets).  The proof of each is in docs/ps5_ad/shmkq.md. */

struct ps5_shmkq_raw {
    int (*ftruncate)(void *td, int fd, long long length);
    int (*shm_open_body)(void *td, const ps5_u64 *args);
    int (*kqueue_body)(void *td, const ps5_u64 *args);
    int (*kqueue_register)(void *kq, void *kev, void *td, int waitok);
    int (*kqueue_scan)(void *kq, int maxevents, void *ops, const void *tsp, void *keva, void *td);
    int (*fget)(void *td, int fd, void **out, int mode);
    int (*fdrop)(void *fp, void *td);
    int (*close)(void *td, int fd);
    void (*mtx_lock)(void *word, int opts, const char *file, int line);
    void (*mtx_unlock)(void *word, int opts, const char *file, int line);
    void (*wakeup)(void *chan);
    ps5_u64 kevent_copyout;             /* address of the CFI thunk handed to kqueue_scan as k_copyout */
    ps5_u64 thunk_lo;                   /* first thunk of the table the kernel range-checks k_copyout against */
    ps5_u32 thunk_n;
    ps5_u32 pad;
};

/* Fills the raw table from text + raw offsets and installs it. */
void ps5_ad_shmkq_bind(const struct ps5_bases *b);
/* Tests bind mocks here. */
void ps5_ad_shmkq_bind_raw(const struct ps5_shmkq_raw *raw);
/* The table currently bound (tests check ps5_ad_shmkq_bind() against text + raw offsets). */
void ps5_ad_shmkq_raw_get(struct ps5_shmkq_raw *out);
/* Stores the adapters into the kimports table (kern_ftruncate, shm_create, shm_file_info, kq_op).  shm_map / shm_unmap are left as they are (NULL: refused). */
void ps5_ad_shmkq_install(struct lkl_kimports *imp);

/* kimports-shaped adapters (lkl_kimports.h signatures; lki_ptr = void *, lki_ulong = unsigned long). */
int ps5_ki_kern_ftruncate(void *td, int fd, long long length);
int ps5_ki_shm_create(void *td, int *fdp);
int ps5_ki_shm_file_info(void *fp, unsigned long long *size, unsigned int *flags);
int ps5_ki_kq_op(void *td, int op, int kqfd, int fd, void *udata, struct lkl_kq_event *ready, int nready, int timeout_ms);

#define PS5_SHMKQ_EINVAL 22
#define PS5_SHMKQ_EIO    5
#define PS5_SHMKQ_ENOSYS 78

/* Counters (diagnostics; read by the host test). */
struct ps5_shmkq_stats {
    ps5_u32 refused;            /* ring lines written: requests the Sony shape cannot express / broken harvest contract */
    ps5_u32 harvest_efault;     /* kqueue_scan flushes that failed in kevent_copyout as designed (events taken from the staging array) */
};
void ps5_ad_shmkq_stats(struct ps5_shmkq_stats *out);

/* KQ1 counters: calls per LKL_KQ_* op, failures by errno class, events harvested, waits that returned empty, time inside kqueue_scan (TSC cycles). */
#define PS5_KQ_OPS 8
enum { PS5_KQ_ERR_INTR, PS5_KQ_ERR_BADF, PS5_KQ_ERR_INVAL, PS5_KQ_ERR_NOENT, PS5_KQ_ERR_FAULT, PS5_KQ_ERR_IO, PS5_KQ_ERR_OTHER, PS5_KQ_ERRS };
struct ps5_kq_stats {
    ps5_u64 ops[PS5_KQ_OPS];
    ps5_u64 errs[PS5_KQ_ERRS];
    ps5_u64 events, wait_empty, wait_cycles, wait_max_cycles;
};
void ps5_ad_shmkq_kq_stats(struct ps5_kq_stats *out);

#endif
