/*
 * ps5_host_layer_host.c - the REAL host layer (core/host) running its BOOT-path memory code over the REAL PS5 adapters (core/target/ps5/ps5_adapt.c) over a
 * scripted model of the Sony 10.60 allocator and pmap (docs/PS5_FIRST_CORE_RUN.md Q1-Q6).  tests/core_host_ops_host.py --target ps5 checks the host layer against a
 * granule-checking mock of the FreeBSD-shaped imports; tests/ps5_adapt_host.c checks the adapters alone; this checks that the two fit each other: every call the
 * host layer makes (RAM ladder, 1 MiB chunks, headroom probe, release, kernel stacks) must be one the adapters can express in the Sony shape, and the Sony model
 * (16 KiB-unit counts, 0x78-byte descriptors with the physical address at +0x30, whole-group qenter/qremove at 16 KiB-aligned VAs, wire counts, never-sleeping
 * allocator) must see no contract violation.  The pages are real (a memfd), so what the host layer writes through the mapped RAM is read back through the descriptors.
 *
 * Build/run: python3 tests/ps5_host_layer_host.py
 */
#define _GNU_SOURCE
#include <errno.h>
#include <pthread.h>
#include <sched.h>
#include <setjmp.h>
#include <signal.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#include "lkl_host.h"
#include "ps5_adapt.h"
#include "ps5_fw_golden.h"

static int g_checks, g_fail;
#define CHECK(cond) do { g_checks++; if (!(cond)) { g_fail++; fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); } } while (0)

static void sleep_ms(int ms) { usleep((useconds_t)ms * 1000); }
static long long now_ns(void)
{
    struct timespec ts;

    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000000000ll + ts.tv_nsec;
}

#include "core_host_mock.h"

/* ---- the Sony model ---- */
#define SG        16384ull
#define NGROUPS   (1u << 15)            /* 512 MiB of physical space: the RAM (64 MiB), the 128 MiB headroom probe and the stacks fit with room to spare */
#define S_PA_BASE SG                    /* group g lives at pa S_PA_BASE + g * SG (pa 0 stays unused) */
static unsigned char *sdesc;
static size_t sdesc_stride;
static size_t desc_flags, desc_phys_addr, desc_wire_count;
static unsigned req_wired, req_nobusy, memattr_wb, pcatch;
static unsigned char sused[NGROUPS];
static long s_live, s_allocated, s_limit = -1;
static int s_violations, s_alloc_calls, s_zero_calls, s_free_calls, s_qenter_calls, s_qremove_calls, s_sleep_calls, s_mapped_groups;
static int s_sleep_pri_bad;

static unsigned s_index(void *m) { return (unsigned)(((unsigned char *)m - sdesc) / sdesc_stride); }
static unsigned long long s_pa(unsigned g) { return S_PA_BASE + (unsigned long long)g * SG; }

