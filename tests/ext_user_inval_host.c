/*
 * Host test of kernel/arch/lkl/kernel/ext_user/inval_ranges.h: which addresses a page fault may map while others are being invalidated, and that a fault gets its turn while
 * several threads swap the program's other pages out without a pause.
 */
#define _GNU_SOURCE
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <time.h>
#include <unistd.h>

typedef uint32_t u32;
#define READ_ONCE(x) __atomic_load_n(&(x), __ATOMIC_RELAXED)
#define WRITE_ONCE(x, v) __atomic_store_n(&(x), (v), __ATOMIC_RELAXED)
#define smp_load_acquire(p) __atomic_load_n((p), __ATOMIC_ACQUIRE)
#define smp_store_release(p, v) __atomic_store_n((p), (v), __ATOMIC_RELEASE)
#define __ffs(x) ((unsigned int)__builtin_ctzl(x))
#define ffz(x) ((unsigned int)__builtin_ctzl(~(unsigned long)(x)))
#include "../kernel/arch/lkl/kernel/ext_user/inval_ranges.h"

static int checks, fails;
#define CHECK(c) do { checks++; if (!(c)) { fails++; printf("FAIL line %d: %s\n", __LINE__, #c); } } while (0)

#define PG 4096ul

static void rules(void)
{
	struct lkl_inval_ranges r = { 0 };
	unsigned int i;

	CHECK(!lkl_inval_overlaps(&r, 0, ~0ul));
	lkl_inval_begin(&r, 4 * PG, 6 * PG);
	CHECK(!lkl_inval_overlaps(&r, 3 * PG, 4 * PG));
	CHECK(lkl_inval_overlaps(&r, 4 * PG, 5 * PG));
	CHECK(lkl_inval_overlaps(&r, 5 * PG, 6 * PG));
	CHECK(!lkl_inval_overlaps(&r, 6 * PG, 7 * PG));
	CHECK(lkl_inval_overlaps(&r, 0, 512 * PG));
	/* the same range twice: free only when both have ended */
	lkl_inval_begin(&r, 4 * PG, 6 * PG);
	lkl_inval_end(&r, 4 * PG, 6 * PG);
	CHECK(lkl_inval_overlaps(&r, 4 * PG, 5 * PG));
	lkl_inval_end(&r, 4 * PG, 6 * PG);
	CHECK(!lkl_inval_overlaps(&r, 0, ~0ul));

	/* more at once than there are slots: every address waits until the surplus has ended, in whatever order they end */
	for (i = 0; i < LKL_INVAL_SLOTS + 2; i++)
		lkl_inval_begin(&r, i * PG, (i + 1) * PG);
	CHECK(lkl_inval_overlaps(&r, 1000 * PG, 1001 * PG));
	lkl_inval_end(&r, 0, PG);
	CHECK(lkl_inval_overlaps(&r, 1000 * PG, 1001 * PG));
	lkl_inval_end(&r, LKL_INVAL_SLOTS * PG, (LKL_INVAL_SLOTS + 1) * PG);
	lkl_inval_end(&r, (LKL_INVAL_SLOTS + 1) * PG, (LKL_INVAL_SLOTS + 2) * PG);
	CHECK(!lkl_inval_overlaps(&r, 1000 * PG, 1001 * PG));
	CHECK(!lkl_inval_overlaps(&r, 0, PG));
	for (i = 1; i < LKL_INVAL_SLOTS; i++) {
		CHECK(lkl_inval_overlaps(&r, i * PG, (i + 1) * PG));
		lkl_inval_end(&r, i * PG, (i + 1) * PG);
		CHECK(!lkl_inval_overlaps(&r, i * PG, (i + 1) * PG));
	}
	CHECK(!lkl_inval_overlaps(&r, 0, ~0ul));
}

/* Reclaim from several CPUs: each thread has one page after another under way for 100 us, with next to nothing between two. */
#define RECLAIMERS 6
static struct lkl_inval_ranges live;
static unsigned int count;		/* what a fault used to wait for: no invalidation at all */
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t wait_any = PTHREAD_COND_INITIALIZER;
static atomic_int stop;

static void nap(long us)
{
	nanosleep(&(struct timespec){ us / 1000000, us % 1000000 * 1000 }, NULL);
}

static void *reclaim(void *arg)
{
	unsigned long page = (1 + (unsigned long)(uintptr_t)arg) << 20;

	while (!stop) {
		page += PG;
		pthread_mutex_lock(&lock);
		lkl_inval_begin(&live, page, page + PG);
		count++;
		pthread_mutex_unlock(&lock);
		nap(100);
		pthread_mutex_lock(&lock);
		lkl_inval_end(&live, page, page + PG);
		count--;
		pthread_cond_broadcast(&wait_any);
		pthread_mutex_unlock(&lock);
	}
	return NULL;
}

/* How many of the faults had to give up after 50 ms, on a page nobody invalidates. */
static int faults(bool ranges, int n)
{
	int late = 0;

	while (n--) {
		struct timespec end;

		clock_gettime(CLOCK_REALTIME, &end);
		end.tv_nsec += 50000000;
		end.tv_sec += end.tv_nsec / 1000000000;
		end.tv_nsec %= 1000000000;
		pthread_mutex_lock(&lock);
		while (ranges ? lkl_inval_overlaps(&live, 0, PG) : count != 0)
			if (pthread_cond_timedwait(&wait_any, &lock, &end)) {
				late++;
				break;
			}
		pthread_mutex_unlock(&lock);
		nap(500);
	}
	return late;
}

int main(void)
{
	pthread_t t[RECLAIMERS];
	int before, after;

	rules();
	for (long i = 0; i < RECLAIMERS; i++)
		pthread_create(&t[i], NULL, reclaim, (void *)i);
	nap(5000);
	before = faults(false, 40);
	after = faults(true, 40);
	stop = 1;
	for (int i = 0; i < RECLAIMERS; i++)
		pthread_join(t[i], NULL);
	CHECK(after == 0);
	CHECK(!lkl_inval_overlaps(&live, 0, ~0ul));
	printf("{\"test\":\"ext_user_inval_host\",\"checks\":%d,\"failures\":%d,\"faults\":40,\"late_waiting_for_any\":%d,\"late_waiting_for_own\":%d}\n", checks, fails, before, after);
	return fails != 0;
}
