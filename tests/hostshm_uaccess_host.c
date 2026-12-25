/* Host test: Python extracts the actual kernel pin, drain and PTE-walk
 * functions into kernel_extract.h. Linux MM/locking/PTEs are modeled here;
 * this is NOT a kernel build or a native projection/fault test. */
#define _GNU_SOURCE
#include <errno.h>
#include <pthread.h>
#include <stdatomic.h>
#include <sched.h>
#include <limits.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define PAGE_SHIFT 12
#define PAGE_SIZE (1ul << PAGE_SHIFT)
#define HS_CHUNK_SHIFT 16
#define HS_CHUNK_PAGES 16
#define VM_PFNMAP 1
#define VM_MIXEDMAP 2
#define VM_IO 4
#define LKL_GPU_REGION_BASE 0x0000700000000000ULL
#define LKL_GPU_REGION_SPAN 0x0000010000000000ULL
#define LKL_BRIDGE_OP_WIN_KADDR 20
#define F_SEAL_WRITE 8
#define READ_ONCE(v) __atomic_load_n(&(v), __ATOMIC_ACQUIRE)
#define spin_lock_irqsave(l, f) do { (f) = 0; pthread_mutex_lock(l); } while (0)
#define spin_unlock_irqrestore(l, f) do { (void)(f); pthread_mutex_unlock(l); } while (0)

