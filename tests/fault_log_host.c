/*
 * fault_log_host.c - the deferred segfault report ring (kernel/arch/lkl/kernel/ext_user/fault_log.h compiled as-is against stubs).
 *
 * Covers: FIFO order, ring capacity, overflow (the newest record is dropped and counted, nothing earlier is lost), wrap-around over many
 * rounds, drain-then-reuse, concurrent producer/consumer under a real lock with exact accounting (recorded == popped, recorded + drops ==
 * attempts), and the exact x86 text of every line the emitter prints (segfault / trap variants, with and without VMA and code bytes, pid 1
 * level).  The glue in signal.c (trylock, dentry name, work item, ratelimit) is proven in a VM: a crashing guest program still produces the
 * dmesg line (scripts/..., see docs/KERNEL_LKL_KPI.md "Deferred fault report").
 */
#include <pthread.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

typedef uint8_t u8;
typedef uint32_t u32;
typedef uint64_t u64;

#define LKL_FAULT_EMERG "<0>"
#define LKL_FAULT_INFO "<6>"
#define LKL_FAULT_ERR "<3>"

/* A tiny formatter for exactly the specifiers fault_log.h uses: %s %d %u %x %lx %llx %px %*ph. */
static char out[4096];
static size_t outn;
static void emit_str(const char *s) { size_t n = strlen(s); if (outn + n < sizeof(out)) { memcpy(out + outn, s, n); outn += n; out[outn] = 0; } }
static void kfmt(const char *fmt, ...)
{
	va_list ap;
	char tmp[96];

	va_start(ap, fmt);
	for (; *fmt; fmt++) {
		if (*fmt != '%') { char c[2] = { *fmt, 0 }; emit_str(c); continue; }
		fmt++;
		if (fmt[0] == 's') { emit_str(va_arg(ap, const char *)); }
		else if (fmt[0] == 'd') { snprintf(tmp, sizeof tmp, "%d", va_arg(ap, int)); emit_str(tmp); }
		else if (fmt[0] == 'u') { snprintf(tmp, sizeof tmp, "%u", va_arg(ap, unsigned)); emit_str(tmp); }
		else if (fmt[0] == '#' && fmt[1] == 'x') { snprintf(tmp, sizeof tmp, "%#x", va_arg(ap, unsigned)); emit_str(tmp); fmt++; }
		else if (fmt[0] == '#' && fmt[1] == 'l' && fmt[2] == 'l' && fmt[3] == 'x') { snprintf(tmp, sizeof tmp, "%#llx", va_arg(ap, unsigned long long)); emit_str(tmp); fmt += 3; }
		else if (fmt[0] == 'x') { snprintf(tmp, sizeof tmp, "%x", va_arg(ap, unsigned)); emit_str(tmp); }
		else if (fmt[0] == 'l' && fmt[1] == 'x') { snprintf(tmp, sizeof tmp, "%lx", va_arg(ap, unsigned long)); emit_str(tmp); fmt++; }
		else if (fmt[0] == 'l' && fmt[1] == 'l' && fmt[2] == 'x') { snprintf(tmp, sizeof tmp, "%llx", va_arg(ap, unsigned long long)); emit_str(tmp); fmt += 2; }
		else if (fmt[0] == 'p' && fmt[1] == 'x') { snprintf(tmp, sizeof tmp, "%016lx", (unsigned long)va_arg(ap, void *)); emit_str(tmp); fmt++; }
		else if (fmt[0] == '*' && fmt[1] == 'p' && fmt[2] == 'h') {
			int n = va_arg(ap, int); const u8 *b = va_arg(ap, const u8 *); int i;
			for (i = 0; i < n; i++) { snprintf(tmp, sizeof tmp, "%s%02x", i ? " " : "", b[i]); emit_str(tmp); }
			fmt += 2;
		}
		else if (fmt[0] == '%') emit_str("%");
		else emit_str("?");
	}
	va_end(ap);
}
#define LKL_FAULT_PRINTK(...) kfmt(__VA_ARGS__)
#define LKL_FAULT_PRINTK_CONT(...) kfmt(__VA_ARGS__)
#include "../kernel/arch/lkl/kernel/ext_user/fault_log.h"

static int g_checks, g_fail;
#define CHECK(c) do { g_checks++; if (!(c)) { g_fail++; fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)

