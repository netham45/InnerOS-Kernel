/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_LKL_IRQ_CLAIM_H
#define _ASM_LKL_IRQ_CLAIM_H

/*
 * Device IRQs queued to one CPU sit in that CPU's status bitmap until its
 * token holder drains it (drain_device_irqs() exchanges whole words to 0).
 * A holder that never reaches a poll point strands them: Linux delivers a
 * device IRQ to any online CPU in its affinity mask, so another CPU must be
 * able to take them.
 *
 * Claim every bit currently set under @index, one bit at a time, and hand
 * each claimed irq to @deliver. A bit is claimed by the atomic AND that
 * clears it: the drain's exchange and this claim cannot both see it, so each
 * queued IRQ is delivered exactly once whichever side wins. The index bit is
 * left set (an empty word is a no-op for the drain), and a bit queued after
 * the snapshot is picked up by the next call or by the owner.
 *
 * Returns the number of IRQs claimed. Shared with the host test.
 */
static inline unsigned int lkl_irq_claim_pending(unsigned long *status,
						 unsigned long index,
						 void (*deliver)(int irq, void *arg),
						 void *arg)
{
	const unsigned int bits = sizeof(unsigned long) * 8;
	unsigned int claimed = 0;

	while (index) {
		unsigned int i = __builtin_ctzl(index);
		unsigned long word = __atomic_load_n(&status[i], __ATOMIC_RELAXED);

		index &= index - 1;
		while (word) {
			unsigned int b = __builtin_ctzl(word);
			unsigned long bit = 1UL << b;

			word &= word - 1;
			if (!(__atomic_fetch_and(&status[i], ~bit,
						 __ATOMIC_SEQ_CST) & bit))
				continue;
			claimed++;
			deliver(i * bits + b, arg);
		}
	}
	return claimed;
}

#endif /* _ASM_LKL_IRQ_CLAIM_H */