static void *s_alloc(void *obj, ps5_u64 pindex, int req, ps5_u64 npages, ps5_u64 low, ps5_u64 high, ps5_u64 align, ps5_u64 boundary, int memattr)
{
    unsigned g, i, step;

    (void)pindex;
    s_alloc_calls++;
    if (obj != NULL || (req & req_wired) == 0 || (req & req_nobusy) == 0 || (req & 3) != 0 ||
        low != 0 || high != ~0ull || boundary != 0 || memattr != (int)memattr_wb)
        s_violations++;
    if (align < SG || (align & (align - 1)) || npages == 0)
        s_violations++;
    if (s_limit >= 0 && s_allocated + (long)npages > s_limit)
        return NULL;                                    /* never sleeps: NULL */
    step = (unsigned)(align / SG);
    for (g = 0; g + npages <= NGROUPS; g += step) {
        for (i = 0; i < npages && !sused[g + i]; i++)
            ;
        if (i == npages)
            break;
    }
    if (g + npages > NGROUPS)
        return NULL;
    for (i = 0; i < npages; i++) {
        unsigned char *d = sdesc + (g + i) * sdesc_stride;

        memset(d, 0xA5, sdesc_stride);
        *(unsigned long long *)(d + desc_phys_addr) = s_pa(g + i);
        *(unsigned *)(d + desc_wire_count) = 1;         /* wired */
        *(unsigned short *)(d + desc_flags) = 0;
        sused[g + i] = 1;
    }
    s_allocated += (long)npages;
    s_live += (long)npages;
    if (ftruncate(memfd, (off_t)(s_pa(g + (unsigned)npages) + SG)))
        abort();
    return sdesc + g * sdesc_stride;
}
static void s_zero(void *m)
{
    static unsigned char z[SG];

    s_zero_calls++;
    if (pwrite(memfd, z, SG, (off_t)s_pa(s_index(m))) != (ssize_t)SG)
        abort();
}
static int s_unwire(void *m, ps5_u32 q)
{
    unsigned *w = (unsigned *)((char *)m + desc_wire_count);

    if (q != 0xff || *w != 1)
        s_violations++;
    *w = 0;
    return 1;
}
static void s_free(void *m)
{
    unsigned g = s_index(m);

    s_free_calls++;
    if (*(unsigned *)((char *)m + desc_wire_count) != 0 || !sused[g])
        s_violations++;                                 /* freed while wired, or twice */
    sused[g] = 0;
    s_live--;
}
static void s_qenter(ps5_u64 va, void **groups, int count)
{
    int i;

    s_qenter_calls++;
    if ((va & (SG - 1)) != 0 || count <= 0 || count > 32)
        s_violations++;
    for (i = 0; i < count; i++) {
        unsigned g = s_index(groups[i]);

        if (!sused[g]) {
            s_violations++;
            continue;
        }
        if (mmap((void *)(uintptr_t)(va + (unsigned long long)i * SG), SG, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED, memfd, (off_t)s_pa(g)) == MAP_FAILED)
            abort();
        s_mapped_groups++;
    }
}
static void s_qremove(ps5_u64 va, int count)
{
    s_qremove_calls++;
    if ((va & (SG - 1)) != 0 || count <= 0)
        s_violations++;
    if (mmap((void *)(uintptr_t)va, (size_t)count * SG, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED | MAP_NORESERVE, -1, 0) == MAP_FAILED)
        abort();
    s_mapped_groups -= count;
}
static void *s_phys_to_vm_page(unsigned long long pa)
{
    if (pa < S_PA_BASE || pa >= S_PA_BASE + (unsigned long long)NGROUPS * SG)
        return NULL;
    return sdesc + ((pa - S_PA_BASE) / SG) * sdesc_stride; /* each 4 KiB page of a group has one descriptor */
}
static int s_sleep(const void *chan, void *lock, int pri, const char *w, long long sbt, long long pr, int flags)
{
    (void)chan; (void)lock; (void)w; (void)pr; (void)flags;
    s_sleep_calls++;
    if (pri != (int)pcatch)
        s_sleep_pri_bad++;
    usleep((useconds_t)((sbt * 1000000ll) >> 32 ? (sbt * 1000000ll) >> 32 : 1));
    return 35;
}

static void bind_sony(void)
{
    struct ps5_raw r = { s_alloc, s_unwire, s_free, s_zero, s_qenter, s_qremove, s_sleep };

    ps5_adapt_bind(&r);
    ki.page_block_alloc = ps5_ki_page_block_alloc;
    ki.page_block_free = ps5_ki_page_block_free;
    ki.PHYS_TO_VM_PAGE = s_phys_to_vm_page;
    ki.pmap_qenter = ps5_ki_pmap_qenter;
    ki.pmap_qremove = ps5_ki_pmap_qremove;
    ki.pause_sbt = ps5_ki_pause_sbt;
    kabi.vm_page_phys_addr = desc_phys_addr;
}

static struct lkl_host_operations *ops = &lkl_core_host_ops;

