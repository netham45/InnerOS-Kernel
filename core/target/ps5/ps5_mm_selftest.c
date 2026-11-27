/*
 * ps5_mm_selftest.c - see ps5_mm_selftest.h.  Position independent, no libc.
 *
 * What it proves on the console (each check is one ring line on failure, one summary line always):
 *   1  the pml4 pointer at pmap+0x20 is a kernel VA and the DMAP formula resolves the page-table path that pmap_enter creates (walker, survey Q7)
 *   2  pmap_enter of one 16 KiB descriptor at a granule-aligned user VA makes four V|U PTEs at PA+k*4096, resident_count +1 (one per GROUP), the page-table pool survives
 *   3  the pmap lock word at pmap+0x18 changes while held and returns to its unowned value (4) after unlock
 *   4  per-slot edits (R / RW / RX / hole) rewrite only V,U,RW,NX of the right PTE and leave PA, accessed and software bits alone
 *   5  a granule whose slot 0 is a HOLE (V=1,U=0) and whose other slots are mapped is removed completely by one pmap_remove of the group (the fast-path leak the V=0 encoding would cause)
 *   6  after the removal resident_count is back, the PTEs read zero (or the page-table path is gone) and the descriptor can be freed
 * It never executes or reads the mapped user VA: only PTE words and counters are read.
 */
#include "ps5_mm_selftest.h"
#include "ps5_mm_adapt.h"
#include "mm_pte.h"
#include "ps5_adapt.h"
#include "ps5_ram.h"
#include "lkl_keep.h"
#include "lkl_mm.h"
#include "lkl_host.h"

extern int lkl_printf(const char *fmt, ...) LKL_HIDDEN;

#define TEST_VA   0x00003f0000000000ull     /* PML4 slot 126, far from stack/heap/text of the runtime process; verified unmapped before use */
#define PM_RES    0x50u                     /* pmap + 0x50: pm_stats.resident_count (groups) */

static unsigned checks, failed_first;

#define CHECK(c, what) \
    do { \
        checks++; \
        if (!(c)) { \
            if (!failed_first) \
                failed_first = checks; \
            lkl_printf("ps5: memself FAIL #%u %s\n", checks, what); \
        } \
    } while (0)

static ps5_u64 rd(const volatile ps5_u64 *p)
{
    return *p;
}

