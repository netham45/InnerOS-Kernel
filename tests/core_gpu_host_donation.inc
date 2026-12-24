/* core_gpu_host_donation.inc - the PS5's guest RAM, modelled for the GPU host test built with LKL_TARGET_RAM_DONATION=1 / LKL_TARGET_KMAP=1 (tests/core_gpu_host.py --donation): the lkl_target_ram_*,
 * lkl_target_stack_* and lkl_target_kmap_* hooks of core/target/ps5/ps5_ram.c over a donation of the mock's physical memory (memfd offsets from TD_BASE), and the page-ownership ledger (core/mm/pgown.c)
 * armed over it exactly as the PS5 arms it: every guest page the GPU server may map must move GUEST -> GPU and back, and a frame the core names wrongly is a ledger violation.
 *
 * Two views, chosen by the environment (one per run: the RAM is reserved once):
 *   default            the DMAP view: one contiguous run, the guest's RAM is linear (no frame table), task stacks and the GPU transfer buffer in the run's tail;
 *   LKL_GPU_TEST_ARENA the arena view: two runs with a hole between them, so consecutive frames are NOT physically consecutive at the seam (the frame table in the kernel heap, RAM mapped by
 *                      lkl_target_ram_map).
 * A piece of tests/core_gpu_host.c (#included in place, after tests/core_host_mock.h). */

#define TD_BASE  (1ull << 32)                     /* far above the mock page allocator's frames */
#define TD_HOLE  (64ull << 10)
#define TD_SPARE (8ull << 20)                     /* behind the guest in the DMAP view: the transfer buffer and task stacks */

static struct {
    struct lkl_pgown_run run[2];
    unsigned nruns;
    int arena;
    unsigned long long taken, stack_pa, stack_bytes;
    void *ledger;
} TD;

static void td_setup(void)
{
    if (TD.nruns != 0)
        return;
    TD.arena = getenv("LKL_GPU_TEST_ARENA") != NULL;
    if (TD.arena) {
        TD.run[0].pa = TD_BASE;
        TD.run[0].bytes = RAM_BYTES / 2;
        TD.run[1].pa = TD_BASE + RAM_BYTES / 2 + TD_HOLE;
        TD.run[1].bytes = RAM_BYTES / 2;
        TD.nruns = 2;
    } else {
        TD.run[0].pa = TD_BASE;
        TD.run[0].bytes = RAM_BYTES + TD_SPARE;
        TD.nruns = 1;
    }
    if (ftruncate(memfd, (off_t)(TD.run[TD.nruns - 1].pa + TD.run[TD.nruns - 1].bytes)) != 0)
        abort();
}

/* The physical address of donated byte `off` (in run order). */
static unsigned long long td_pa(unsigned long long off)
{
    unsigned i;

    for (i = 0; i < TD.nruns; i++) {
        if (off < TD.run[i].bytes)
            return TD.run[i].pa + off;
        off -= TD.run[i].bytes;
    }
    abort();
}

static void td_map(unsigned long long kva, unsigned long long pa, unsigned long long bytes)
{
    if (mmap((void *)(uintptr_t)kva, bytes, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED, memfd, (off_t)pa) == MAP_FAILED)
        abort();
}

static void td_unmap(unsigned long long kva, unsigned long long bytes)
{
    if (mmap((void *)(uintptr_t)kva, bytes, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED | MAP_NORESERVE, -1, 0) == MAP_FAILED)
        abort();
}

int lkl_target_ram_have(unsigned long bytes)
{
    td_setup();
    return TD.taken == 0 && bytes <= RAM_BYTES;
}

void lkl_target_ram_frames(struct lkl_ram_frame *f, unsigned long nframes)
{
    unsigned long i;

    for (i = 0; i < nframes; i++) {
        f[i].pa = td_pa((unsigned long long)i * 4096);
        f[i].page = NULL;
    }
}

/* The ledger as BOOT leaves it: the taken bytes are the guest's.  A device's stop gives everything back at once and the RAM with it (dev_gpu.c gpu_guest_release_all), so a page whose record was
 * still open then keeps its class until the next BOOT: a test that reads classes after other devices have come and gone starts from here. */
static void td_ledger_boot(void)
{
    unsigned long long left = TD.taken;
    unsigned i;

    lkl_pgown_arm(TD.run, TD.nruns, TD.ledger);
    for (i = 0; i < TD.nruns && left != 0; i++) {
        const unsigned long long take = TD.run[i].bytes < left ? TD.run[i].bytes : left;

        lkl_pgown_claim("ram-take", TD.run[i].pa, take, PGO_FREE, PGO_GUEST, 0, PGO_HERE);
        left -= take;
    }
}