typedef pthread_mutex_t spinlock_t;
typedef struct { pthread_mutex_t lock; pthread_cond_t cv; } wait_queue_head_t;
#define wait_event(q, condition) do { \
    pthread_mutex_lock(&(q).lock); \
    while (!(condition)) pthread_cond_wait(&(q).cv, &(q).lock); \
    pthread_mutex_unlock(&(q).lock); \
} while (0)
static void wake_up_all(wait_queue_head_t *w)
{
    pthread_mutex_lock(&w->lock);
    pthread_cond_broadcast(&w->cv);
    pthread_mutex_unlock(&w->lock);
}
struct inode { unsigned long size; };
static unsigned long i_size_read(struct inode *i) { return i->size; }
struct lkl_hostshm;
struct hs_area { unsigned long base_pfn; };
struct xarray { struct hs_area *areas[4]; };
static struct hs_area *xa_load(struct xarray *xa, unsigned long i)
{ return i < 4 ? xa->areas[i] : NULL; }
struct lkl_hostshm {
    bool memfd, revoked;
    const unsigned int *seals;      /* the shmem inode's */
    struct inode *inode;
    spinlock_t pin_lock;
    wait_queue_head_t pin_wait;
    unsigned int pins;
    bool pin_blocked;
    struct xarray chunks;
};
struct vm_operations_struct { int unused; };
static const struct vm_operations_struct hostshm_vm_ops;
struct vm_area_struct {
    unsigned long vm_flags, vm_start, vm_pgoff;
    const struct vm_operations_struct *vm_ops;
    struct lkl_hostshm *vm_private_data;
};
struct lkl_hostshm_pin { struct lkl_hostshm *owner; };
struct page { unsigned refs; };
struct lkl_ext_user_page { struct page *page; void *address; struct lkl_hostshm_pin pin; unsigned long window_pfn; };
struct lkl_bridge_request { unsigned long offset; unsigned int flags; unsigned long address; };
/* The core's window table, modelled: a Linux-visible page address of the virtio-gpu region -> the page's kernel address (kva), or an errno like win_resolve. */
#define NSLOT 8
static struct { uint8_t *kva; bool ro, live; } slot[NSLOT];
static int bridge_calls, bridge_fail;
static int lkl_bridge_window_call(int op, struct lkl_bridge_request *r)
{
    unsigned long idx;
    bridge_calls++;
    if (op != LKL_BRIDGE_OP_WIN_KADDR || bridge_fail) return -ENODEV;
    if ((r->flags & ~3u) || !(r->flags & 3u)) return -EINVAL;
    if (r->offset < LKL_GPU_REGION_BASE || (r->offset & (PAGE_SIZE - 1))) return -ENODEV;
    idx = (r->offset - LKL_GPU_REGION_BASE) / PAGE_SIZE;
    if (idx >= NSLOT || !slot[idx].live) return -ENODEV;
    if ((r->flags & 2u) && slot[idx].ro) return -EACCES;
    r->address = (unsigned long)slot[idx].kva;
    return 0;
}
static const struct vm_operations_struct virtio_gpu_vram_vm_ops;
struct pte { bool present, read, write; unsigned long pfn; };
struct mm_struct { struct pte entries[64]; };
typedef int pgd_t;
typedef int p4d_t;
typedef int pud_t;
typedef int pmd_t;
typedef struct pte pte_t;
static int top = 1;
static spinlock_t ptl = PTHREAD_MUTEX_INITIALIZER;
#define pgd_offset(mm, address) (&top)
#define pgd_none(v) (!(v))
#define pgd_bad(v) 0
#define p4d_offset(pgd, address) (&top)
#define p4d_none(v) (!(v))
#define p4d_bad(v) 0
#define pud_offset(p4d, address) (&top)
#define pud_none(v) (!(v))
#define pud_bad(v) 0
#define pud_present(v) (v)
#define pmd_offset(pud, address) (&top)
#define pmd_none(v) (!(v))
#define pmd_bad(v) 0
#define pmd_present(v) (v)
static pte_t *pte_offset_map_lock(struct mm_struct *mm, pmd_t *pmd,
                                   unsigned long address, spinlock_t **lock)
{
    (void)pmd;
    *lock = &ptl;
    pthread_mutex_lock(*lock);
    return &mm->entries[address / PAGE_SIZE];
}
#define ptep_get(p) (*(p))
#define pte_present(p) ((p).present)
#define pte_exec(p) 0
#define pte_read(p) ((p).read)
#define pte_write(p) ((p).write)
#define pte_pfn(p) ((p).pfn)
#define pte_mkyoung(p) (p)
#define pte_mkdirty(p) (p)
#define ptep_set_access_flags(vma, addr, ptep, pte, write) 0
#define update_mmu_cache(vma, addr, ptep) ((void)0)
#define pte_unmap_unlock(p, lock) pthread_mutex_unlock(lock)
#define RAM_PFN 17
static struct page ram_page;
static bool pfn_valid(unsigned long pfn) { return pfn == RAM_PFN; }
static bool host_phys;		/* the RAM_PFN page is the /proc/host/phys alias */
static bool lkl_host_phys_pfn(unsigned long pfn) { return host_phys && pfn == RAM_PFN; }
static bool lkl_hostshm_pfn_window(unsigned long pfn) { return pfn != RAM_PFN; }
static struct page *pte_page(pte_t pte) { (void)pte; return &ram_page; }
static void get_page(struct page *p) { p->refs++; }
#define page_folio(p) (p)
static bool folio_try_get(struct page *p) { return p->refs && p->refs++; }
/* current->thread: the real per-task window table (processor.h) */
typedef uint64_t u64;
static struct task { struct {
#include "thread_window.h"
} thread; } cur_task;
#define current (&cur_task)
static u64 test_generation = 1;	/* the mm's uaccess generation: bumped by every PTE clear/update and invalidation */
static u64 lkl_ext_user_uaccess_generation(struct mm_struct *m) { (void)m; return test_generation; }
static u64 lkl_ext_user_mm_identity_cpu_held(struct mm_struct *m) { (void)m; return 7; }

#include "kernel_extract.h"

static int checks, failures;
#define CHECK(c) do { checks++; if (!(c)) { failures++; fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)
static struct inode inode = {.size = 256 * 1024};
static unsigned int inode_seals;
static struct lkl_hostshm hs = {.memfd = true, .inode = &inode, .seals = &inode_seals,
    .pin_lock = PTHREAD_MUTEX_INITIALIZER,
    .pin_wait = {PTHREAD_MUTEX_INITIALIZER, PTHREAD_COND_INITIALIZER}};
static struct vm_area_struct vma = {.vm_flags = VM_PFNMAP, .vm_ops = &hostshm_vm_ops,
    .vm_private_data = &hs};
static struct mm_struct mm;
static uint8_t *chunk[4];
static struct hs_area areas[4];
static atomic_bool stopped, resumed;