int main(void)
{
    struct lkl_host_cfg cfg = { 0, 0, 0, 0 };
    struct lkl_host_stack st;
    const unsigned long ram = 64ul << 20;
    long live0;
    void *base;
    unsigned long i;

    if (ps5_fw_bind_golden()) {
        fprintf(stderr, "cannot bind golden firmware table\n");
        return 1;
    }
    sdesc_stride = (size_t)ps5_fw(PS5_FW_KABI_SIZE_VM_PAGE);
    desc_flags = (size_t)ps5_fw(PS5_FW_PS5_OFF_VM_PAGE_FLAGS);
    desc_phys_addr = (size_t)ps5_fw(PS5_FW_KABI_OFFSET_VM_PAGE_PHYS_ADDR);
    desc_wire_count = (size_t)ps5_fw(PS5_FW_LOADER_VM_PAGE_WIRED);
    req_wired = (unsigned)ps5_fw(PS5_FW_PS5_CONST_VM_ALLOC_WIRED);
    req_nobusy = (unsigned)ps5_fw(PS5_FW_PS5_CONST_VM_ALLOC_NOBUSY);
    memattr_wb = (unsigned)ps5_fw(PS5_FW_PS5_CONST_MEMATTR_WB);
    pcatch = (unsigned)ps5_fw(PS5_FW_PS5_CONST_PCATCH);
    sdesc = calloc(NGROUPS, sdesc_stride);
    if (!sdesc)
        return 1;
    setup_mock();
    bind_sony();
    CHECK(lkl_host_init(&ki, &kabi, &cfg) == 0);
    CHECK(s_violations == 0);

    /* BOOT's reservation: the RAM in 1 MiB chunks, then the headroom probe (128 MiB), then the KVA window */
    live0 = s_live;
    CHECK(lkl_host_ram_reserve(ram) == 0);
    CHECK(s_live == live0 + (long)(ram / SG));          /* only the RAM stays allocated: the probe gave its 128 MiB back */
    CHECK(s_allocated >= (long)((ram + LKL_TARGET_RAM_HEADROOM) / SG));
    CHECK(s_violations == 0);
    CHECK(lkl_ram_frame != NULL && lkl_ram_nframes == ram / 4096);
    for (i = 0; i < lkl_ram_nframes; i += 4) {          /* the four frames of a group are one descriptor at consecutive physical addresses */
        CHECK(lkl_ram_frame[i].page == lkl_ram_frame[i + 1].page && lkl_ram_frame[i].page == lkl_ram_frame[i + 3].page);
        CHECK(lkl_ram_frame[i + 1].pa == lkl_ram_frame[i].pa + 4096 && (lkl_ram_frame[i].pa & (SG - 1)) == 0);
        if (g_fail)
            break;
    }
    /* Linux maps the RAM once (shmem_mmap of the whole range); the pages are the model's real pages */
    base = ops->shmem_mmap ? ops->shmem_mmap(NULL, 0, ram, 0) : NULL;
    CHECK(base != NULL);
    if (base != NULL) {
        unsigned char *p = base;
        unsigned char b[3];

        CHECK(((uintptr_t)base & (SG - 1)) == 0);
        p[0] = 0x11; p[ram / 2 + 4096 + 7] = 0x22; p[ram - 1] = 0x33;
        CHECK(pread(memfd, &b[0], 1, (off_t)lkl_ram_frame[0].pa) == 1 && b[0] == 0x11);
        CHECK(pread(memfd, &b[1], 1, (off_t)(lkl_ram_frame[(ram / 2 + 4096) / 4096].pa + 7)) == 1 && b[1] == 0x22);
        CHECK(pread(memfd, &b[2], 1, (off_t)(lkl_ram_frame[lkl_ram_nframes - 1].pa + 4095)) == 1 && b[2] == 0x33);
        CHECK(s_mapped_groups == (int)(ram / SG));
    }
    CHECK(s_violations == 0);
    lkl_host_mem_release();
    CHECK(s_live == live0 && s_mapped_groups == 0 && s_violations == 0);
    CHECK(s_free_calls == s_allocated - s_live);       /* every group freed exactly once (the model also counts a double free as a violation) */

    /* BOOT with too little memory: the RAM fits, the headroom does not: ENOMEM, nothing kept, no violation */
    s_limit = s_allocated + (long)(ram / SG) + (long)(LKL_TARGET_RAM_HEADROOM / SG) / 2;
    CHECK(lkl_host_ram_reserve(ram) == LKL_ENOMEM);
    CHECK(s_live == live0 && s_mapped_groups == 0 && s_violations == 0);
    /* ... or the RAM itself does not fit */
    s_limit = s_allocated + (long)(ram / SG) / 2;
    CHECK(lkl_host_ram_reserve(ram) == LKL_ENOMEM);
    CHECK(s_live == live0 && s_violations == 0);
    s_limit = -1;
    CHECK(lkl_host_ram_reserve(ram) == 0);              /* and after memory comes back, the next BOOT works */
    lkl_host_mem_release();
    CHECK(s_live == live0 && s_violations == 0);

    /* kernel stacks of external tasks: 128 KiB behind a 16 KiB guard, mapped by whole groups at 16 KiB-aligned VAs */
    CHECK(lkl_host_stack_alloc(&st) == 0);
    CHECK((st.base & (SG - 1)) == 0 && st.size == LKL_HOST_TASK_STACK_PAGES * 4096ul);
    {
        unsigned char *q = (unsigned char *)(uintptr_t)st.base;

        for (i = 0; i < st.size; i += 4096)
            q[i] = (unsigned char)(i / 4096 + 1);
        for (i = 0; i < st.size; i += 4096)
            if (q[i] != (unsigned char)(i / 4096 + 1))
                break;
        CHECK(i == st.size);
    }
    CHECK(s_live == live0 + (long)(st.size / SG));
    lkl_host_stack_free(&st);
    CHECK(lkl_host_fini() == 0);                        /* the pool is drained at fini */
    CHECK(s_live == live0 && s_mapped_groups == 0 && s_violations == 0);
    CHECK(s_free_calls == s_allocated - s_live);

    /* the pause adapter: PCATCH always, and it ends by timeout */
    CHECK(s_sleep_pri_bad == 0);

    printf("{\"test\":\"ps5_host_layer_host\",\"checks\":%d,\"failures\":%d,\"model_violations\":%d,\"alloc_calls\":%d,\"qenter_calls\":%d}\n", g_checks, g_fail, s_violations,
           s_alloc_calls, s_qenter_calls);
    free(sdesc);
    return g_fail != 0 || s_violations != 0;
}

