/*
 * ps5_sig_scratch.c (docs/ps5_p3/endpoint_readiness.md F1): the scratch page ps5_ad_signal's kern_sigaction needs.
 * One wired 16 KiB group per map/unmap pair, mapped with the projector's own pmap_enter wrapper into the CALLING thread's pmap at a fixed user address inside
 * the (still unattached) placeholder range, read/write; the kernel alias is the DMAP address of the group.  The per-call state is kept per thread (a small
 * table keyed by the thread pointer) because the adapter's `ctx` is global and endpoint starts run concurrently.
 */
#include "ps5_ad_signal.h"
#include "ps5_fw.h"
#include "ps5_mm_adapt.h"
#include "lkl_keep.h"
#ifdef LKL_SMP
#include "ps5_ptpool.h"
#endif

#define SCRATCH_UVA   0x7fffffff8000ull          /* 16 KiB aligned; +16 KiB = 0x7fffffffc000, below the 0x800000000000 copyin limit */
#define SCRATCH_PAGES 4u                         /* 4 KiB pages of one Sony group */
#define SLOTS         256u

static struct {
    void *volatile td;                           /* owner thread, 0 = free (claimed by CAS) */
    void *desc;                                  /* the group's vm_page descriptor */
    void *pmap;
} slot[SLOTS];

static void *curthread(void)
{
    void *td;

    __asm__ volatile("movq %%gs:0, %0" : "=r"(td));
    return td;
}

static int sc_map(void *ctx, void **kva, ps5_u64 *uva)
{
    void *td = curthread(), *proc, *vm, *desc, *want = 0;
    ps5_u64 pa;
    unsigned i;
    int e;

    (void)ctx;
    proc = *(void **)((char *)td + kab->thread_td_proc);
    vm = *(void **)((char *)proc + kab->proc_p_vmspace);
    for (i = 0; i < SLOTS; i++)
        if (__atomic_compare_exchange_n(&slot[i].td, &want, td, 0, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED))
            break;
        else
            want = 0;
    if (i == SLOTS)
        return 12;                               /* ENOMEM: 256 sigaction calls in flight at once cannot happen */
    desc = lki->page_block_alloc(SCRATCH_PAGES, ps5_fw(PS5_FW_PS5_SIZE_GROUP));
    if (desc == 0) {
        __atomic_store_n(&slot[i].td, (void *)0, __ATOMIC_RELEASE);
        return 12;
    }
    slot[i].desc = desc;
    slot[i].pmap = (char *)vm + kab->vmspace_vm_pmap;
#ifdef LKL_SMP
    /* A new endpoint pmap can be building on each token. Its fixed
     * scratch VA is used only during that process's native startup. */
    ps5_u32 need = ps5_pt_need(slot[i].pmap, SCRATCH_UVA, ps5_fw(PS5_FW_PS5_SIZE_GROUP), 0);

    e = ps5_ptpool_claim(need);
    if (!e) {
        e = ps5_mm_enter(slot[i].pmap, SCRATCH_UVA, desc, 3 /* R|W */, 0);
        ps5_ptpool_drop(need);
    }
#else
    e = ps5_mm_enter(slot[i].pmap, SCRATCH_UVA, desc, 3 /* R|W */, 0);
#endif
    if (e != 0) {
        lki->page_block_free(desc, SCRATCH_PAGES);
        __atomic_store_n(&slot[i].td, (void *)0, __ATOMIC_RELEASE);
        return e;
    }
    pa = *(ps5_u64 *)((char *)desc + kab->vm_page_phys_addr);
    *kva = ps5_mm_raw_get()->dmap(pa);
    *uva = SCRATCH_UVA;
    return 0;
}

static void sc_unmap(void *ctx)
{
    void *td = curthread();
    unsigned i;

    (void)ctx;
    for (i = 0; i < SLOTS; i++) {
#ifdef LKL_SMP
        if (__atomic_load_n(&slot[i].td, __ATOMIC_ACQUIRE) != td)
#else
        if (slot[i].td != td)
#endif
            continue;
        (void)ps5_mm_remove(slot[i].pmap, SCRATCH_UVA, SCRATCH_UVA + ps5_fw(PS5_FW_PS5_SIZE_GROUP));
        lki->page_block_free(slot[i].desc, SCRATCH_PAGES);
        __atomic_store_n(&slot[i].td, (void *)0, __ATOMIC_RELEASE);
        return;
    }
}

/* ps5_tables.c, right after ps5_ad_signal_bind(b, 0). */
void ps5_sig_scratch_install(void)
{
    static const struct ps5_sig_scratch s = { sc_map, sc_unmap, 0 };

    ps5_ad_signal_set_scratch(&s);
}