static void fault_page(size_t page)
{
    size_t i = page / 16;
    if (!chunk[i]) {
        CHECK(!posix_memalign((void **)&chunk[i], PAGE_SIZE, 16 * PAGE_SIZE));
        memset(chunk[i], 0, 16 * PAGE_SIZE);
        areas[i].base_pfn = (unsigned long)chunk[i] >> PAGE_SHIFT;
        hs.chunks.areas[i] = &areas[i];
    }
    mm.entries[page] = (pte_t){true, true, true, areas[i].base_pfn + page % 16};
}
static bool walk(size_t page, bool write, bool copy, struct lkl_ext_user_page *mapped,
                 struct vm_area_struct *which, bool *blocked)
{
    mapped->pin.owner = NULL;
    *blocked = false;
    return lkl_ext_user_walk_page(&mm, which, page * PAGE_SIZE, write, false,
                                   copy, mapped, blocked) || mapped->pin.owner;
}
static void test_copy(size_t off, size_t len, bool write)
{
    uint8_t expected[128];
    size_t at = 0;
    for (size_t j = 0; j < len; j++) expected[j] = (uint8_t)(j * 13 + 17);
    while (at < len) {
        size_t addr = off + at, page = addr / PAGE_SIZE;
        size_t n = PAGE_SIZE - addr % PAGE_SIZE;
        struct lkl_ext_user_page mapped = {0};
        bool blocked;
        if (n > len - at) n = len - at;
        if (!mm.entries[page].present) {
            CHECK(!walk(page, write, true, &mapped, &vma, &blocked));
            fault_page(page); /* kernel's handle_mm_fault -> hostshm_fault modeled */
        }
        CHECK(walk(page, write, true, &mapped, &vma, &blocked));
        CHECK(!blocked && mapped.pin.owner == &hs && mapped.page == NULL);
        if (mapped.pin.owner) {
            if (write) memcpy((uint8_t *)mapped.address + addr % PAGE_SIZE, expected + at, n);
            else CHECK(!memcmp((uint8_t *)mapped.address + addr % PAGE_SIZE, expected + at, n));
            lkl_hostshm_user_unpin(&mapped.pin);
            CHECK(!mapped.pin.owner);
        }
        at += n;
    }
}
static void *drain(void *unused)
{
    (void)unused;
    hostshm_pin_stop(&hs);
    atomic_store(&stopped, true);
    while (!atomic_load(&resumed)) sched_yield();
    hostshm_pin_resume(&hs);
    return NULL;
}
static atomic_bool waiter_done;
static void *waiter(void *unused)
{
    (void)unused;
    lkl_hostshm_user_wait(&vma);
    atomic_store(&waiter_done, true);
    return NULL;
}
static struct vm_area_struct blob = {.vm_flags = VM_PFNMAP | VM_MIXEDMAP | VM_IO, .vm_ops = &virtio_gpu_vram_vm_ops};
static void blob_fault(size_t page, bool user_rw)
{
    mm.entries[page] = (pte_t){true, true, user_rw, (LKL_GPU_REGION_BASE >> PAGE_SHIFT) + page};
}
/* a syscall buffer in the blob mapping, copied the way the kernel's chunk loop does it: one page at a time, sleepable (mmap_lock held), through the kva the core resolved */
static void test_blob_copy(size_t off, size_t len, bool write)
{
    uint8_t expected[128];
    size_t at = 0;
    for (size_t j = 0; j < len; j++) expected[j] = (uint8_t)(j * 7 + 3);
    while (at < len) {
        size_t addr = off + at, page = addr / PAGE_SIZE;
        size_t n = PAGE_SIZE - addr % PAGE_SIZE;
        struct lkl_ext_user_page mapped = {0};
        bool blocked;
        if (n > len - at) n = len - at;
        CHECK(walk(page, write, true, &mapped, &blob, &blocked));
        CHECK(mapped.pin.owner == LKL_WINDOW_PIN && mapped.page == NULL && !mapped.address);
        CHECK(lkl_ext_user_window_resolve(&mm, page * PAGE_SIZE, &mapped, write, false));
        CHECK(mapped.pin.owner == LKL_WINDOW_PIN && mapped.address == slot[page].kva);
        if (mapped.address) {
            if (write) memcpy((uint8_t *)mapped.address + addr % PAGE_SIZE, expected + at, n);
            else CHECK(!memcmp((uint8_t *)mapped.address + addr % PAGE_SIZE, expected + at, n));
        }
        mapped.pin.owner = NULL;		/* lkl_ext_user_unmap_page: nothing to unpin */
        at += n;
    }
}
/* One user access of the kernel's retry loops, on window page `page`: the atomic try, and on failure the sleepable fault-in (pagefault_enabled: get_user/fault_in_*) that resolves
 * the page, then the atomic retry.  Returns how many tries it took, 0 = never succeeded (the livelock: generic_perform_write, pipe_write, futex_wait_setup). */
