/* Model the real SMP atomic-miss helper against a queued mmap writer that
 * was woken on the same non-preemptible CPU as a futex retry worker. */
#include <stdbool.h>
#include <stdio.h>

#define CONFIG_LKL_SMP 1
#define CONFIG_SMP 1
#define CONFIG_PREEMPT 0
#define CONFIG_PREEMPT_DYNAMIC 0
#define CONFIG_PREEMPT_RT 0
#define CONFIG_PER_VMA_LOCK 0
#define IS_ENABLED(x) (x)
#define BUILD_BUG_ON(x) _Static_assert(!(x), "BUILD_BUG_ON: " #x)
#define READ_ONCE(x) (*(volatile __typeof__(x) *)&(x))
#define WRITE_ONCE(x, v) (*(volatile __typeof__(x) *)&(x) = (v))
#define likely(x) __builtin_expect(!!(x), 1)
#define EFAULT 14
#define NULL ((void *)0)
typedef unsigned long long u64;

struct mm_struct {
    struct { bool held; } mmap_lock;
    bool writer_queued, writer_runnable, writer_held, page_present;
};
static struct {
    unsigned long nvcsw, nivcsw;
    struct { struct mm_struct *ext_user_atomic_miss_mm; } thread;
} task, *current = &task;
static struct mm_struct *scheduled_mm;
static unsigned int yields, blocked, locks, unlocks, checks;

static bool mmap_read_trylock(struct mm_struct *mm)
{
    if (mm->mmap_lock.held || mm->writer_queued || mm->writer_held)
        return false;
    mm->mmap_lock.held = true;
    locks++;
    return true;
}

static void schedule(void)
{
    struct mm_struct *mm = scheduled_mm;
    yields++;
    current->nvcsw++;
    if (mm && mm->writer_runnable && !mm->mmap_lock.held) {
        mm->writer_queued = false;
        mm->writer_runnable = false;
        mm->writer_held = false;
        mm->page_present = true;
    }
}

static void mmap_read_lock(struct mm_struct *mm)
{
    if (mm->writer_held) {
        blocked++;
        mm->writer_runnable = true;
        scheduled_mm = mm;
        schedule();
    }
    mm->mmap_lock.held = true; /* A blocking reader steals past WAITERS. */
    locks++;
}

static bool rwsem_is_contended(const typeof(((struct mm_struct *)0)->mmap_lock) *lock)
{
    /* The helper must inspect waiters with the read lock still held. */
    return lock->held && scheduled_mm->writer_queued;
}

static void mmap_read_unlock(struct mm_struct *mm)
{
    mm->mmap_lock.held = false;
    unlocks++;
    if (mm->writer_queued)
        mm->writer_runnable = true;
}

#include "../kernel/arch/lkl/kernel/ext_user/uaccess_fair.h"

#define CHECK(expr) do { checks++; if (!(expr)) { \
    fprintf(stderr, "line %d: %s\n", __LINE__, #expr); return 1; \
} } while (0)

int main(void)
{
    struct mm_struct mm = { .writer_queued = true }, other = { 0 };
    bool locked = false;
    unsigned long stamp = 0;

    scheduled_mm = &mm;
    /* A queued writer makes the atomic trylock miss; blocking read steals
     * the lock and wakes the writer, so a voluntary switch is mandatory. */
    CHECK(lkl_ext_user_atomic_lock(&mm, &locked, &stamp) == -EFAULT);
    CHECK(current->thread.ext_user_atomic_miss_mm == &mm);
    lkl_ext_user_atomic_miss_barrier_task(&mm, &current->thread.ext_user_atomic_miss_mm);
    CHECK(yields == 1 && mm.page_present && !mm.writer_queued);
    CHECK(locks == 1 && unlocks == 1 && !mm.mmap_lock.held);
    CHECK(current->thread.ext_user_atomic_miss_mm == NULL);
    CHECK(lkl_ext_user_atomic_lock(&mm, &locked, &stamp) == 0 && locked);
    lkl_ext_user_atomic_unlock(&mm, locked, stamp);
    CHECK(locks == unlocks && yields == 1);

    /* A read lock that actually blocked already switched to the writer:
     * scheduling twice would waste a switch for every real contention. */
    mm = (struct mm_struct){ .writer_held = true, .writer_queued = true };
    CHECK(lkl_ext_user_atomic_lock(&mm, &locked, &stamp) == -EFAULT);
    lkl_ext_user_atomic_miss_barrier_task(&mm, &current->thread.ext_user_atomic_miss_mm);
    CHECK(blocked == 1 && yields == 2 && mm.page_present);
    CHECK(locks == unlocks);

    /* Only an atomic miss on the same mm triggers the barrier. */
    mm = (struct mm_struct){ .writer_queued = true };
    CHECK(lkl_ext_user_atomic_lock(&mm, &locked, &stamp) == -EFAULT);
    lkl_ext_user_atomic_miss_barrier_task(&other, &current->thread.ext_user_atomic_miss_mm);
    CHECK(current->thread.ext_user_atomic_miss_mm == &mm && yields == 2);
    lkl_ext_user_atomic_miss_barrier_task(&mm, &current->thread.ext_user_atomic_miss_mm);
    CHECK(yields == 3 && locks == unlocks);
    lkl_ext_user_atomic_miss_barrier_task(&mm, &current->thread.ext_user_atomic_miss_mm);
    CHECK(yields == 3);

    printf("{\"test\":\"uaccess_fair_smp_host\",\"checks\":%u}\n", checks);
    return 0;
}
