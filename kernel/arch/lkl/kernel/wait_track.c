// SPDX-License-Identifier: GPL-2.0
/*
 * Runnable-wait tracker (see asm/wait_track.h): a lock-free table of the tasks that wait on a runqueue, and a snapshot that reads only that table.
 *
 * Slot protocol.  pid == 0: free.  pid == RESERVED: being filled.  Otherwise the slot belongs to that pid.  add() reserves a free slot of the pid's probe window with
 * cmpxchg(0 -> RESERVED), fills the fields, then publishes the pid with a release store; del() clears the pid with cmpxchg(pid -> 0).  The snapshot reads pid (acquire), the
 * fields, and the pid again: a slot that changed in between is skipped.  A task is enqueued and dequeued under its runqueue lock, so add/del of one pid never race each other.
 * A window with no free slot counts in `dropped` and the task is simply not tracked (reported as a coverage failure, never silently).
 */
#include <linux/sched.h>
#include <linux/atomic.h>
#include <linux/string.h>
#include <asm/cpu_acct.h>
#include <asm/wait_track.h>
static_assert(sizeof(struct lkl_wait_track_snap) == 688, "mirrored by core/entry/wakewd.c struct k_wt_snap");

#define LKL_WT_SLOTS	512u
#define LKL_WT_PROBE	8u
#define LKL_WT_RESERVED	0xffffffffu

#ifdef CONFIG_SCHED_INFO
static struct lkl_wt_slot {
	u32 pid;
	u32 tgid;
	u32 cpu;
	u32 seq;			/* even = stable; add() makes it odd while it rewrites the fields: a reader that saw the same even value before and after has an untorn entry (pid equality alone cannot tell delete + re-add of the same pid) */
	u64 tsc;
	char comm[16];
} lkl_wt[LKL_WT_SLOTS];
/* Written under the CPU lease (add), read by the lease-free snapshot: a plain u64 with compiler atomics.  A kernel atomic64_t is lib/atomic64.c on UP, i.e. local_irq_save/restore of the one global
 * irqs_enabled flag, which the snapshot's host thread must never touch (docs/KERNEL_LKL_KPI.md "Host-called Linux helpers and the CPU lease"). */
static u64 lkl_wt_dropped;

static inline u32 lkl_wt_hash(u32 pid)
{
	return (pid * 0x9E3779B1u) >> (32 - 9);	/* 9 bits = LKL_WT_SLOTS */
}

/* Rewrite the payload of a slot under the sequence protocol (odd while rewriting, even + release when stable).  The caller owns the slot: either it just reserved it, or the slot is
 * this pid's and add/del of one pid are serialised by its runqueue lock. */
static void lkl_wt_fill(struct lkl_wt_slot *s, struct task_struct *p)
{
	u32 seq = READ_ONCE(s->seq);
	unsigned int c;

	WRITE_ONCE(s->seq, seq + 1);
	smp_wmb();
	WRITE_ONCE(s->tgid, (u32)READ_ONCE(p->tgid));
	WRITE_ONCE(s->cpu, (u32)task_cpu(p));
	WRITE_ONCE(s->tsc, lkl_cpu_acct_tsc());
	for (c = 0; c < sizeof(s->comm); c++)
		WRITE_ONCE(s->comm[c], READ_ONCE(p->comm[c]));
	smp_store_release(&s->seq, seq + 2);
}

void lkl_wait_track_add(struct task_struct *p)
{
	u32 pid = (u32)READ_ONCE(p->pid), h, i;

	if (!pid)					/* idle tasks and the boot swapper */
		return;
	h = lkl_wt_hash(pid);
	for (i = 0; i < LKL_WT_PROBE; i++) {
		struct lkl_wt_slot *s = &lkl_wt[(h + i) & (LKL_WT_SLOTS - 1)];

		if (READ_ONCE(s->pid) == pid) {
			/* Present already.  Every correct pairing deletes before it adds again, so this is a leftover of a path that stopped waiting without a delete: the task is
			 * queued NOW, restart its stamp instead of reporting the age of a wait that ended long ago.  Own the slot first (pid -> RESERVED): the sequence number only
			 * excludes readers, and a concurrent del of this pid could free the slot for another pid's add while we rewrite it. */
			if (cmpxchg(&s->pid, pid, LKL_WT_RESERVED) != pid)
				break;			/* deleted under us: insert as a new entry below */
			lkl_wt_fill(s, p);
			smp_store_release(&s->pid, pid);
			return;
		}
	}
	for (i = 0; i < LKL_WT_PROBE; i++) {
		struct lkl_wt_slot *s = &lkl_wt[(h + i) & (LKL_WT_SLOTS - 1)];

		if (READ_ONCE(s->pid) != 0 || cmpxchg(&s->pid, 0, LKL_WT_RESERVED) != 0)
			continue;
		lkl_wt_fill(s, p);
		smp_store_release(&s->pid, pid);
		return;
	}
	__atomic_fetch_add(&lkl_wt_dropped, 1, __ATOMIC_RELAXED);
}