static struct lkl_fault_rec mk(u32 n)
{
	struct lkl_fault_rec r;

	memset(&r, 0, sizeof(r));
	r.address = 0x1000 + n;
	r.ip = 0x400000 + n;
	r.sp = 0x7ffe0000 + n;
	r.pid = 100 + n;
	r.error = n & 7;
	r.trap = 14;
	r.flags = LKL_FAULT_F_SEGV;
	snprintf(r.comm, sizeof r.comm, "prog%u", n);
	return r;
}

static void test_fifo_overflow(void)
{
	static struct lkl_fault_ring ring;
	struct lkl_fault_rec r, o;
	u32 i, round;

	memset(&ring, 0, sizeof ring);
	CHECK(!lkl_fault_ring_pop(&ring, &o));
	for (i = 0; i < LKL_FAULT_LOG_SLOTS; i++) { r = mk(i); CHECK(lkl_fault_ring_push(&ring, &r) == 1); }
	r = mk(99);
	CHECK(lkl_fault_ring_push(&ring, &r) == 0);          /* full: the NEWEST is lost ... */
	CHECK(lkl_fault_ring_push(&ring, &r) == 0);
	CHECK(ring.recorded == LKL_FAULT_LOG_SLOTS && ring.drops == 2);
	for (i = 0; i < LKL_FAULT_LOG_SLOTS; i++) {          /* ... and nothing earlier, in arrival order */
		CHECK(lkl_fault_ring_pop(&ring, &o) == 1 && o.pid == 100 + i && o.address == 0x1000 + i && !strcmp(o.comm, mk(i).comm));
	}
	CHECK(!lkl_fault_ring_pop(&ring, &o));
	/* wrap-around: many fill/partial-drain rounds across the u32 index space */
	for (round = 0; round < 1000; round++) {
		u32 n = 1 + round % LKL_FAULT_LOG_SLOTS, k;

		for (k = 0; k < n; k++) { r = mk(round * 20 + k); CHECK(lkl_fault_ring_push(&ring, &r) == 1); }
		for (k = 0; k < n; k++) { CHECK(lkl_fault_ring_pop(&ring, &o) == 1 && o.pid == 100 + round * 20 + k); }
		CHECK(!lkl_fault_ring_pop(&ring, &o));
	}
	/* indices near the u32 wrap keep working */
	ring.head = ring.tail = 0xfffffffeu;
	for (i = 0; i < 5; i++) { r = mk(i); CHECK(lkl_fault_ring_push(&ring, &r) == 1); }
	for (i = 0; i < 5; i++) CHECK(lkl_fault_ring_pop(&ring, &o) == 1 && o.pid == 100 + i);
	CHECK(ring.head == ring.tail);
}

static void check_emit(const struct lkl_fault_rec *r, const char *want)
{
	outn = 0; out[0] = 0;
	lkl_fault_rec_emit(r);
	if (strcmp(out, want)) fprintf(stderr, "emit mismatch:\n got: %s\nwant: %s\n", out, want);
	CHECK(!strcmp(out, want));
}

