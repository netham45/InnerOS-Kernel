/* SPDX-License-Identifier: GPL-2.0 */
/*
 * ident_gate.h - the coherence protocol of the identity syscall fast path (getpid/gettid/getppid/getuid/geteuid/getgid/getegid
 * answered by the core without the Linux CPU lease).  Pure logic over plain integers and compiler atomics, no kernel headers:
 * tests/core_vec_ident_host.c compiles this very file.  Design and proof: docs/KERNEL_LKL_KPI.md "Identity fast path".
 *
 *   gate    one 64-bit word, a seqlock over "Linux may be changing identity state".  Even = no Linux code is running (the CPU lease
 *           is free), odd = a lease hold is open.  Every outermost lease hold is a writer interval: gate_open() runs at the grant,
 *           BEFORE any Linux code of that hold, and gate_close() at the final release, AFTER all of it (IRQs, scheduler passes,
 *           other tasks run in the hold).  Only the lease owner writes it, so the open/close stores need no RMW.
 *   snap    per task: the seven answers and the gate value they were computed for.  Published by the task's own final lease release
 *           (publish() with gen = gate_stamp(): the value the close will store) so that the snapshot is valid exactly until the
 *           next interval opens.  Readers are the task's own endpoint thread only, and it is never reading while the task is in
 *           a Linux entry, so the snapshot fields need no tearing protection; only the gate word is shared.
 *
 * A reader hits iff the gate it loads is even and equals snap.gen.  That load is the linearization point: the snapshot is the state at
 * the last final release, no Linux state changed since (a change needs an interval, an interval's first act is the odd store, and the
 * snapshot is not rewritten while its own task - the only reader - is running), and anything later is ordered after the syscall.  There
 * is no reader count and no writer wait: a reader that loses the race to an opening interval refuses and the ordinary Linux entry
 * answers, so no reader can delay the lease and no preemption of a reader can stall Linux.  The policy / return-work flags of the task
 * are checked by the caller before and after the load (the same predicate as the time table); those are not part of the snapshot.
 */
#ifndef LKL_IDENT_GATE_H
#define LKL_IDENT_GATE_H

#define LKL_IDENT_N 7

/* Index of a Linux x86-64 syscall number in snap.v[], -1 = not served. */
static inline int lkl_ident_index(unsigned int nr)
{
	switch (nr) {
	case 39:  return 0;	/* getpid:  task_tgid_vnr(current) */
	case 186: return 1;	/* gettid:  task_pid_vnr(current) */
	case 110: return 2;	/* getppid: real_parent TGID in the caller's pid namespace (0 is valid) */
	case 102: return 3;	/* getuid */
	case 107: return 4;	/* geteuid */
	case 104: return 5;	/* getgid */
	case 108: return 6;	/* getegid */
	default:  return -1;
	}
}

/* The syscall number of snap.v[i] (publisher side: the answers come from the real syscall handlers). */
static inline unsigned int lkl_ident_nr(int i)
{
	static const unsigned short nr[LKL_IDENT_N] = { 39, 186, 110, 102, 107, 104, 108 };

	return nr[i];
}

struct lkl_ident_snap {
	unsigned long long gen;		/* gate value this snapshot is valid for; 0 = never published (the gate starts at 2) */
	unsigned int v[LKL_IDENT_N];
	unsigned int want;		/* set (lease-free) by a refused reader: the next final release publishes, then clears it */
};

#define LKL_IDENT_GATE_INIT 2ull	/* even, and != 0 = "never published" */

enum {
	LKL_IDENT_OK = 0,
	LKL_IDENT_BUSY = 1,		/* a lease hold is open (gate odd) */
	LKL_IDENT_STALE = 2,		/* the snapshot is not for the current gate value (never published, or an interval ran since) */
};

/* Writer side: lease owner only. */
static inline void lkl_ident_gate_open(unsigned long long *gate)
{
	__atomic_store_n(gate, *gate + 1, __ATOMIC_SEQ_CST);
}

static inline void lkl_ident_gate_close(unsigned long long *gate)
{
	__atomic_store_n(gate, *gate + 1, __ATOMIC_SEQ_CST);
}

/* Inside an open interval: the value the close will store. */
static inline unsigned long long lkl_ident_gate_stamp(const unsigned long long *gate)
{
	return *gate + 1;
}

static inline void lkl_ident_publish(struct lkl_ident_snap *s, unsigned long long stamp, const unsigned int v[LKL_IDENT_N])
{
	int i;

	for (i = 0; i < LKL_IDENT_N; i++)
		s->v[i] = v[i];
	__atomic_store_n(&s->gen, stamp, __ATOMIC_RELEASE);
	__atomic_store_n(&s->want, 0, __ATOMIC_RELAXED);
}

/* Reader side: one atomic gate load decides; a refusal marks the snapshot `want` so the task's next final release publishes. */
static inline int lkl_ident_read(const unsigned long long *gate, struct lkl_ident_snap *s, int idx, unsigned int *val)
{
	unsigned long long g = __atomic_load_n(gate, __ATOMIC_SEQ_CST);

	if (g & 1) {
		__atomic_store_n(&s->want, 1, __ATOMIC_RELAXED);
		return LKL_IDENT_BUSY;
	}
	if (__atomic_load_n(&s->gen, __ATOMIC_ACQUIRE) != g) {
		__atomic_store_n(&s->want, 1, __ATOMIC_RELAXED);
		return LKL_IDENT_STALE;
	}
	*val = s->v[idx];
	return LKL_IDENT_OK;
}

#endif
