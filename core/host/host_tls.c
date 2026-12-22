/*
 * host_tls.c - per-thread records and the tls_* host ops.
 *
 * These records stay allocated until host quiescence. DEAD walks the
 * td-keyed hash; a stopped thread's record can be recycled after its last
 * LKL action. The native current lookup bypasses the hash entirely.
 */
#include "host_internal.h"

#define REC_BUCKETS 256u

static struct host_rec *rec_tab[REC_BUCKETS];
#if defined(LKL_SMP) && defined(LKL_CURRENT_DIAG) && LKL_CURRENT_DIAG
/*
 * The supported amd64 FreeBSD 11/14 and PS5 native thread pointers are
 * canonical 48-bit addresses. All 48 address bits are indexed, including
 * the low bits (no assumption about struct thread alignment). Each level
 * consumes 12 bits; nodes are published once and freed only at host fini.
 */
#define SLOT_BITS 12U
#define SLOT_WIDTH (1U << SLOT_BITS)
#define SLOT_INDEX(address, shift) (((address) >> (shift)) & (SLOT_WIDTH - 1))
struct slot_node {
    void *entry[SLOT_WIDTH];
};
static struct slot_node cur_slot_root;

/* Only three dependent node loads; the leaf holds a stable current slot. */
static inline struct lkl_td_rec **
cur_slot_lookup(void *td)
{
    unsigned long address = (unsigned long)td;
    struct slot_node *node;

    node = __atomic_load_n(&cur_slot_root.entry[SLOT_INDEX(address, 36)],
                           __ATOMIC_ACQUIRE);
    if (node == NULL)
        return NULL;
    node = __atomic_load_n(&node->entry[SLOT_INDEX(address, 24)],
                           __ATOMIC_ACQUIRE);
    if (node == NULL)
        return NULL;
    node = __atomic_load_n(&node->entry[SLOT_INDEX(address, 12)],
                           __ATOMIC_ACQUIRE);
    if (node == NULL)
        return NULL;
    return (struct lkl_td_rec **)&node->entry[SLOT_INDEX(address, 0)];
}

/* Slow first use: publish each missing node once, never reclaim until fini. */
static struct lkl_td_rec **
cur_slot_acquire(void *td)
{
    unsigned long address = (unsigned long)td;
    struct slot_node *node = &cur_slot_root;
    unsigned int shift;

    for (shift = 36; shift != 0; shift -= SLOT_BITS) {
        void **entry = &node->entry[SLOT_INDEX(address, shift)];
        struct slot_node *child = __atomic_load_n(entry, __ATOMIC_ACQUIRE);

        if (child == NULL) {
            struct slot_node *fresh = host_kmalloc(sizeof(*fresh), 1);
            void *empty = NULL;

            if (fresh == NULL)
                return NULL;
            if (!__atomic_compare_exchange_n(entry, &empty, fresh, 0,
                                             __ATOMIC_RELEASE, __ATOMIC_ACQUIRE)) {
                host_kfree(fresh);
                child = empty;
            } else
                child = fresh;
        }
        node = child;
    }
    return (struct lkl_td_rec **)&node->entry[SLOT_INDEX(address, 0)];
}

static void
cur_slot_free(struct slot_node *node, unsigned int level)
{
    unsigned int i;

    if (level) {
        for (i = 0; i < SLOT_WIDTH; i++) {
            struct slot_node *child = node->entry[i];

            if (child != NULL)
                cur_slot_free(child, level - 1);
        }
    }
    if (node != &cur_slot_root)
        host_kfree(node);
}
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

static inline u32
rec_native_tid(void *td)
{
    return *(const u32 *)((const char *)td + host_kabi->thread_td_tid);
}

static inline struct host_rec *
rec_find_bucket(void *td, u32 tid, unsigned int bucket)
{
    struct host_rec *r;

    for (r = H_LOAD(&rec_tab[bucket]); r != NULL; r = r->next)
        if (H_LOAD(&r->td) == td && H_LOAD(&r->tid) == tid)
            return r;
    return NULL;
}

struct host_rec *
host_rec_find(void *td)
{
    return rec_find_bucket(td, rec_native_tid(td), rec_hash(td));
}

struct host_rec *
host_rec_find_kthread(void *td)
{
    struct host_rec *r;

    for (r = H_LOAD(&rec_tab[rec_hash(td)]); r != NULL; r = r->next)
        if (H_LOAD(&r->td) == td && (H_LOAD(&r->flags) & HOST_REC_KTHREAD))
            return r;
    return NULL;
}
/* Resolve a published identity without dereferencing the foreign td.
 * The caller must still pin that tid with tdfind before native reads. */
