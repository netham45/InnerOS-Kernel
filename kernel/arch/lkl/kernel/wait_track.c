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
static atomic64_t lkl_wt_dropped = ATOMIC64_INIT(0);

static inline u32 lkl_wt_hash(u32 pid)
{
	return (pid * 0x9E3779B1u) >> (32 - 9);	/* 9 bits = LKL_WT_SLOTS */
}

void lkl_wait_track_add(struct task_struct *p)
{
	u32 pid = (u32)READ_ONCE(p->pid), h, i;

	if (!pid)					/* idle tasks and the boot swapper */
		return;
	h = lkl_wt_hash(pid);
	for (i = 0; i < LKL_WT_PROBE; i++)
		if (READ_ONCE(lkl_wt[(h + i) & (LKL_WT_SLOTS - 1)].pid) == pid)
			return;				/* queued already: keep the older stamp */
	for (i = 0; i < LKL_WT_PROBE; i++) {
		struct lkl_wt_slot *s = &lkl_wt[(h + i) & (LKL_WT_SLOTS - 1)];
		unsigned int c;

		if (READ_ONCE(s->pid) != 0 || cmpxchg(&s->pid, 0, LKL_WT_RESERVED) != 0)
			continue;
		{
			u32 seq = READ_ONCE(s->seq);

			WRITE_ONCE(s->seq, seq + 1);
			smp_wmb();
			WRITE_ONCE(s->tgid, (u32)READ_ONCE(p->tgid));
			WRITE_ONCE(s->cpu, (u32)task_cpu(p));
			WRITE_ONCE(s->tsc, lkl_cpu_acct_tsc());
			for (c = 0; c < sizeof(s->comm); c++)
				WRITE_ONCE(s->comm[c], READ_ONCE(p->comm[c]));
			smp_store_release(&s->seq, seq + 2);
		}
		smp_store_release(&s->pid, pid);
		return;
	}
	atomic64_inc(&lkl_wt_dropped);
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
		out->dropped = (u64)atomic64_read(&lkl_wt_dropped);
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
