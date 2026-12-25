/* host_ops_decl.h - the host_op_* entry points (one per lkl_host_operations slot). */
#ifndef LKL_HOST_OPS_DECL_H
#define LKL_HOST_OPS_DECL_H

#include "host_internal.h"

void host_op_print(const char *str, int len);
void host_op_panic(void);

struct lkl_sem *host_op_sem_alloc(int count);
void host_op_sem_free(struct lkl_sem *sem);
void host_op_sem_up(struct lkl_sem *sem);
void host_op_sem_down(struct lkl_sem *sem);
#if LKL_TARGET_PF
void host_op_pf_sem_bind(struct lkl_sem *, unsigned long long *);
#endif
void host_op_sem_down_cleanup(struct lkl_sem *sem, void (*cancel)(void));
#ifdef LKL_SMP
int host_op_sem_down_carrier(struct lkl_sem *sem, enum lkl_carrier_wait mode);
#endif

struct lkl_mutex *host_op_mutex_alloc(int mode);
void host_op_mutex_free(struct lkl_mutex *m);
void host_op_mutex_lock(struct lkl_mutex *m);
void host_op_mutex_unlock(struct lkl_mutex *m);
#ifdef LKL_SMP
int host_op_mutex_trylock(struct lkl_mutex *m);
#endif

lkl_thread_t host_op_thread_create(void (*f)(void *), void *arg);       /* a thread of the core, on its native stack */
lkl_thread_t host_op_thread_create_on(void (*f)(void *), void *arg, struct lkl_task_stack *stack);      /* a kernel thread of Linux, on the stack Linux allocated for it */
void host_op_thread_detach(void);
void host_op_thread_exit(void);
int host_op_thread_join(lkl_thread_t tid);
lkl_thread_t host_op_thread_self(void);
int host_op_thread_equal(lkl_thread_t a, lkl_thread_t b);
void *host_op_thread_stack(unsigned long *size);
#if defined(LKL_SMP) && defined(LKL_CURRENT_DIAG) && LKL_CURRENT_DIAG
struct lkl_td_rec *host_op_thread_cur_record(void);
#endif

struct lkl_tls_key *host_op_tls_alloc(void (*destructor)(void *));
void host_op_tls_free(struct lkl_tls_key *key);
int host_op_tls_set(struct lkl_tls_key *key, void *data);
void *host_op_tls_get(struct lkl_tls_key *key);

void *host_op_mem_alloc(unsigned long size);
void host_op_mem_free(void *p);
unsigned long long host_op_time(void);
unsigned long long host_op_wall_time(void);
void host_op_set_wall_time(unsigned long long ns);
int host_op_random_bytes(void *buf, unsigned long len);
unsigned long host_op_dirty_cap(unsigned long bytes);
unsigned int host_op_xstate_size(void);

void *host_op_timer_alloc(void (*fn)(void));
int host_op_timer_set_oneshot(void *timer, unsigned long delta);
void host_op_timer_free(void *timer);

void host_op_jmp_buf_set(struct lkl_jmp_buf *jmpb, void (*f)(void));
void host_op_jmp_buf_longjmp(struct lkl_jmp_buf *jmpb, int val);

int host_op_munmap(void *addr, unsigned long size);
int host_op_munmap_lazy(void *addr, unsigned long size);
void host_op_tlb_flush_kernel(unsigned long start, unsigned long end);
void host_op_shmem_init(unsigned long size);
void *host_op_shmem_mmap(void *addr, unsigned long pg_off, unsigned long size, enum lkl_prot prot);

#endif
