/*
 * ps5_ad_thread1.h - package thread1 (thread lifecycle): adapters from the core's FreeBSD-11-shaped imports
 *   thread_alloc, thread_free, thread_link, kern_thr_alloc, thread_lock_flags_, thread_cow_get
 * to the Sony 10.60 entries.  Every constant below is proven in docs/ps5_ad/thread1.md (kernel_1060.bin dis ranges).
 *
 * Shape (as ps5_adapt.h): the adapters call the raw entries only through `struct ps5_thread1_raw`, which ps5_ad_thread1_bind() fills from
 * text base + raw offset and the host test fills with a scripted model of the Sony kernel.  Position independent, no libc, the only core
 * service is lkl_printf.
 */
#ifndef PS5_AD_THREAD1_H
#define PS5_AD_THREAD1_H

#include "ps5_abi.h"

/* Raw 10.60 entries (raw image offsets, text-relative; evidence per entry in docs/ps5_ad/thread1.md). */
#define PS5_TH1_RAW_THREAD_ALLOC    0xb88bb0ull   /* td *thread_alloc(int pages16k): zone item + vm_thread_new + PCB; td or NULL; UNcharged (kthread_add's allocator) */
#define PS5_TH1_RAW_THREAD_ALLOC_CHARGED 0xb88c20ull /* td *(int pages16k): the same, charged to the CURRENT process's uid (resource 10); td, NULL or (td *)-1 (charge refused) */
#define PS5_TH1_RAW_THREAD_FREE     0xb88b10ull   /* void thread_free(td): needs td_proc (td+8); uncharges proc+0x5c4's uid unless td_pflags & TDP_KTHREAD */
#define PS5_TH1_RAW_THREAD_LINK     0xb881d0ull   /* void thread_link(td, p): p's proc lock (p+0x148) held */
#define PS5_TH1_RAW_THREAD_COW_GET  0xb88d50ull   /* void thread_cow_get(newtd, td): td_ucred +0x140, td_limit +0x148, td_cowgen +0x418 */
#define PS5_TH1_RAW_THREAD_LOCK     0x4efaf0ull   /* void thread_lock_flags_(td, opts, file, line): opts/file/line are not read */
#define PS5_TH1_RAW_MAX_THREADS     0x1a9e1b8ull  /* DATA (text-relative image offset): int max_threads_per_proc, read live (image 1500, 512 at runtime) */

/* Kernel layout the adapters touch (every one proven in the doc). */
#define PS5_TH1_TD_PROC             0x8u          /* struct thread.td_proc */
#define PS5_TH1_TD_PFLAGS           0xecu         /* u32 td_pflags */
#define PS5_TH1_TDP_KTHREAD         0x200000u     /* td_pflags bit that makes thread_free skip the uncharge (set by kthread_add: or [td+0xee], 0x20) */
#define PS5_TH1_PROC_NUMTHREADS     0xb40u        /* int p_numthreads, bumped by thread_link */
#define PS5_TH1_PROC_UIDCHARGE      0x5c4u        /* u32: the uid thread_alloc_charged charges and thread_free uncharges; 0xffffffff = none yet */
#define PS5_TH1_PROC_INFO           0x578u        /* void *: per-process info object (NULL for most processes) the charge routines test */
#define PS5_TH1_INFO_TYPE           0x60u         /* u32 type word of that object (0x9fe1e0: mov eax, [rdi+0x60]) */
#define PS5_TH1_INFO_TYPE_SPECIAL   0x2000100u    /* a process with this type takes a special charge path (global 15-thread cap, kernel panic on an object-id mismatch) */
#define PS5_TH1_EPROCLIM            67            /* Sony's thread_create returns 0x43 at the max_threads_per_proc limit (0x477bee) */

struct ps5_thread1_raw {
    void *(*thread_alloc)(int pages);
    void *(*thread_alloc_charged)(int pages);
    void (*thread_free)(void *td);
    void (*thread_link)(void *td, void *p);
    void (*thread_cow_get)(void *newtd, void *td);
    void (*thread_lock_flags)(void *td, int opts, const char *file, int line);
    const volatile int *max_threads_per_proc;
};

struct ps5_thread1_stats {
    ps5_u32 kern_alloc_ok;          /* kern_thr_alloc returned 0 */
    ps5_u32 kern_proclim;           /* p_numthreads >= max_threads_per_proc (EPROCLIM, nothing called) */
    ps5_u32 kern_charge_refused;    /* Sony's charge returned -1 (EPERM) */
    ps5_u32 kern_nomem;             /* Sony returned NULL (ENOMEM) */
    ps5_u32 kern_refused;           /* the adapter refused before calling Sony (bad argument, charge/owner pairing not provable) */
    ps5_u32 free_refused;           /* thread_free refused: NULL td or NULL td_proc (the raw entry would fault) */
};

struct lkl_kimports;

void ps5_ad_thread1_set_raw(const struct ps5_thread1_raw *r);       /* tests bind scripted entries */
void ps5_ad_thread1_bind(const struct ps5_bases *b);                /* base + raw offsets */
const struct ps5_thread1_raw *ps5_ad_thread1_raw_get(void);         /* the bound entries (host test: proves the base + offset arithmetic) */
void ps5_ad_thread1_install(struct lkl_kimports *imp);              /* stores the six adapters into the kimports table */
void ps5_ad_thread1_stats(struct ps5_thread1_stats *out);

/* kimports-shaped adapters (lkl_kimports.h signatures). */
void *ps5_ki_thread_alloc(int pages);
void ps5_ki_thread_free(void *td);
void ps5_ki_thread_link(void *td, void *p);
int ps5_ki_kern_thr_alloc(void *p, int pages, void **newtd);
void ps5_ki_thread_lock_flags_(void *td, int opts, const char *file, int line);
void ps5_ki_thread_cow_get(void *newtd, void *td);

#endif
