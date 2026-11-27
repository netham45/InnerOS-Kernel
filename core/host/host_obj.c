/*
 * host_obj.c - registry of host-op allocations (sem, mutex, tls key, mem_alloc).
 *
 * LKL allocates semaphores, mutexes, TLS keys and memory through the host ops
 * and frees them itself on normal shutdown.  After DEAD, Linux code is abandoned
 * by a longjmp (lkl_host_dead) and never runs its cleanup, so those objects
 * would leak out of M_LKL for good - and RESET/unload cannot free them once
 * lkl_host_fini() has dropped the import pointers.  Every such allocation is
 * therefore linked into one registry; lkl_host_fini() reclaims whatever is still
 * registered (normal HALT: nothing; DEAD-drained: the abandoned objects) and
 * reports the real number (stats.reclaimed).
 *
 * Layout: [struct host_obj header, 32 bytes][payload]; payload alignment is
 * that of malloc(9) + 32.  The registry lock is an unregistered host mutex.
 * Reclaim runs after every LKL thread is gone, so nothing uses the objects.
 */
#include "host_internal.h"

#include "host_obj_layout.h"

static struct host_obj head;                    /* sentinel */
static void *reg_lock;                  /* non-unwinding (lkl_host_hlock): a DEAD-unwound free would leak the object */
static u32 live;
static u32 reclaimed_last;

int
host_obj_init(void)
{
    head.next = head.prev = &head;
    live = 0;
    reg_lock = lkl_host_hlock_alloc();
    return reg_lock != NULL ? 0 : LKL_ENOMEM;
}

#if LKL_CORE_TEST
/* Test blobs: remember the last FREEL freed host objects with the caller of the free.  A second free of a chunk that was not allocated again in between is a double
 * free: it is refused (the allocator would hand the live chunk to a second owner: the 14.4 K5 panic) and logged with BOTH call sites, so the earlier free is named.
 * Protected by reg_lock (every access is inside the registry critical section). */
#define FREEL 1024u
static struct { void *p; void *ra; } freel[FREEL];
static u32 freel_next;

static void
freel_hex(char *line, unsigned *n, unsigned long v)
{
    char d[17];
    unsigned m = 0;

    do {
        d[m++] = "0123456789abcdef"[v & 15];
        v >>= 4;
    } while (v != 0 && m < sizeof(d));
    while (m != 0)
        line[(*n)++] = d[--m];
}
#endif

void *
host_obj_alloc_at(unsigned long size, u32 kind, int zero, void *caller)
{
    /* audit kind: 1 + object kind (0 is a plain host_kmalloc); `caller` is whoever called the host op */
    struct host_obj *o = host_kmalloc_at(sizeof(*o) + size, zero, 1 + kind, caller);

    if (o == NULL)
        return NULL;
    o->kind = kind;
    lkl_host_hlock_lock(reg_lock);
    o->next = head.next;
    o->prev = &head;
    head.next->prev = o;
    head.next = o;
    live++;
#if LKL_CORE_TEST
    {
        u32 i;

        for (i = 0; i < FREEL; i++)
            if (freel[i].p == (void *)o)
                freel[i].p = NULL;                              /* allocated again: no longer "freed" */
    }
#endif
    lkl_host_hlock_unlock(reg_lock);
    return o + 1;
}

void
host_obj_free(void *p)
{
    struct host_obj *o;

    if (p == NULL)
        return;
    o = (struct host_obj *)p - 1;
    lkl_host_hlock_lock(reg_lock);
#if LKL_CORE_TEST
    {
        u32 i;

        for (i = 0; i < FREEL; i++)
            if (freel[i].p == (void *)o) {
                char line[120];
                unsigned n = 0, k;
                static const char pre[] = "core: host_obj DOUBLE FREE p=";
                static const char mid[] = " first free ra=";
                static const char end[] = " now ra=";

                for (k = 0; k + 1 < sizeof(pre); k++) line[n++] = pre[k];
                freel_hex(line, &n, (unsigned long)p);
                for (k = 0; k + 1 < sizeof(mid); k++) line[n++] = mid[k];
                freel_hex(line, &n, (unsigned long)freel[i].ra);
                for (k = 0; k + 1 < sizeof(end); k++) line[n++] = end[k];
                freel_hex(line, &n, (unsigned long)__builtin_return_address(0));
                line[n++] = '\n';
                lkl_host_hlock_unlock(reg_lock);
                lkl_host_log_write(line, (int)n);
                return;
            }
        freel[freel_next % FREEL].p = (void *)o;
        freel[freel_next % FREEL].ra = __builtin_return_address(0);
        freel_next++;
    }
#endif
    o->prev->next = o->next;
    o->next->prev = o->prev;
    live--;
    lkl_host_hlock_unlock(reg_lock);
    host_kfree(o);
}

u32
host_obj_live(void)
{
    return __atomic_load_n(&live, __ATOMIC_RELAXED);
}

u32
host_obj_reclaimed_last(void)
{
    return __atomic_load_n(&reclaimed_last, __ATOMIC_RELAXED);
}

/* No LKL thread runs any more.  Frees everything still registered. */
void
host_obj_reclaim(void)
{
    struct host_obj *o = head.next, *next;
    u32 n = 0;

    for (; o != &head; o = next) {
        next = o->next;
        host_kfree(o);
        n++;
    }
    head.next = head.prev = &head;
    live = 0;
    reclaimed_last = n;
    lkl_host_hlock_free(reg_lock);
    reg_lock = NULL;
}