u32
host_rec_tid_for_td(void *td)
{
    struct host_rec *r;

    for (r = H_LOAD(&rec_tab[rec_hash(td)]); r != NULL; r = r->next)
        if (H_LOAD(&r->td) == td)
            return H_LOAD(&r->tid);
    return 0;
}

#if defined(LKL_SMP) && defined(LKL_CURRENT_DIAG) && LKL_CURRENT_DIAG
struct lkl_td_rec *
host_op_thread_cur_record(void)
{
    struct lkl_td_rec **leaf = cur_slot_lookup(host_curthread());

    return leaf ? __atomic_load_n(leaf, __ATOMIC_ACQUIRE) : NULL;
}
#endif

/* Only one of the process reaper and a replacement native thread may
 * retire the old lifetime. Keep the td reserved until cleanup finishes. */
static void
rec_reap(struct host_rec *r, u32 tid)
{
    if (h_cas32(&r->tid, &tid, 0))
        host_rec_release(r);
}

struct host_rec *
host_rec_self(void)
{
    /* A sibling can leave before its process is reaped. Its old record
     * must not become the record of whoever reuses that native td. */
    void *td = host_curthread();
    u32 tid = rec_native_tid(td);
    unsigned int h = rec_hash(td);
    struct host_rec *r, *head;
    void *none;
#if defined(LKL_SMP) && defined(LKL_CURRENT_DIAG) && LKL_CURRENT_DIAG
    struct lkl_td_rec **slot;
#endif

    for (r = H_LOAD(&rec_tab[h]); r != NULL; r = r->next) {
        u32 old_tid = H_LOAD(&r->tid);

        /* Read identity before td: another bucket user may reuse r. */
        if (old_tid == 0 || H_LOAD(&r->td) != td)
            continue;
        if (old_tid == tid)
            return r;
        rec_reap(r, old_tid);
    }
#if defined(LKL_SMP) && defined(LKL_CURRENT_DIAG) && LKL_CURRENT_DIAG
    slot = cur_slot_acquire(td);
    if (slot == NULL)
        return NULL;
#endif
    for (r = H_LOAD(&rec_tab[h]); r != NULL; r = r->next) {
        none = NULL;
        if (__atomic_compare_exchange_n(&r->td, &none, td, 0, __ATOMIC_SEQ_CST,
                                        __ATOMIC_SEQ_CST)) {
#if defined(LKL_SMP) && defined(LKL_CURRENT_DIAG) && LKL_CURRENT_DIAG
            r->current_leaf = slot;
#endif
            H_STORE(&r->tid, tid);
            return r;
        }
    }
    r = host_kmalloc(sizeof(*r), 1);
    if (r == NULL)
        return NULL;
    r->td = td;
    r->tid = tid;
#if defined(LKL_SMP) && defined(LKL_CURRENT_DIAG) && LKL_CURRENT_DIAG
    r->current_leaf = slot;
#endif
    head = H_LOAD(&rec_tab[h]);
    do {
        r->next = head;
    } while (!__atomic_compare_exchange_n(&rec_tab[h], &head, r, 0,
                                          __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST));
    return r;
}

#if HOST_CURRENT_PS5_DIAG
void
host_current_audit(void *td, struct lkl_td_rec *expected,
                   const char *stage, int allow_empty)
{
    extern int lkl_printf(const char *, ...);
    void *observed = __atomic_load_n(host_td_emuldata(td), __ATOMIC_RELAXED);

    if (observed != expected && (observed != NULL || !allow_empty))
        lkl_printf("ps5: native current %s td=%p emuldata=%p expected=%p\n",
                   stage, td, observed, (void *)expected);
}
#endif

#ifdef LKL_SMP
int
lkl_host_endpoint_current(struct lkl_td_rec *rec)
{
    struct host_rec *r = host_rec_self();

    if (r == NULL)
        return LKL_ENOMEM;
    host_current_audit(r->td, rec, "endpoint-bind", 0);
    r->endpoint_current = rec;
    host_current_shadow_set(r, rec);
    return 0;
}
#endif