static int atomic_with_faultin(size_t page, bool write, int max_tries)
{
    for (int tries = 1; tries <= max_tries; tries++) {
        struct lkl_ext_user_page m = {0};
        bool blocked, ok;
        CHECK(walk(page, write, true, &m, &blob, &blocked));
        ok = lkl_ext_user_window_resolve(&mm, page * PAGE_SIZE, &m, write, true);
        if (ok) {
            CHECK(m.pin.owner == LKL_WINDOW_PIN && m.address == slot[page].kva);
            m.pin.owner = NULL;
            return tries;
        }
        CHECK(m.pin.owner == NULL && !m.address);
        CHECK(walk(page, write, true, &m, &blob, &blocked));
        CHECK(lkl_ext_user_window_resolve(&mm, page * PAGE_SIZE, &m, write, false));
        m.pin.owner = NULL;
    }
    return 0;
}
static void test_blob_atomic_retry(void)
{
    struct lkl_ext_user_page m = {0};
    bool blocked;
    int before;

    /* the livelock: present page, atomic access, sleepable fault-in, atomic retry; the retry must succeed */
    test_generation++;
    CHECK(atomic_with_faultin(0, false, 2) == 2);
    CHECK(atomic_with_faultin(0, true, 2) == 2);		/* a read-only cache entry does not serve a write: one more fault-in */
    before = bridge_calls;
    CHECK(atomic_with_faultin(0, false, 2) == 1);		/* now cached: no sleeping core call at all */
    CHECK(atomic_with_faultin(0, true, 2) == 1);
    CHECK(bridge_calls == before);
    /* a read resolve never downgrades a writable entry */
    CHECK(walk(0, false, true, &m, &blob, &blocked) && lkl_ext_user_window_resolve(&mm, 0, &m, false, false));
    m.pin.owner = NULL;
    CHECK(atomic_with_faultin(0, true, 2) == 1);
    /* a buffer over two window pages (iov_iter chunk across a page boundary): the fault-in touches both, both stay usable */
    test_generation++;
    CHECK(atomic_with_faultin(0, false, 2) == 2 && atomic_with_faultin(1, false, 2) == 2);
    CHECK(atomic_with_faultin(0, false, 1) == 1 && atomic_with_faultin(1, false, 1) == 1);
    /* a zap/replace of the mapping (any PTE clear/update or invalidation bumps the generation) makes the entry unusable: never a stale kernel address */
    test_generation++;
    CHECK(walk(0, false, true, &m, &blob, &blocked));
    before = bridge_calls;
    CHECK(!lkl_ext_user_window_resolve(&mm, 0, &m, false, true) && m.pin.owner == NULL && !m.address && bridge_calls == before);
    CHECK(atomic_with_faultin(0, false, 2) == 2);
    /* a different mm (or reused mm address) never matches */
    {
        struct mm_struct other_mm;
        CHECK(walk(0, false, true, &m, &blob, &blocked));
        CHECK(!lkl_ext_user_window_resolve(&other_mm, 0, &m, false, true));
    }
    /* the slot was retired and its PFN reused: the generation moved, the old address is not served */
    {
        uint8_t *old = slot[2].kva, *fresh;
        CHECK(!posix_memalign((void **)&fresh, PAGE_SIZE, PAGE_SIZE));
        CHECK(atomic_with_faultin(2, false, 2) == 2);
        test_generation++;
        slot[2].kva = fresh;
        CHECK(atomic_with_faultin(2, false, 2) == 2);		/* resolved again: the new address (atomic_with_faultin checks kva) */
        slot[2].kva = old;
        free(fresh);
    }
    /* more distinct pages than the table holds: the oldest entry is replaced, and only it */
    test_generation++;
    for (size_t pg = 0; pg < 4; pg++) CHECK(atomic_with_faultin(pg, false, 2) == 2);
    for (size_t pg = 0; pg < 4; pg++) CHECK(atomic_with_faultin(pg, false, 1) == 1);
    /* an atomic chunk over more window pages than the table holds (many-segment iovec): the retry of page 0 misses once its entry was evicted, and the loop still
     * progresses, because generic_perform_write restricts a zero-byte retry to the FIRST segment (iov_iter_single_seg_count), at most two pages */
    test_generation++;
    {
        uint8_t *extra[4];
        for (int i = 4; i < 8; i++) {
            CHECK(!posix_memalign((void **)&extra[i - 4], PAGE_SIZE, PAGE_SIZE));
            slot[i].kva = extra[i - 4]; slot[i].live = true;
            blob_fault(i, true);
        }
        for (size_t pg = 0; pg < 6; pg++) {		/* fault_in_iov_iter_readable over the whole chunk: pages 0..5 */
            CHECK(walk(pg, false, true, &m, &blob, &blocked));
            CHECK(lkl_ext_user_window_resolve(&mm, pg * PAGE_SIZE, &m, false, false));
            m.pin.owner = NULL;
        }
        CHECK(walk(0, false, true, &m, &blob, &blocked));
        CHECK(!lkl_ext_user_window_resolve(&mm, 0, &m, false, true));		/* page 0 was evicted by the 4-entry table */
        CHECK(atomic_with_faultin(0, false, 2) == 2);			/* first segment only: its fault-in is the retry's, so the retry succeeds */
        CHECK(atomic_with_faultin(0, false, 1) == 1 && atomic_with_faultin(1, false, 2) <= 2);
        for (int i = 4; i < 8; i++) {
            slot[i].live = false;
            mm.entries[i] = (pte_t){0};
            free(extra[i - 4]);
        }
    }
    /* a page the core refuses (retired slot) never gets an entry: the atomic access keeps failing, nothing is served */
    test_generation++;
    slot[3].live = false;
    CHECK(walk(3, false, true, &m, &blob, &blocked));
    CHECK(!lkl_ext_user_window_resolve(&mm, 0, &m, false, false) && !m.address);
    CHECK(walk(3, false, true, &m, &blob, &blocked));
    CHECK(!lkl_ext_user_window_resolve(&mm, 0, &m, false, true) && !m.address);
    slot[3].live = true;
    /* an unmanaged mm (generation 0) is never cached */
    test_generation = 0;
    CHECK(atomic_with_faultin(1, false, 3) == 0);
    test_generation = 100;
}
static void test_blob(void)
{
    struct lkl_ext_user_page m = {0};
    bool blocked;
    uint8_t *backing[4];
    for (int i = 0; i < 4; i++) {
        CHECK(!posix_memalign((void **)&backing[i], PAGE_SIZE, PAGE_SIZE));
        memset(backing[i], 0xa5, PAGE_SIZE);
        slot[i].kva = backing[i]; slot[i].live = true;
        blob_fault(i, true);
    }
    CHECK(lkl_virtgpu_blob_vma(&blob));
    {	/* the predicate: the driver's vm_ops and PFNMAP, nothing else */
        struct vm_area_struct other = blob;
        other.vm_ops = NULL;
        CHECK(!lkl_virtgpu_blob_vma(&other));
        other = blob;
        other.vm_flags = VM_MIXEDMAP;
        CHECK(!lkl_virtgpu_blob_vma(&other));
    }
    /* copy in and out, within a page and across a page boundary */
    test_blob_copy(8, 32, true);
    test_blob_copy(8, 32, false);
    test_blob_copy(PAGE_SIZE - 8, 32, true);
    test_blob_copy(PAGE_SIZE - 8, 32, false);
    CHECK(!memcmp(backing[0] + PAGE_SIZE - 8, backing[0] + PAGE_SIZE - 8, 8) && backing[1][0] != 0xa5);
    CHECK(!walk(0, false, false, &m, &blob, &blocked));		/* the futex/cmpxchg path (copy = false) never accepts PFNMAP */
    CHECK(m.pin.owner == NULL);
    test_generation++;		/* the sleepable copies above cached their pages; start the atomic checks without an entry */
    { /* atomic access without a resolved address: refused without calling the core (it sleeps) */
        int before = bridge_calls;
        CHECK(walk(0, false, true, &m, &blob, &blocked));
        CHECK(!lkl_ext_user_window_resolve(&mm, 0, &m, false, true));
        CHECK(m.pin.owner == NULL && !m.address && bridge_calls == before);
    }
    test_blob_atomic_retry();
    /* a PFN that is not in the region is never sent to the core */
    mm.entries[0].pfn = 5;
    {
        int before = bridge_calls;
        CHECK(walk(0, false, true, &m, &blob, &blocked));
        CHECK(!lkl_ext_user_window_resolve(&mm, 0, &m, false, false) && m.pin.owner == NULL && bridge_calls == before);
    }
    blob_fault(0, true);
    /* retired/unknown slot (the blob was unmapped, the slot revoked): -EFAULT, nothing held */
    slot[2].live = false;
    CHECK(walk(2, false, true, &m, &blob, &blocked));
    CHECK(!lkl_ext_user_window_resolve(&mm, 0, &m, false, false) && m.pin.owner == NULL && !m.address);
    slot[2].live = true;
    /* a read-only object written: -EFAULT; read still works */
    slot[1].ro = true;
    CHECK(walk(1, true, true, &m, &blob, &blocked));
    CHECK(!lkl_ext_user_window_resolve(&mm, 0, &m, true, false) && m.pin.owner == NULL);
    CHECK(walk(1, false, true, &m, &blob, &blocked));
    CHECK(lkl_ext_user_window_resolve(&mm, 0, &m, false, false) && m.address == slot[1].kva);
    m.pin.owner = NULL;
    slot[1].ro = false;
    /* no bridge / core down */
    bridge_fail = 1;
    CHECK(walk(3, false, true, &m, &blob, &blocked));
    CHECK(!lkl_ext_user_window_resolve(&mm, 0, &m, false, false) && m.pin.owner == NULL);
    bridge_fail = 0;
    /* a not-present PTE (unmapped range) is not a window page: the walk finds nothing */
    mm.entries[4] = (pte_t){0};
    CHECK(!walk(4, false, true, &m, &blob, &blocked) && m.pin.owner == NULL);
    /* a PTE without user read permission */
    mm.entries[4] = (pte_t){true, false, false, (LKL_GPU_REGION_BASE >> PAGE_SHIFT) + 4};
    CHECK(!walk(4, false, true, &m, &blob, &blocked) && m.pin.owner == NULL);
    /* a RAM-less hostshm walk still resolves as before (resolve is a no-op for it) */
    for (int i = 0; i < 4; i++) free(backing[i]);
}
/* A GPU buffer over guest pages: the DRM shmem helper maps it VM_PFNMAP without VM_IO or VM_MIXEDMAP, its PTEs name ordinary RAM.  A system call's copy gets the page,
 * with a reference and without a window pin, sleepable or atomic alike (the walk does not know), also for the first write to a page only read before. */