/* The PS5 target's RAM-donation hooks (core/target/ps5/ps5_ram.c, ps5_ptpool.c) are not part of this host-layer test: no RAM is ever donated here, so every hook says "none" and
 * the plain (page allocator) path of host_mem.c runs.  The kva precheck admits everything (the plain KVA window is the only one). */
int lkl_target_ram_have(unsigned long bytes) { (void)bytes; return 0; }
int lkl_target_ram_take(unsigned long bytes, struct lkl_ram_frame *f, unsigned long nframes) { (void)bytes; (void)f; (void)nframes; return -1; }
void lkl_target_ram_frames(struct lkl_ram_frame *f, unsigned long nframes) { (void)f; (void)nframes; }
unsigned long long lkl_target_ram_base(void) { return 0; }
int lkl_target_ram_map(unsigned long long kva, unsigned long long off, unsigned long long bytes) { (void)kva; (void)off; (void)bytes; return -1; }
void lkl_target_ram_unmap(unsigned long long kva, unsigned long long bytes) { (void)kva; (void)bytes; }
void lkl_target_stats_line(void) {}
int lkl_target_ram_direct(unsigned long bytes, unsigned long long *kva) { (void)bytes; (void)kva; return 1; }
int lkl_target_stack_region(unsigned long long *pa, unsigned long long *bytes) { (void)pa; (void)bytes; return 0; }
int lkl_target_stack_map(unsigned long long kva, unsigned long long pa, unsigned long long bytes) { (void)kva; (void)pa; (void)bytes; return -1; }
void lkl_target_stack_unmap(unsigned long long kva, unsigned long long bytes) { (void)kva; (void)bytes; }
void lkl_target_ram_revoke(void) {}
int lkl_target_ram_give_back(void) { return 0; }
void lkl_target_ram_unmap_done(void) {}
int lkl_target_ram_quiesce(void) { return 0; }
void lkl_target_ram_quiesce_begin(void) {}
/* LKL_TARGET_KMAP: the 4 KiB kernel aliases of the frames, mapped from the memfd like s_qenter does (the file offset of a frame is its pa) */
int lkl_target_kmap_frames(unsigned long long kva, unsigned long first, unsigned long n)
{
    unsigned long i;

    for (i = 0; i < n; i++)
        if (mmap((void *)(uintptr_t)(kva + i * 4096), 4096, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED, memfd, (off_t)lkl_ram_frame_pa(first + i)) == MAP_FAILED)
            return -1;
    s_mapped_groups += (int)(n / 4);
    return 0;
}
void lkl_target_kmap_unmap(unsigned long long kva, unsigned long long bytes)
{
    s_mapped_groups -= (int)(bytes / SG);
    if (mmap((void *)(uintptr_t)kva, (size_t)bytes, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED | MAP_NORESERVE, -1, 0) == MAP_FAILED)
        abort();
}
/* the lazy leg: the alias goes at once (this model has one CPU), nothing is cached, so the flush has nothing to do */
unsigned long long lkl_target_kmap_unmap_lazy(unsigned long long kva, unsigned long long bytes)
{
    lkl_target_kmap_unmap(kva, bytes);
    return bytes / 4096;
}
void lkl_target_kmap_flush(unsigned long long kva, unsigned long long bytes) { (void)kva; (void)bytes; }