ps5_u32 ps5_mm_selftest(void *td, ps5_u32 proc_p_vmspace, ps5_u32 vmspace_vm_pmap)
{
    const struct ps5_mm_raw *r = ps5_mm_raw_get();
    ps5_u64 proc, vm, pmap_a;
    char *pmap;
    volatile ps5_u64 *g;
    void *desc;
    ps5_u64 res0, pa0, pte[4], before[4];
    ps5_u64 lock_before, lock_during;
    unsigned char want[4];
    unsigned acc;
    int e, i;

    checks = 0;
    failed_first = 0;
    proc = rd((const volatile ps5_u64 *)((char *)td + PS5_TD_PROC));
    if (!PS5_KPTR_OK(proc))
        return PS5_MEMSELF_NOPMAP;
    vm = rd((const volatile ps5_u64 *)(proc + proc_p_vmspace));
    if (!PS5_KPTR_OK(vm))
        return PS5_MEMSELF_NOPMAP;
    pmap_a = vm + vmspace_vm_pmap;
    pmap = (char *)(unsigned long)pmap_a;
    if (!PS5_KPTR_OK(rd((const volatile ps5_u64 *)(pmap + PS5_PMAP_PML4))))
        return PS5_MEMSELF_NOPMAP;
    lkl_printf("ps5: memself pmap=%llx pml4=%llx dmap(0)=%llx lock=%llx resident=%llu\n", pmap_a, rd((const volatile ps5_u64 *)(pmap + PS5_PMAP_PML4)),
               (ps5_u64)(unsigned long)r->dmap(0), rd((const volatile ps5_u64 *)(pmap + PS5_PMAP_LOCK_WORD)), rd((const volatile ps5_u64 *)(pmap + PM_RES)));
    if (ps5_pte_locate(pmap, TEST_VA) != 0)
        return PS5_MEMSELF_COLLIDE;
    desc = ps5_ki_page_block_alloc(4, PS5_GROUP_BYTES);
    if (desc == 0)
        return PS5_MEMSELF_ALLOC;
    pa0 = rd((const volatile ps5_u64 *)((char *)desc + 0x30));
    res0 = rd((const volatile ps5_u64 *)(pmap + PM_RES));

    /* 2: enter */
    e = ps5_mm_enter(pmap, TEST_VA, desc, PS5_ACC_R | PS5_ACC_W, 0);
    if (e != 0) {
        ps5_ki_page_block_free(desc, 4);
        return PS5_MEMSELF_ENTER;
    }
    g = ps5_pte_locate(pmap, TEST_VA);
    CHECK(g != 0, "locate after enter");                                                                                     /* 1 */
    if (g == 0) {
        (void)ps5_mm_remove(pmap, TEST_VA, TEST_VA + PS5_GROUP_BYTES);
        ps5_ki_page_block_free(desc, 4);
        return PS5_MEMSELF_CHECK | (failed_first << 8) | (checks << 16);
    }
    for (i = 0; i < 4; i++) {
        before[i] = rd(&g[i]);
        CHECK((before[i] & PS5_PTE_V) && (before[i] & PS5_PTE_U) && (before[i] & PS5_PTE_FRAME) == pa0 + (ps5_u64)i * 4096, "enter PTE V|U|PA");   /* 2 */
    }
    lkl_printf("ps5: memself PTEs after enter(R|W): %llx %llx %llx %llx\n", before[0], before[1], before[2], before[3]);
    CHECK(rd((const volatile ps5_u64 *)(pmap + PM_RES)) == res0 + 1, "resident_count +1 per group");

    /* 3: lock word */
    lock_before = rd((const volatile ps5_u64 *)(pmap + PS5_PMAP_LOCK_WORD));
    r->mtx_lock(pmap + PS5_PMAP_LOCK_WORD, 0, 0, 0);
    lock_during = rd((const volatile ps5_u64 *)(pmap + PS5_PMAP_LOCK_WORD));
    r->mtx_unlock(pmap + PS5_PMAP_LOCK_WORD, 0, 0, 0);
    lkl_printf("ps5: memself lock word before=%llx held=%llx after=%llx\n", lock_before, lock_during, rd((const volatile ps5_u64 *)(pmap + PS5_PMAP_LOCK_WORD)));
    CHECK(lock_during != lock_before && rd((const volatile ps5_u64 *)(pmap + PS5_PMAP_LOCK_WORD)) == lock_before, "pmap lock word held/unowned");   /* 3 */

    /* 4: per-slot edits */
    want[0] = PS5_ACC_R; want[1] = PS5_ACC_R | PS5_ACC_W; want[2] = PS5_ACC_R | PS5_ACC_X; want[3] = 0;
    e = ps5_pte_set(pmap, TEST_VA, 0xf, want, &acc);
    CHECK(e >= 0, "pte_set");
    for (i = 0; i < 4; i++) {
        pte[i] = rd(&g[i]);
        CHECK(ps5_pte_access(pte[i]) == want[i], "slot access");
        CHECK(((pte[i] ^ before[i]) & ~(PS5_PTE_RW | PS5_PTE_U | PS5_PTE_NX)) == 0, "only V/U/RW/NX moved");
    }
    lkl_printf("ps5: memself PTEs after R,RW,RX,hole: %llx %llx %llx %llx acc=%x\n", pte[0], pte[1], pte[2], pte[3], acc);
    CHECK(acc == 0x7, "accessible mask 0x7");                                                                                /* 4 */

    /* 5: slot 0 a hole, the rest mapped: one group remove must take everything */
    want[0] = 0; want[1] = PS5_ACC_R; want[2] = PS5_ACC_R; want[3] = PS5_ACC_R;
    e = ps5_pte_set(pmap, TEST_VA, 0xf, want, &acc);
    CHECK(e >= 0 && acc == 0xe, "slot0 hole, others R");
    e = ps5_mm_remove(pmap, TEST_VA, TEST_VA + PS5_GROUP_BYTES);
    CHECK(e == 0, "remove wrapper");                                                                                         /* 5 */

    /* 6: gone */
    CHECK(rd((const volatile ps5_u64 *)(pmap + PM_RES)) == res0, "resident_count restored");
    g = ps5_pte_locate(pmap, TEST_VA);
    CHECK(g == 0 || (rd(&g[0]) | rd(&g[1]) | rd(&g[2]) | rd(&g[3])) == 0, "PTEs cleared");                                  /* 6 */
    if (g != 0 && (rd(&g[0]) | rd(&g[1]) | rd(&g[2]) | rd(&g[3])) != 0)
        for (i = 0; i < 4; i++)
            lkl_printf("ps5: memself LEFTOVER PTE%d %llx\n", i, rd(&g[i]));
    /* 7: the same physical group entered through the SCRATCH descriptor (donated RAM has no vm_page): identical PTEs, one resident group, removal restores */
    e = ps5_ram_enter_pa(pmap, TEST_VA, pa0, PS5_ACC_R | PS5_ACC_W, 0);
    CHECK(e == 0, "scratch-descriptor enter");                                                                              /* 7 */
    g = ps5_pte_locate(pmap, TEST_VA);
    CHECK(g != 0, "locate after scratch enter");
    if (g != 0) {
        for (i = 0; i < 4; i++)
            pte[i] = rd(&g[i]);
        lkl_printf("ps5: memself scratch-descriptor PTEs: %llx %llx %llx %llx\n", pte[0], pte[1], pte[2], pte[3]);
        for (i = 0; i < 4; i++)
            CHECK(pte[i] == before[i], "scratch PTE == descriptor PTE");
        CHECK(rd((const volatile ps5_u64 *)(pmap + PM_RES)) == res0 + 1, "resident_count +1 (scratch)");
        e = ps5_mm_remove(pmap, TEST_VA, TEST_VA + PS5_GROUP_BYTES);
        CHECK(e == 0 && rd((const volatile ps5_u64 *)(pmap + PM_RES)) == res0, "scratch group removed, resident restored");
        g = ps5_pte_locate(pmap, TEST_VA);
        CHECK(g == 0 || (rd(&g[0]) | rd(&g[1]) | rd(&g[2]) | rd(&g[3])) == 0, "scratch PTEs cleared");
    }
    ps5_ki_page_block_free(desc, 4);
    lkl_printf("ps5: memself done: %u checks, first failure #%u\n", checks, failed_first);
    return failed_first ? (PS5_MEMSELF_CHECK | (failed_first << 8) | (checks << 16)) : (PS5_MEMSELF_OK | (checks << 16));
}

