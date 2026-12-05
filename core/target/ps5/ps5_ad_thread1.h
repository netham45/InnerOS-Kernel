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