static void test_emit(void)
{
	struct lkl_fault_rec r = mk(3);

	/* x86 page fault, VMA and code known */
	r.flags |= LKL_FAULT_F_VMA | LKL_FAULT_F_CODE;
	snprintf(r.vma_name, sizeof r.vma_name, "libc.so.6");
	r.vma_start = 0x7f0000000000ull; r.vma_len = 0x1a0000;
	{ int i; for (i = 0; i < 32; i++) r.code[i] = (u8)(i * 7); }
	check_emit(&r, "<6>prog3[103]: segfault at 1003 ip 0000000000400003 sp 000000007ffe0003 error 3 in libc.so.6[7f0000000000+1a0000]\n"
		       "<6>Code: 00 07 0e 15 1c 23 2a 31 38 3f 46 4d 54 5b 62 69 70 77 7e 85 8c 93 9a a1 a8 af b6 bd c4 cb d2 d9\n");
	/* pid 1 reports at KERN_EMERG, no VMA, no code bytes */
	r = mk(0); r.pid = 1; r.flags = LKL_FAULT_F_SEGV | LKL_FAULT_F_INIT;
	check_emit(&r, "<0>prog0[1]: segfault at 1000 ip 0000000000400000 sp 000000007ffe0000 error 0\n"
		       "<0>Code: Unable to access opcode bytes at 00000000003ffff0.\n");
	/* a refused projection MAP (mm_fault.inc) keeps its old text, at KERN_ERR */
	r = mk(7); r.flags = LKL_FAULT_F_MAPREF; r.error = (u32)-5; r.trap = 0x2; r.address = 0x7f1234560000ull;
	check_emit(&r, "<3>LKL projection MAP refused: error -5 prot 0x2 addr 0x7f1234560000 pid 107\n");
	/* a SIGBUS cause (Xorg handles SIGBUS itself, so the kernel otherwise says nothing): cause errno, the last rehome refusal and its vm_flags/pfn */
	r = mk(9); r.flags = LKL_FAULT_F_SIGBUS; r.error = (u32)-95; r.trap = 6; r.ip = 0x10000000ull; r.sp = 0x7e8c3ull; r.address = 0x7f78c3639000ull;
	check_emit(&r, "<3>LKL SIGBUS: prog9[109] addr 0x7f78c3639000 cause -95 refusal why 6 vm_flags 0x10000000 pfn 0x7e8c3\n");
	/* a non-page-fault trap uses the traps: form */
	r = mk(5); r.trap = 13; r.flags = LKL_FAULT_F_CODE; memset(r.code, 0xcc, sizeof r.code);
	check_emit(&r, "<6>traps: prog5[105] trap 13 ip:400005 sp:7ffe0005 error:5\n"
		       "<6>Code: cc cc cc cc cc cc cc cc cc cc cc cc cc cc cc cc cc cc cc cc cc cc cc cc cc cc cc cc cc cc cc cc\n");
}

/* One producer thread (the fault path, under the lease) and one consumer (the work item), both through the ring lock. */
static pthread_mutex_t lk = PTHREAD_MUTEX_INITIALIZER;
static struct lkl_fault_ring cring;
static int producing = 1;
static u64 popped, produced_attempts, order_errors;

static void *producer(void *a)
{
	u32 i;

	(void)a;
	for (i = 0; i < 2000000; i++) {
		struct lkl_fault_rec r = mk(i);
		int ok;

		pthread_mutex_lock(&lk);
		ok = lkl_fault_ring_push(&cring, &r);
		pthread_mutex_unlock(&lk);
		(void)ok;
		produced_attempts++;
	}
	__atomic_store_n(&producing, 0, __ATOMIC_SEQ_CST);
	return NULL;
}
static void *consumer(void *a)
{
	struct lkl_fault_rec o;
	u32 last = 0;
	int first = 1;

	(void)a;
	for (;;) {
		int got;

		pthread_mutex_lock(&lk);
		got = lkl_fault_ring_pop(&cring, &o);
		pthread_mutex_unlock(&lk);
		if (got) {
			u32 id = o.pid - 100;
			if (!first && id <= last) order_errors++;      /* arrival order, with gaps where the ring was full */
			if (o.address != 0x1000 + id || o.ip != 0x400000 + id) order_errors++;     /* records are never torn */
			last = id; first = 0; popped++;
		} else if (!__atomic_load_n(&producing, __ATOMIC_SEQ_CST)) {
			pthread_mutex_lock(&lk);
			got = lkl_fault_ring_pop(&cring, &o);
			pthread_mutex_unlock(&lk);
			if (!got) break;
			popped++;
		}
	}
	return NULL;
}
static void test_concurrent(void)
{
	pthread_t p, c;

	memset(&cring, 0, sizeof cring);
	pthread_create(&c, NULL, consumer, NULL);
	pthread_create(&p, NULL, producer, NULL);
	pthread_join(p, NULL);
	pthread_join(c, NULL);
	CHECK(popped == cring.recorded);                          /* everything stored was delivered exactly once */
	CHECK(cring.recorded + cring.drops == produced_attempts); /* everything else was counted as dropped */
	CHECK(order_errors == 0 && cring.head == cring.tail);
	fprintf(stderr, "concurrent: attempts=%llu recorded=%llu drops=%llu\n", (unsigned long long)produced_attempts, (unsigned long long)cring.recorded, (unsigned long long)cring.drops);
}

int main(void)
{
	test_fifo_overflow();
	test_emit();
	test_concurrent();
	printf("{\"test\":\"fault_log_host\",\"checks\":%d,\"failures\":%d,\"exit\":%d}\n", g_checks, g_fail, g_fail != 0);
	return g_fail != 0;
}