/* ---- the real projector ---------------------------------------------------------------------------------------------------------------------------- */

#define PROJ_VA   0x00003f0000100000ull        /* PML4 slot 126 again, away from the self-test's VA; verified unmapped first */
#define PROJ_MMID 0x5053ull

static int proj_op(const struct lkl_mm_ops *ops, struct lkl_vmproj *vp, unsigned kind, ps5_u64 va, ps5_u64 len, unsigned prot, unsigned slots, ps5_u64 frame0)
{
    struct lkl_mm_projection o;

    lkl_zero(&o, sizeof(o));
    o.kind = kind;
    o.prot = prot;
    o.reserved = slots;
    o.address = va;
    o.length = len;
    o.physical_offset = frame0 * 4096ull;
    o.mm_id = PROJ_MMID;
    return ops->project(vp, &o, 1);
}

static unsigned acc_of(ps5_u64 va, unsigned slot, void *pmap)
{
    ps5_u64 pte[4];
    unsigned acc;

    if (ps5_pte_read(pmap, va, pte, &acc) != 0)
        return 0xff;                             /* no mapping */
    return ps5_pte_access(pte[slot]);
}

ps5_u32 ps5_mm_projtest(void *td, ps5_u32 proc_p_vmspace, ps5_u32 vmspace_vm_pmap)
{
    const struct lkl_mm_ops *ops = &lkl_mm_ops;
    struct lkl_vmproj *vp;
    ps5_u64 proc, vmsp, granule = 0, pte[4];
    char *pmap = 0;
    ps5_u64 res0;
    unsigned i;
    int e;

    checks = 0;
    failed_first = 0;
    proc = rd((const volatile ps5_u64 *)((char *)td + PS5_TD_PROC));
    if (!PS5_KPTR_OK(proc) || lkl_ram_frame == 0 || lkl_ram_nframes < 8)
        return PS5_MEMSELF_NOPMAP;
    vp = lkl_mm_vmproj_create((void *)(unsigned long)proc);
    if (vp == 0)
        return PS5_MEMSELF_ALLOC;
    e = ops->attach(vp, PROJ_MMID, 1, 1, &granule);
    CHECK(e == 0 && (granule & 0xffffffffull) == 16384, "attach reports the 16 KiB granule (the 2 MiB leaf capability bit rides above it)");
    if (e != 0) {
        (void)lkl_mm_vmproj_destroy(vp);
        return PS5_MEMSELF_CHECK | (failed_first << 8) | (checks << 16);
    }
    /* the pmap the projector acts on: the process's vmspace + vm_pmap, resolved with the same offsets */
    vmsp = rd((const volatile ps5_u64 *)(proc + proc_p_vmspace));
    pmap = (char *)(unsigned long)(vmsp + vmspace_vm_pmap);
    if (!PS5_KPTR_OK(vmsp) || ps5_pte_locate(pmap, PROJ_VA) != 0) {
        (void)ops->release(vp, PROJ_MMID);
        (void)lkl_mm_vmproj_destroy(vp);
        return PS5_MEMSELF_COLLIDE;
    }
    res0 = lkl_mm_vmproj_resident(vp);

    /* 1: a granule with mixed per-slot accesses onto RAM frames 0..3 */
    e = proj_op(ops, vp, LKL_MM_PROJECT_MAP, PROJ_VA, 16384, 7, LKL_MM_SLOT_NIBBLE(1, 3, 5, 0), 0);
    CHECK(e == 0, "MAP granule 0 (R, RW, RX, hole)");
    CHECK(ps5_pte_read(pmap, PROJ_VA, pte, 0) == 0, "granule 0 present");
    for (i = 0; i < 4; i++)
        CHECK((pte[i] & PS5_PTE_FRAME) == lkl_ram_frame[i].pa, "PTE frame = LKL RAM frame (owner + slot)");
    CHECK(ps5_pte_access(pte[0]) == 1 && ps5_pte_access(pte[1]) == 3 && ps5_pte_access(pte[2]) == 5 && ps5_pte_access(pte[3]) == 0, "slot accesses R,RW,RX,hole");
    lkl_printf("ps5: memproj granule0 PTEs: %llx %llx %llx %llx resident_pages=%llu (was %llu)\n", pte[0], pte[1], pte[2], pte[3], lkl_mm_vmproj_resident(vp), res0);
    CHECK(lkl_mm_vmproj_resident(vp) == res0 + 4, "resident pages +4 (one group)");

    /* 2: uniform MAP of the next granule onto frames 4..7 */
    e = proj_op(ops, vp, LKL_MM_PROJECT_MAP, PROJ_VA + 16384, 16384, 3, 0, 4);
    CHECK(e == 0, "MAP granule 1 uniform RW");
    CHECK(acc_of(PROJ_VA + 16384, 0, pmap) == 3 && acc_of(PROJ_VA + 16384, 3, pmap) == 3, "granule 1 RW everywhere");

    /* 3: PROTECT one slot, UNMAP one slot, inside granules */
    e = proj_op(ops, vp, LKL_MM_PROJECT_PROTECT, PROJ_VA + 4096, 4096, 1, 0, 0);
    CHECK(e == 0 && acc_of(PROJ_VA, 1, pmap) == 1, "PROTECT slot 1 to R");
    CHECK(acc_of(PROJ_VA, 2, pmap) == 5, "neighbour slot unchanged");
    e = proj_op(ops, vp, LKL_MM_PROJECT_UNMAP, PROJ_VA + 16384, 4096, 0, 0, 0);
    CHECK(e == 0 && acc_of(PROJ_VA + 16384, 0, pmap) == 0 && acc_of(PROJ_VA + 16384, 1, pmap) == 3, "UNMAP slot 0 of granule 1 only");

    /* 4: refusals reach no kernel call and change nothing */
    CHECK(proj_op(ops, vp, LKL_MM_PROJECT_MAP, PROJ_VA + 4096, 16384, 3, 0, 0) == -22, "unaligned granule MAP refused");
    CHECK(proj_op(ops, vp, LKL_MM_PROJECT_MAP, PROJ_VA, 4096, 3, 0, 0) == -22, "4 KiB MAP refused");
    CHECK(proj_op(ops, vp, LKL_MM_PROJECT_MAP, PROJ_VA, 16384, 3, 0, lkl_ram_nframes) == -34, "MAP beyond RAM refused");

    /* 5: remove everything through the range operation, then the projector must see nothing left */
    e = proj_op(ops, vp, LKL_MM_PROJECT_UNMAP, PROJ_VA, 32768, 0, 0, 0);
    CHECK(e == 0, "UNMAP both granules");
    CHECK(lkl_mm_vmproj_resident(vp) == res0, "resident pages restored");
    CHECK(ps5_pte_locate(pmap, PROJ_VA) == 0 || acc_of(PROJ_VA, 0, pmap) == 0xff, "granule 0 gone");

    /* 6: release is terminal and leaves nothing */
    e = proj_op(ops, vp, LKL_MM_PROJECT_MAP, PROJ_VA, 16384, 3, 0, 0);
    CHECK(e == 0, "MAP before release");
    e = ops->release(vp, PROJ_MMID);
    CHECK(e == 0, "release");
    CHECK(ps5_pte_locate(pmap, PROJ_VA) == 0 || acc_of(PROJ_VA, 0, pmap) == 0xff, "release removed the granule");
    CHECK(lkl_mm_vmproj_destroy(vp) == 0, "destroy");
    lkl_printf("ps5: memproj done: %u checks, first failure #%u\n", checks, failed_first);
    return failed_first ? (PS5_MEMSELF_CHECK | (failed_first << 8) | (checks << 16)) : (PS5_MEMSELF_OK | (checks << 16));
}