/* prepare_task_switch(): prev leaves the CPU, next arrives.  prev waits for a CPU only when it is still queued (on_rq) and runnable: a native endpoint that is "parked" (running
 * outside Linux; SMP removes it from the runqueue but leaves it TASK_RUNNING) is neither, and must not enter the table. */
void lkl_wait_track_switch(struct task_struct *prev, bool prev_waits, struct task_struct *next, bool next_is_idle)
{
	if (prev_waits)
		lkl_wait_track_add(prev);
	if (!next_is_idle)
		lkl_wait_track_del(next);
}

void lkl_wait_track_del(struct task_struct *p)
{
	u32 pid = (u32)READ_ONCE(p->pid), h, i;

	if (!pid)
		return;
	h = lkl_wt_hash(pid);
	for (i = 0; i < LKL_WT_PROBE; i++) {
		struct lkl_wt_slot *s = &lkl_wt[(h + i) & (LKL_WT_SLOTS - 1)];

		if (READ_ONCE(s->pid) == pid) {
			cmpxchg(&s->pid, pid, 0);
			return;
		}
	}
}
#endif /* CONFIG_SCHED_INFO */

/* Called by the core's wake watchdog thread on a host thread that holds no CPU token: only this file's table is read. */
int notrace __no_profile __no_kcsan __no_sanitize_coverage
lkl_wait_track_snapshot(struct lkl_wait_track_snap *out, u64 min_age_tsc, u32 start)
{
	unsigned int n;

	if (!out)
		return -EINVAL;
	memset(out, 0, sizeof(*out));
	out->version = 1;
	out->slots = LKL_WT_SLOTS;
#ifdef CONFIG_SCHED_INFO
	{
		u64 now = lkl_cpu_acct_tsc();

		out->now_tsc = now;
		out->dropped = __atomic_load_n(&lkl_wt_dropped, __ATOMIC_RELAXED);
		if (start >= LKL_WT_SLOTS)
			start = 0;
		for (n = 0; n < LKL_WT_SLOTS; n++) {
			struct lkl_wt_slot *s = &lkl_wt[n];
			struct lkl_wait_track_entry e;
			u32 pid, seq;
			u64 tsc, age;
			unsigned int c;

			pid = smp_load_acquire(&s->pid);
			seq = smp_load_acquire(&s->seq);
			if (pid == 0 || pid == LKL_WT_RESERVED || (seq & 1))
				continue;
			e.pid = pid;
			e.tgid = READ_ONCE(s->tgid);
			e.cpu = READ_ONCE(s->cpu);
			e.pad = 0;
			tsc = READ_ONCE(s->tsc);
#ifdef LKL_WAIT_TRACK_TEST_HOOK
			LKL_WAIT_TRACK_TEST_HOOK(n);		/* host test only: a writer interleaves between the payload reads */
#endif
			for (c = 0; c < sizeof(e.comm); c++)
				e.comm[c] = READ_ONCE(s->comm[c]);
			smp_rmb();
			if (READ_ONCE(s->pid) != pid || READ_ONCE(s->seq) != seq)	/* deleted, re-added or being rewritten under us: skip, the next snapshot sees its successor */
				continue;
			age = now > tsc ? now - tsc : 0;
			e.age_tsc = age;
			out->tracked++;
			if (age > out->max_age_tsc)
				out->max_age_tsc = age;
			if (age >= min_age_tsc) {
				out->over++;
				if (n >= start && out->count < LKL_WAIT_TRACK_MAX) {
					out->e[out->count++] = e;
					if (out->count == LKL_WAIT_TRACK_MAX)
						out->next = (n + 1) & (LKL_WT_SLOTS - 1);	/* 0 when that was the last slot: the sweep is complete */
				}
			}
		}
	}
#else
	(void)n;
	(void)start;
	(void)start;
	(void)min_age_tsc;
#endif
	return 0;
}
