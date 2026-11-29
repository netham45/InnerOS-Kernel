/*
 * host_tls.c - per-thread records (td-keyed hash) and the tls_* host ops.
 *
 * Plan 2.3: "tls_*: a slot array in struct lkl_ktask, or a td-keyed hash for
 * kthreads".  One mechanism covers both: every thread that touches the host
 * layer gets a struct host_rec found by its thread pointer (curthread).  The
 * record also carries the thread's unwind target (entry frame), the LKL stack
 * override reported by thread_stack, the channel it sleeps on (for DEAD) and
 * its thread-create state.
 *
 * Concurrency.  The table is 256 insert-only singly linked chains.  A record
 * is only ever claimed/linked by the thread whose td it is (rec_acquire is
 * always called with curthread), so there is no creation race; readers
 * (rec_find, DEAD's rec walk, join) are lock-free.  A released record keeps
 * its place in the chain with td == NULL and is reused by the next thread that
 * hashes to that chain.  Records are freed only in host_rec_free_all().
 */
#include "host_internal.h"

#define REC_BUCKETS 256u

static struct host_rec *rec_tab[REC_BUCKETS];
#ifdef LKL_SMP
/*
 * Cache the last current-slot lookup in each bucket. This works for endpoints,
 * kthreads and control threads without depending on td_emuldata (which is
 * ABI-owned and not valid on arbitrary BSD threads). A hit is curthread,
 * bucket index, one record-pointer load and a td check: no list walk or lock.
 * Records stay allocated until host quiescence; a recycled record is usable
 * only by its current owner.
 */
static struct host_rec *cur_slot_cache[REC_BUCKETS];
#endif

/* tls keys */
struct lkl_tls_key {
    u32 idx;
};
static struct {
    u32 used;
    void (*dtor)(void *);
} tls_keys[HOST_TLS_KEYS];

static inline unsigned int
rec_hash(void *td)
{
    return (unsigned int)(((u64)(unsigned long)td >> 4) * 0x9E3779B97F4A7C15ull >> 56);
}

static inline struct host_rec *
rec_find_bucket(void *td, unsigned int bucket)
{
    struct host_rec *r;

    for (r = H_LOAD(&rec_tab[bucket]); r != NULL; r = r->next)
        if (H_LOAD(&r->td) == td)
            return r;
    return NULL;
}

struct host_rec *
host_rec_find(void *td)
{
    return rec_find_bucket(td, rec_hash(td));
}

#ifdef LKL_SMP
void **
host_op_thread_cur_slot(void)
{
    void *td = host_curthread();
    unsigned int bucket = rec_hash(td);
    struct host_rec *r = __atomic_load_n(&cur_slot_cache[bucket], __ATOMIC_ACQUIRE);

    if (r != NULL && __atomic_load_n(&r->td, __ATOMIC_RELAXED) == td)
        return &r->linux_current;
    r = rec_find_bucket(td, bucket);
    if (r == NULL)
        return NULL;
    __atomic_store_n(&cur_slot_cache[bucket], r, __ATOMIC_RELEASE);
    return &r->linux_current;
}
#endif

struct host_rec *
host_rec_acquire(void *td)
{
    unsigned int h = rec_hash(td);
    struct host_rec *r, *head;
    void *none;

    r = host_rec_find(td);
    if (r != NULL)
        return r;
    for (r = H_LOAD(&rec_tab[h]); r != NULL; r = r->next) {
        none = NULL;
        if (__atomic_compare_exchange_n(&r->td, &none, td, 0, __ATOMIC_SEQ_CST,
                                        __ATOMIC_SEQ_CST))
            return r;
    }
    r = host_kmalloc(sizeof(*r), 1);
    if (r == NULL)
        return NULL;
    r->td = td;
    head = H_LOAD(&rec_tab[h]);
    do {
        r->next = head;
    } while (!__atomic_compare_exchange_n(&rec_tab[h], &head, r, 0,
                                          __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST));
    return r;
}

struct host_rec *
host_rec_self(void)
{
    return host_rec_acquire(host_curthread());
}

void
host_rec_release(struct host_rec *r)
{
    unsigned int i;

    for (i = 0; i < HOST_TLS_KEYS; i++)
        __atomic_store_n(&r->tls[i], (void *)0, __ATOMIC_RELAXED);
    r->entry = NULL;
#ifdef LKL_SMP
    r->linux_current = NULL;
#endif
    r->unwind_inhibit = 0;              /* a record is reused by a later thread (same td, or the first free one): no inhibit/budget of the previous owner */
    H_STORE(&r->ctl_budget_ms, 0);
    r->wchan = NULL;
    r->stack_base = r->stack_size = 0;
    r->paint_base = r->paint_size = 0;
    H_STORE(&r->waiting, (const void *)0);
    H_STORE(&r->flags, 0);
    H_STORE(&r->td, (void *)0);
}