void
host_rec_release(struct host_rec *r)
{
    unsigned int i;

    host_wd_release(r);                 /* first: a record must not stay linked into a wait bucket's armed list when it is recycled */
    for (i = 0; i < HOST_TLS_KEYS; i++)
        __atomic_store_n(&r->tls[i], (void *)0, __ATOMIC_RELAXED);
    r->entry = NULL;
#ifdef LKL_SMP
    r->current.ti = NULL;
#if defined(LKL_CURRENT_DIAG) && LKL_CURRENT_DIAG
    {
        /* Do not withdraw a mapping already published by a newer td lifetime. */
        struct lkl_td_rec *rec = r->endpoint_current ? r->endpoint_current : &r->current;

        __atomic_compare_exchange_n(r->current_leaf, &rec, NULL, 0,
                                    __ATOMIC_RELEASE, __ATOMIC_RELAXED);
    }
    r->current.lookups = 0;
#endif
    r->endpoint_current = NULL;
#endif
    r->unwind_inhibit = 0;              /* a record is reused by a later thread (same td, or the first free one): no inhibit/budget of the previous owner */
    H_STORE(&r->ctl_budget_ms, 0);
    H_STORE(&r->wchan, NULL);
    H_STORE(&r->wd_tsc, 0);             /* a released record is never "asleep": the watchdog reads these atomically and re-validates under the bucket */
    H_STORE(&r->wd_grant_tsc, 0);
    H_STORE(&r->wd_rep_tsc, 0);
    H_STORE(&r->wd_rep_level, 0);
    H_STORE(&r->wd_confirm, 0);
    r->stack_base = r->stack_size = 0;
    r->paint_base = r->paint_size = 0;
    H_STORE(&r->waiting, (const void *)0);
    H_STORE(&r->flags, 0);
    H_STORE(&r->tid, 0);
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

/* Walk at most max_records records starting at position (bucket, skip) - skip is the chain index inside the bucket - with a persistent position: both are advanced to the first
 * record NOT visited.  New records are linked at the head of a chain and never unlinked, so resuming at an index can only revisit a record, never skip one.  One call covers the table
 * at most once (a call that comes full circle stops).  wraps counts the times the walk passed the end of the table.  Returns the records visited. */
u32
host_rec_walk(u32 *bucket, u32 *skip, u32 max_records, void (*fn)(struct host_rec *, void *), void *arg, u32 *wraps)
{
    u32 b = *bucket % REC_BUCKETS, sk = *skip, visited = 0, advanced = 0;

    for (;;) {
        struct host_rec *r = H_LOAD(&rec_tab[b]);
        u32 idx = 0;

        for (; r != NULL; r = r->next, idx++) {
            if (idx < sk)
                continue;
            if (visited >= max_records) {
                *bucket = b;
                *skip = idx;
                return visited;
            }
            fn(r, arg);
            visited++;
        }
        sk = 0;
        if (++b == REC_BUCKETS) {
            b = 0;
            (*wraps)++;
        }
        if (++advanced >= REC_BUCKETS)
            break;
    }
    *bucket = b;
    *skip = 0;
    return visited;
}

void
host_rec_free_all(void)
{
    unsigned int i;
    struct host_rec *r, *next;

#if defined(LKL_SMP) && defined(LKL_CURRENT_DIAG) && LKL_CURRENT_DIAG
    cur_slot_free(&cur_slot_root, 3);
    for (i = 0; i < SLOT_WIDTH; i++)
        cur_slot_root.entry[i] = NULL;
#endif
    for (i = 0; i < REC_BUCKETS; i++) {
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
#ifdef LKL_SMP
    struct lkl_td_rec *rec;
    void **field, *saved;
#endif

    if (r == NULL)
        return;
#ifdef LKL_SMP
    /* A binding destructor may enter Linux. Borrow a record when the
     * caller's native field does not already hold our record. */
    rec = r->endpoint_current ? r->endpoint_current : &r->current;
    field = host_td_emuldata(r->td);
    saved = *field;
    if (r->endpoint_current)
        host_current_audit(r->td, rec, "endpoint-exit", 0);
    if (saved != rec)
        *field = rec;
    host_current_shadow_set(r, rec);
#endif
    host_tls_thread_exit(r);
#ifdef LKL_SMP
    rec->ti = NULL;
    if (saved != rec)
        *field = saved;
#endif
    host_rec_release(r);
}

void
lkl_host_thread_forget_dead(void *td, lkl_u32 tid)
{
    struct host_rec *r = td != NULL && tid != 0
                          ? rec_find_bucket(td, tid, rec_hash(td)) : NULL;

    if (r != NULL && !(H_LOAD(&r->flags) & HOST_REC_KTHREAD))
        rec_reap(r, tid);
}

void
lkl_host_stack_set(unsigned long base, unsigned long size)
{
    struct host_rec *r = host_cold() ? NULL : host_rec_self();

    if (r == NULL)
        return;
    r->stack_base = base ? base : r->home_base;
    r->stack_size = base ? size : r->home_size;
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