static void test_gpu_pages(void)
{
    static const struct vm_operations_struct drm_gem_shmem_vm_ops;
    struct vm_area_struct gpu = {.vm_flags = VM_PFNMAP, .vm_ops = &drm_gem_shmem_vm_ops};
    struct lkl_ext_user_page m = {0};
    bool blocked;

    mm.entries[40] = (pte_t){true, true, true, RAM_PFN};
    ram_page.refs = 1;
    for (int write = 0; write < 2; write++) {
        CHECK(walk(40, write, true, &m, &gpu, &blocked));
        CHECK(!blocked && !m.pin.owner && ram_page.refs == 2);
        ram_page.refs = 1;
    }
    mm.entries[40].write = false;
    CHECK(!walk(40, true, true, &m, &gpu, &blocked) && ram_page.refs == 1);
    CHECK(walk(40, false, true, &m, &gpu, &blocked) && ram_page.refs == 2);
    /* a page nobody holds is never given a first reference: dropping it would free the page under its owner */
    ram_page.refs = 0;
    CHECK(!walk(40, false, true, &m, &gpu, &blocked) && ram_page.refs == 0);
    /* host physical memory has no page of the guest's */
    ram_page.refs = 1;
    host_phys = true;
    CHECK(!walk(40, false, true, &m, &gpu, &blocked) && ram_page.refs == 1);
    host_phys = false;
}
int main(void)
{
    struct lkl_ext_user_page m = {0};
    struct vm_area_struct other = vma;
    pthread_t thread, waiter_thread;
    bool blocked;
    void *addr;
    struct lkl_hostshm_pin pin, second;
    unsigned long valid = 128 * 1024;
    test_copy(PAGE_SIZE - 8, 32, true);
    test_copy(PAGE_SIZE - 8, 32, false);
    test_copy(64 * 1024 - 8, 32, true);
    test_copy(64 * 1024 - 8, 32, false);
    CHECK(hs.pins == 0);
    CHECK(!walk(2, false, true, &m, &vma, &blocked)); /* untouched PTE */
    fault_page(2);
    CHECK(walk(2, false, true, &m, &vma, &blocked));
    lkl_hostshm_user_unpin(&m.pin);
    other.vm_ops = NULL;
    CHECK(!walk(2, false, true, &m, &other, &blocked)); /* unrelated PFNMAP */
    other = vma;
    other.vm_pgoff = ULONG_MAX;
    CHECK(!walk(2, false, true, &m, &other, &blocked)); /* offset wrap cannot alias chunk 0 */
    other = vma;
    other.vm_private_data = &hs;
    hs.memfd = false;
    CHECK(!walk(2, false, true, &m, &other, &blocked)); /* import */
    hs.memfd = true;
    CHECK(!walk(2, false, false, &m, &vma, &blocked)); /* futex path never accepts PFNMAP */
    inode_seals = F_SEAL_WRITE;
    CHECK(!walk(2, true, true, &m, &vma, &blocked));
    inode_seals = 0;
    inode.size = PAGE_SIZE;
    CHECK(!walk(2, false, true, &m, &vma, &blocked)); /* beyond EOF */
    inode.size = valid;
    mm.entries[2].pfn++;
    CHECK(!walk(2, false, true, &m, &vma, &blocked)); /* mismatched PTE */
    mm.entries[2].pfn--;
    CHECK(lkl_hostshm_user_pin(&vma, 2 * PAGE_SIZE, mm.entries[2].pfn,
                               false, &addr, &pin) == 0);
    CHECK(hs.pins == 1);
    CHECK(lkl_hostshm_user_pin(&vma, 16 * PAGE_SIZE, mm.entries[16].pfn,
                               false, &addr, &second) == 0);
    CHECK(hs.pins == 2);
    CHECK(!pthread_create(&thread, NULL, drain, NULL));
    while (!READ_ONCE(hs.pin_blocked)) sched_yield();
    CHECK(!pthread_create(&waiter_thread, NULL, waiter, NULL));
    CHECK(!atomic_load(&stopped)); /* stop must wait for outstanding copier */
    CHECK(!walk(2, false, true, &m, &vma, &blocked) && blocked);
    /* Atomic copy reports not-copied rather than waiting on a truncate. */
    lkl_hostshm_user_unpin(&pin);
    CHECK(!atomic_load(&stopped) && !atomic_load(&waiter_done));
    lkl_hostshm_user_unpin(&second);
    while (!atomic_load(&stopped)) sched_yield();
    CHECK(!atomic_load(&waiter_done)); /* acquisition waits until resume */
    atomic_store(&resumed, true);
    pthread_join(thread, NULL);
    pthread_join(waiter_thread, NULL);
    CHECK(atomic_load(&waiter_done) && hs.pins == 0);
    test_blob();
    test_gpu_pages();
    for (int i = 0; i < 4; i++) free(chunk[i]);
    printf("{\"test\":\"hostshm_uaccess_host\",\"checks\":%d,\"failures\":%d}\n", checks, failures);
    return failures != 0;
}