void
host_rec_for_each(void (*fn)(struct host_rec *, void *), void *arg)
{
    unsigned int i;
    struct host_rec *r;

    for (i = 0; i < REC_BUCKETS; i++)
        for (r = H_LOAD(&rec_tab[i]); r != NULL; r = r->next)
            fn(r, arg);
}

void
host_rec_free_all(void)
{
    unsigned int i;
    struct host_rec *r, *next;

    for (i = 0; i < REC_BUCKETS; i++) {
#ifdef LKL_SMP
        cur_slot_cache[i] = NULL;
#endif
        r = rec_tab[i];
        rec_tab[i] = NULL;
        for (; r != NULL; r = next) {
            next = r->next;
            host_kfree(r);
        }
    }
    for (i = 0; i < HOST_TLS_KEYS; i++)
        tls_keys[i].used = 0;
}

/* pthread semantics: call destructors of non-NULL values, a few rounds. */
void
host_tls_thread_exit(struct host_rec *r)
{
    unsigned int round, i;
    int again;

    for (round = 0; round < 4; round++) {
        again = 0;
        for (i = 0; i < HOST_TLS_KEYS; i++) {
            void *v = __atomic_load_n(&r->tls[i], __ATOMIC_RELAXED);
            void (*dtor)(void *);

            if (v == NULL || !H_LOAD(&tls_keys[i].used))
                continue;
            dtor = tls_keys[i].dtor;
            __atomic_store_n(&r->tls[i], (void *)0, __ATOMIC_RELAXED);
            if (dtor != NULL) {
                dtor(v);
                again = 1;
            }
        }
        if (!again)
            break;
    }
}

void
lkl_host_thread_forget(void)
{
    struct host_rec *r = host_cold() ? NULL : host_rec_find(host_curthread());

    if (r == NULL)
        return;
    host_tls_thread_exit(r);
    host_rec_release(r);
}

void
lkl_host_thread_forget_dead(void *td)
{
    struct host_rec *r = td != NULL ? host_rec_find(td) : NULL;

    if (r != NULL)
        host_rec_release(r);
}

void
lkl_host_stack_set(unsigned long base, unsigned long size)
{
    struct host_rec *r = host_cold() ? NULL : host_rec_self();

    if (r == NULL)
        return;
    r->stack_base = base;
    r->stack_size = base ? size : 0;
}

/* ---- tls host ops ------------------------------------------------------------- */

struct lkl_tls_key *
host_op_tls_alloc(void (*destructor)(void *))
{
    struct lkl_tls_key *k;
    u32 i, zero;

    for (i = 0; i < HOST_TLS_KEYS; i++) {
        zero = 0;
        if (h_cas32(&tls_keys[i].used, &zero, 2)) {   /* 2 = being set up */
            k = host_obj_alloc(sizeof(*k), HOST_OBJ_TLSKEY, 0);
            if (k == NULL) {
                H_STORE(&tls_keys[i].used, 0);
                return NULL;
            }
            k->idx = i;
            tls_keys[i].dtor = destructor;
            H_STORE(&tls_keys[i].used, 1);
            return k;
        }
    }
    return NULL;
}

static void
clear_slot(struct host_rec *r, void *arg)
{
    __atomic_store_n(&r->tls[(u32)(unsigned long)arg], (void *)0, __ATOMIC_RELAXED);
}

void
host_op_tls_free(struct lkl_tls_key *key)
{
    u32 idx = key->idx;

    if (idx >= HOST_TLS_KEYS)
        return;
    H_STORE(&tls_keys[idx].used, 0);
    host_rec_for_each(clear_slot, (void *)(unsigned long)idx);
    host_obj_free(key);
}

int
host_op_tls_set(struct lkl_tls_key *key, void *data)
{
    struct host_rec *r;

    if (key == NULL || key->idx >= HOST_TLS_KEYS)
        return -1;
    r = host_rec_self();
    if (r == NULL)
        return -1;
    __atomic_store_n(&r->tls[key->idx], data, __ATOMIC_RELAXED);
    return 0;
}

void *
host_op_tls_get(struct lkl_tls_key *key)
{
    struct host_rec *r;

    if (key == NULL || key->idx >= HOST_TLS_KEYS)
        return NULL;
    r = host_rec_find(host_curthread());
    return r != NULL ? __atomic_load_n(&r->tls[key->idx], __ATOMIC_RELAXED) : NULL;
}

