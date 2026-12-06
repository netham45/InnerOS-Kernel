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
#define PS5_SHMKQ_RAW_FTRUNCATE      0x514330ull   /* int (td, fd, off_t length): the syscall body 0x514480 jumps here with (td, [args], [args+8]) */
#define PS5_SHMKQ_RAW_SHM_OPEN_BODY  0x818ea0ull   /* int (td, args *): args = {path, flags, mode} at +0/+8/+0x10; kern_shm_open is inlined into it; fd -> td+0x408 */
#define PS5_SHMKQ_RAW_KQUEUE_BODY    0x3612b0ull   /* int (td, args *): args unused (kern_kqueue inlined); fd -> td+0x408 */
#define PS5_SHMKQ_RAW_KQUEUE_REGISTER 0x3608f0ull  /* int (kq, struct kevent *kev, td, int waitok): kernel-memory kev */
#define PS5_SHMKQ_RAW_KQUEUE_SCAN    0x363db0ull   /* int (kq, int maxevents, struct kevent_copyops *ops, const struct timespec *tsp, struct kevent *keva, td); count -> td+0x408 */
#define PS5_SHMKQ_RAW_FGET           0x749750ull   /* int (td, fd, struct file **out, int mode) */
#define PS5_SHMKQ_RAW_FDROP          0x749240ull   /* int (fp, td) */
#define PS5_SHMKQ_RAW_CLOSE          0x7476a0ull   /* int (td, fd) */
#define PS5_SHMKQ_RAW_MTX_LOCK       0x4eec40ull   /* void (lock word, opts, file, line) */
#define PS5_SHMKQ_RAW_MTX_UNLOCK     0x4ef1d0ull   /* void (lock word, opts, file, line) */
#define PS5_SHMKQ_RAW_WAKEUP         0xc02780ull   /* void (chan) */
#define PS5_SHMKQ_THUNK_KEVENT_COPYOUT 0x2b7900ull /* CFI thunk of kevent_copyout (0x361e50), a member of the table below */
#define PS5_SHMKQ_THUNK_TABLE        0x2b7670ull   /* first of the 0xa5 eight-byte CFI thunks the kqueue_scan flush may call */
#define PS5_SHMKQ_THUNKS             0xa5u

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

#endif