int lkl_target_ram_take(unsigned long bytes, struct lkl_ram_frame *f, unsigned long nframes)
{
    td_setup();
    if (TD.taken != 0 || bytes > RAM_BYTES || (unsigned long long)nframes * 4096 != bytes)
        return -1;
    TD.taken = bytes;
    if (TD.ledger == NULL)
        TD.ledger = malloc(lkl_pgown_bytes(TD.run, TD.nruns));   /* the test's own memory, as the PS5 gives the donation's tail: not the dev layer's */
    td_ledger_boot();
    if (f != NULL)
        lkl_target_ram_frames(f, nframes);
    return 0;
}

unsigned long long lkl_target_ram_base(void)
{
    return TD.run[0].pa;
}

int lkl_target_ram_direct(unsigned long bytes, unsigned long long *kva)
{
    void *p;

    if (TD.arena)
        return 1;
    p = mmap(NULL, bytes + (8ull << 20), PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);   /* the DMAP address of a 2 MiB-aligned run: aligned as the PS5's */
    if (p == MAP_FAILED)
        return -1;
    *kva = ((unsigned long long)(uintptr_t)p + (8ull << 20) - 1) & ~((8ull << 20) - 1);
    td_map(*kva, TD.run[0].pa, bytes);
    TD.stack_pa = TD.run[0].pa + bytes;
    TD.stack_bytes = TD.run[0].bytes - bytes;
    return 0;
}

int lkl_target_ram_map(unsigned long long kva, unsigned long long off, unsigned long long bytes)
{
    unsigned long long done;

    for (done = 0; done < bytes; done += 4096)
        td_map(kva + done, td_pa(off + done), 4096);
    return 0;
}

void lkl_target_ram_unmap(unsigned long long kva, unsigned long long bytes) { td_unmap(kva, bytes); }
void lkl_target_ram_unmap_done(void) {}
int lkl_target_ram_quiesce(void) { return 0; }
void lkl_target_ram_revoke(void) {}

int lkl_target_ram_give_back(void)
{
    if (__atomic_load_n(&lkl_host_gpu_guest_bytes, __ATOMIC_ACQUIRE) != 0)
        return 16;                                /* EBUSY: the GPU server may still map guest pages */
    TD.taken = 0;
    TD.stack_bytes = 0;
    lkl_pgown_disarm();
    return 0;
}

int lkl_target_stack_region(unsigned long long *pa, unsigned long long *bytes)
{
    if (TD.taken == 0 || TD.stack_bytes == 0)
        return 0;
    *pa = TD.stack_pa;
    *bytes = TD.stack_bytes;
    return 1;
}

int lkl_target_stack_map(unsigned long long kva, unsigned long long pa, unsigned long long bytes)
{
    td_map(kva, pa, bytes);
    return 0;
}

void lkl_target_stack_unmap(unsigned long long kva, unsigned long long bytes) { td_unmap(kva, bytes); }

int lkl_target_kmap_frames(unsigned long long kva, unsigned long first, unsigned long n)
{
    unsigned long i;

    for (i = 0; i < n; i++) {
        lkl_pgown_expect("kmap-frame", lkl_ram_frame_pa(first + i), 4096, PGO_BIT(PGO_GUEST) | PGO_BIT(PGO_GPU), 0, PGO_HERE);
        td_map(kva + (unsigned long long)i * 4096, lkl_ram_frame_pa(first + i), 4096);
    }
    return 0;
}

void lkl_target_kmap_unmap(unsigned long long kva, unsigned long long bytes) { td_unmap(kva, bytes); }

unsigned long long lkl_target_kmap_unmap_lazy(unsigned long long kva, unsigned long long bytes)
{
    td_unmap(kva, bytes);
    return bytes / 4096;
}

void lkl_target_kmap_flush(unsigned long long kva, unsigned long long bytes) { (void)kva; (void)bytes; }   /* the lazy unmap above already removed the mapping */

/* The ledger's class of every page of the guest bytes [p, p + n) (a pointer into the test's guest RAM): PGO_CLASSES when they differ. */
static unsigned td_class(const void *p, unsigned long long n)
{
    const unsigned long long off = (unsigned long long)(uintptr_t)p - (unsigned long long)lkl_host_ram_base();
    unsigned long long o;
    unsigned c = lkl_pgown_class_of(lkl_ram_frame_pa(off / 4096));

    for (o = off; o < off + n; o += 4096)
        if (lkl_pgown_class_of(lkl_ram_frame_pa(o / 4096)) != c)
            return PGO_CLASSES;
    return c;
}

static unsigned long long td_violations(void)
{
    struct lkl_pgown_stats s;

    lkl_pgown_stats_get(&s);
    return s.violations;
}
