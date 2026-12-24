/*
 * ps5_sig_scratch.c (docs/ps5_p3/endpoint_readiness.md F1): the scratch page ps5_ad_signal's kern_sigaction needs.
 * One 16 KiB block of Sony page-allocator memory per map/unmap pair, mapped (4 KiB pages, read/write) into the CALLING thread's pmap at a fixed user address inside the (still unattached) placeholder range
 * through the core's own page tables (ps5_ownpt.h, docs/PS5_OWNED_PAGE_TABLES.md): the same mechanism the projector uses for the guest's pages, so Sony's pmap_enter never populates a slot of that pmap
 * and the 512 GiB slot stays ours.  The slot goes back to Sony's empty PML4E at unmap (ps5_own_as_trim), before anything can tear the vmspace down; the kernel alias is the DMAP address of the block.  The per-call
 * state is kept per thread (a small table keyed by the thread pointer) because the adapter's `ctx` is global and endpoint starts run concurrently.
 */
#include "ps5_ad_signal.h"
#include "ps5_fw.h"
#include "ps5_mm_adapt.h"
#include "ps5_ownpt.h"
#include "mm_pte.h"
#include "lkl_keep.h"

extern int lkl_printf(const char *fmt, ...) LKL_HIDDEN;

#define SCRATCH_UVA   0x7fffffff8000ull          /* 16 KiB aligned; +16 KiB = 0x7fffffffc000, below the 0x800000000000 copyin limit */
#define SCRATCH_PAGES 4u                         /* 4 KiB pages of the block */
#define SLOTS         256u

static struct {
    void *volatile td;                           /* owner thread, 0 = free (claimed by CAS) */
    void *desc;                                  /* the block's vm_page descriptor */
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
    ps5_u64 pa, frame[SCRATCH_PAGES];
    unsigned char acc[SCRATCH_PAGES];
    unsigned i;
    int e, state;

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
    state = ps5_own_as_slot((char *)vm + kab->vmspace_vm_pmap, SCRATCH_UVA);
    if (state != PS5_OWN_SLOT_EMPTY && state != PS5_OWN_SLOT_OURS) {   /* Sony populated the 512 GiB slot of the scratch (guest stack territory): nothing of ours may live there and the guest could never map its stack */
        lkl_printf("ps5: sig scratch refused: the PML4 slot of %llx is not empty (state %d)\n", SCRATCH_UVA, state);
        __atomic_store_n(&slot[i].td, (void *)0, __ATOMIC_RELEASE);
        return state < 0 ? -state : 16;
    }
    desc = lki->page_block_alloc(SCRATCH_PAGES, ps5_fw(PS5_FW_PS5_SIZE_GROUP));
    if (desc == 0) {
        __atomic_store_n(&slot[i].td, (void *)0, __ATOMIC_RELEASE);
        return 12;
    }
    slot[i].desc = desc;
    slot[i].pmap = (char *)vm + kab->vmspace_vm_pmap;
    pa = *(ps5_u64 *)((char *)desc + kab->vm_page_phys_addr);
    for (unsigned k = 0; k < SCRATCH_PAGES; k++) {
        frame[k] = pa + (ps5_u64)k * 4096;
        acc[k] = PS5_ACC_R | PS5_ACC_W | PS5_ACC_A;   /* nothing ages the scratch page: installed accessed, as before */
    }
    e = ps5_own_as_set(slot[i].pmap, SCRATCH_UVA, frame, acc, SCRATCH_PAGES);
    if (e != 0) {
        (void)ps5_own_as_trim(slot[i].pmap, SCRATCH_UVA);
        lki->page_block_free(desc, SCRATCH_PAGES);
        __atomic_store_n(&slot[i].td, (void *)0, __ATOMIC_RELEASE);
        return e;
    }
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
        if (__atomic_load_n(&slot[i].td, __ATOMIC_ACQUIRE) != td)
            continue;
        (void)ps5_own_as_unmap(slot[i].pmap, SCRATCH_UVA, (ps5_u64)SCRATCH_PAGES * 4096);
        (void)ps5_own_as_trim(slot[i].pmap, SCRATCH_UVA);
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
