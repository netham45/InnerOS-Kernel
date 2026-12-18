/*
 * Host test of kernel/arch/lkl/include/asm/irq_claim.h (compiled unchanged): a device IRQ queued to a CPU whose token holder never polls is claimed by
 * another thread, and when the owner's drain (exchange of whole status words, as drain_device_irqs does) races the claim, every queued IRQ is delivered exactly once.
 *
 *   wedged   no drain at all (the holder is asleep): the claimer alone must deliver every IRQ, each round
 *   race     owner drain and claimer run together: each IRQ delivered exactly once per round
 *
 * Build: cc -O2 -std=gnu11 -pthread -I kernel/arch/lkl/include/asm tests/irq_claim_host.c   (add -fsanitize=thread for the race run)
 */
#include <assert.h>
#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <string.h>

#include "irq_claim.h"

#define WORDS 4
#define BITS (sizeof(unsigned long) * 8)
#define NIRQ 16
#define ROUNDS 20000

static unsigned long status[WORDS];
static unsigned long index_word;
static unsigned long seen[WORDS * BITS];
static volatile int stop;
static const int irqs[NIRQ] = { 1, 5, 63, 64, 65, 100, 127, 128, 129, 190, 191, 192, 200, 250, 255, 7 };
static int bit_is_irq[WORDS * BITS];

/* The producer side of irq_mark_pending(): bitmap first, then the index. */
static void mark(int irq)
{
	__atomic_fetch_or(&status[irq / BITS], 1UL << (irq % BITS), __ATOMIC_SEQ_CST);
	__atomic_fetch_or(&index_word, 1UL << (irq / BITS), __ATOMIC_SEQ_CST);
}

static void deliver(int irq, void *arg)
{
	(void)arg;
	__atomic_fetch_add(&seen[irq], 1, __ATOMIC_SEQ_CST);
}

/* drain_device_irqs() as the kernel has it. */
static void drain(void)
{
	unsigned long index = __atomic_fetch_and(&index_word, 0, __ATOMIC_SEQ_CST);

	while (index) {
		unsigned int i = __builtin_ctzl(index);
		unsigned long word = __atomic_fetch_and(&status[i], 0, __ATOMIC_SEQ_CST);

		index &= index - 1;
		while (word) {
			deliver(i * BITS + __builtin_ctzl(word), NULL);
			word &= word - 1;
		}
	}
}

static void *claimer(void *unused)
{
	(void)unused;
	while (!__atomic_load_n(&stop, __ATOMIC_ACQUIRE)) {
		lkl_irq_claim_pending(status, __atomic_load_n(&index_word, __ATOMIC_SEQ_CST), deliver, NULL);
		sched_yield();
	}
	return NULL;
}

static void *drainer(void *unused)
{
	(void)unused;
	while (!__atomic_load_n(&stop, __ATOMIC_ACQUIRE)) {
		drain();
		sched_yield();
	}
	return NULL;
}

struct prod { int first, count; };

static void *producer(void *arg)
{
	const struct prod *p = arg;

	for (int round = 0; round < ROUNDS; round++)
		for (int k = 0; k < p->count; k++) {
			const int irq = irqs[p->first + k];
			const unsigned long want = (unsigned long)round + 1;

			mark(irq);
			while (__atomic_load_n(&seen[irq], __ATOMIC_SEQ_CST) < want)
				sched_yield();
		}
	return NULL;
}

static void run(int with_drain)
{
	pthread_t c, d, p[4];
	struct prod prod[4] = { {0, 4}, {4, 4}, {8, 4}, {12, 4} };

	memset(status, 0, sizeof(status));
	memset(seen, 0, sizeof(seen));
	index_word = 0;
	stop = 0;
	pthread_create(&c, NULL, claimer, NULL);
	if (with_drain)
		pthread_create(&d, NULL, drainer, NULL);
	for (int i = 0; i < 4; i++)
		pthread_create(&p[i], NULL, producer, &prod[i]);
	for (int i = 0; i < 4; i++)
		pthread_join(p[i], NULL);
	__atomic_store_n(&stop, 1, __ATOMIC_RELEASE);
	pthread_join(c, NULL);
	if (with_drain)
		pthread_join(d, NULL);
	for (int i = 0; i < NIRQ; i++)
		assert(seen[irqs[i]] == ROUNDS);       /* exactly once per round, none lost */
	for (unsigned i = 0; i < WORDS * BITS; i++)
		bit_is_irq[i] = 0;
	for (int i = 0; i < NIRQ; i++)
		bit_is_irq[irqs[i]] = 1;
	for (unsigned i = 0; i < WORDS * BITS; i++)
		if (!bit_is_irq[i])
			assert(seen[i] == 0);              /* nothing delivered that was never queued */
	for (int w = 0; w < WORDS; w++)
		assert(status[w] == 0);
}

int main(void)
{
	/* a claim with nothing queued delivers nothing and touches nothing */
	assert(lkl_irq_claim_pending(status, 0, deliver, NULL) == 0);
	/* the index names which words to read: an empty named word delivers nothing */
	assert(lkl_irq_claim_pending(status, 1UL << 2, deliver, NULL) == 0);
	mark(130);
	assert(lkl_irq_claim_pending(status, __atomic_load_n(&index_word, __ATOMIC_SEQ_CST), deliver, NULL) == 1);
	assert(seen[130] == 1 && status[130 / BITS] == 0);
	/* the index bit is left set: the owner's drain finds an empty word and runs nothing */
	drain();
	assert(seen[130] == 1);
	memset(seen, 0, sizeof(seen));

	run(0);
	run(1);
	puts("irq_claim: wedged owner and owner-drain race, each queued IRQ delivered exactly once");
	return 0;
}
