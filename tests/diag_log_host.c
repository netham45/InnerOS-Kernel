/*
 * diag_log_host.c - the entry-path -EIO diagnostics (kernel/arch/lkl/kernel/ext_user/diag_log.h compiled as-is against stubs).
 *
 * Covers: FIFO order, capacity, overflow (the NEWEST record is dropped and counted, nothing earlier is lost), wrap-around, drain-then-reuse, a
 * concurrent producer/consumer under a real lock with exact accounting (recorded == popped, recorded + drops == attempts), and the exact text of the two
 * lines the deferred printer emits (the former pr_emerg() lines of entry.c); the two lease-less stages emit nothing.  The glue in entry.c (counters,
 * raw spinlock, schedule_work, ratelimit) runs in a VM: SNAPSHOT ext-user entry_diag_*.
 */
#include <pthread.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

typedef uint32_t u32;
typedef uint64_t u64;
typedef int64_t s64;

static char out[1024];
static void kfmt(const char *fmt, ...)
{
	va_list ap;

	va_start(ap, fmt);
	vsnprintf(out + strlen(out), sizeof(out) - strlen(out), fmt, ap);
	va_end(ap);
}
#define LKL_DIAG_PRINTK(...) kfmt(__VA_ARGS__)
#include "../kernel/arch/lkl/kernel/ext_user/diag_log.h"

static int g_checks, g_fail;
#define CHECK(c) do { g_checks++; if (!(c)) { g_fail++; fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)

static struct lkl_diag_rec mk(u32 n)
{
	struct lkl_diag_rec r = { .syscall = 100 + n, .result = -(s64)n, .action = -5, .pid = 1000 + n, .stage = n & 1u };
	return r;
}

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static struct lkl_diag_ring ring;
static u64 attempts, popped;
static int done;

static void *producer(void *arg)
{
	(void)arg;
	for (u32 i = 0; i < 200000; i++) {
		struct lkl_diag_rec r = mk(i);

		pthread_mutex_lock(&lock);
		lkl_diag_ring_push(&ring, &r);
		attempts++;
		pthread_mutex_unlock(&lock);
	}
	__atomic_store_n(&done, 1, __ATOMIC_RELEASE);
	return NULL;
}

static void *consumer(void *arg)
{
	struct lkl_diag_rec r;
	u64 last_pid = 0;

	(void)arg;
	for (;;) {
		int got;

		pthread_mutex_lock(&lock);
		got = lkl_diag_ring_pop(&ring, &r);
		if (got)
			popped++;
		pthread_mutex_unlock(&lock);
		if (got) {
			CHECK(r.pid >= last_pid || last_pid == 0 || r.pid < 1000);   /* survivors stay in order (ids only grow) */
			last_pid = r.pid;
		} else if (__atomic_load_n(&done, __ATOMIC_ACQUIRE)) {
			pthread_mutex_lock(&lock);
			got = lkl_diag_ring_pop(&ring, &r);
			if (got)
				popped++;
			pthread_mutex_unlock(&lock);
			if (!got)
				return NULL;
		}
	}
}

int main(void)
{
	struct lkl_diag_ring r;
	struct lkl_diag_rec rec;
	pthread_t p, c;
	u32 i;

	memset(&r, 0, sizeof(r));
	CHECK(!lkl_diag_ring_pop(&r, &rec));
	for (i = 0; i < LKL_DIAG_SLOTS; i++) { rec = mk(i); CHECK(lkl_diag_ring_push(&r, &rec) == 1); }
	rec = mk(99); CHECK(lkl_diag_ring_push(&r, &rec) == 0);                       /* full: the newest is lost and counted */
	CHECK(r.drops == 1 && r.recorded == LKL_DIAG_SLOTS);
	for (i = 0; i < LKL_DIAG_SLOTS; i++) { CHECK(lkl_diag_ring_pop(&r, &rec) == 1); CHECK(rec.pid == 1000 + i && rec.syscall == 100 + i); }
	CHECK(!lkl_diag_ring_pop(&r, &rec));
	for (i = 0; i < 5 * LKL_DIAG_SLOTS + 3; i++) {                                 /* wrap-around over many rounds */
		struct lkl_diag_rec in = mk(i);

		CHECK(lkl_diag_ring_push(&r, &in) == 1);
		CHECK(lkl_diag_ring_pop(&r, &rec) == 1 && rec.pid == in.pid && rec.result == in.result);
	}
	CHECK(r.drops == 1 && r.recorded == LKL_DIAG_SLOTS + 5 * LKL_DIAG_SLOTS + 3);

	rec = (struct lkl_diag_rec){ .syscall = 202, .result = -11, .action = -5, .pid = 77, .stage = LKL_DIAG_STAGE_POST_SYSCALL };
	out[0] = 0; lkl_diag_rec_emit(&rec);
	CHECK(strcmp(out, "ext_user_diag stage=finish_post_syscall pid=77 syscall=202 syscall_result=-11 action=-5\n") == 0);
	rec.stage = LKL_DIAG_STAGE_EXIT_TO_USER;
	out[0] = 0; lkl_diag_rec_emit(&rec);
	CHECK(strcmp(out, "ext_user_diag stage=finish_exit_to_user pid=77 syscall=202 syscall_result=-11 error=-5\n") == 0);
	rec.stage = LKL_DIAG_STAGE_SYSCALL_BEGIN; out[0] = 0; lkl_diag_rec_emit(&rec); CHECK(out[0] == 0);      /* lease-less stages are counters only */
	rec.stage = LKL_DIAG_STAGE_SYSCALL_RESULT; out[0] = 0; lkl_diag_rec_emit(&rec); CHECK(out[0] == 0);
	CHECK(LKL_DIAG_STAGES == 4);

	pthread_create(&c, NULL, consumer, NULL);
	pthread_create(&p, NULL, producer, NULL);
	pthread_join(p, NULL);
	pthread_join(c, NULL);
	CHECK(ring.recorded == popped);
	CHECK(ring.recorded + ring.drops == attempts);
	printf("{\"test\":\"diag_log_host\",\"checks\":%d,\"failures\":%d,\"recorded\":%llu,\"drops\":%llu}\n", g_checks, g_fail,
	       (unsigned long long)ring.recorded, (unsigned long long)ring.drops);
	return g_fail ? 1 : 0;
}
