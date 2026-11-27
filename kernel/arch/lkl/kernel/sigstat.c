// SPDX-License-Identifier: GPL-2.0
/*
 * sigstat.c - how long a signal waits between "queued for a thread" and "dequeued by that thread in Linux" (default off, /proc/lkl_sigstat).
 *
 * A native thread that is running user code takes a signal only when it next enters Linux: the host must kick it (and FreeBSD must schedule it) first.  Under CPU
 * oversubscription that wait is the signal latency that Wine's thread suspend / APC (SIGUSR1) and every signal-driven runtime sees.  This records it WITHOUT
 * tracing the syscalls: complete_signal() stamps the target's slot for the signal, dequeue_signal() reads the stamp.  Tracked signals (8 slots): SIGUSR1, SIGUSR2,
 * SIGALRM, SIGCHLD, SIGPIPE, SIGTERM, SIGINT, other.  Per slot: count, count of targets that were running natively (parked) at send, sum, max, a log2(microseconds)
 * histogram (bucket k = [2^(k-1), 2^k) us, bucket 0 < 1 us, last >= 2^19 us) and the number that waited more than 10 / 100 ms.
 *
 *   echo 1 > /proc/lkl_sigstat    enable (and clear)        echo 0     disable         echo reset   clear         cat /proc/lkl_sigstat    read
 * `lkl_sigstat=1` on the kernel command line enables it from boot.  All counters are plain atomics (no lock, no printing).
 */
#include <linux/atomic.h>
#include <linux/init.h>
#include <linux/ktime.h>
#include <linux/proc_fs.h>
#include <linux/sched.h>
#include <linux/seq_file.h>
#include <linux/uaccess.h>
#include <asm/sigstat.h>

#define SLOTS 8
#define BUCKETS 21

bool lkl_sigstat_on;

static const char *const slot_name[SLOTS] = { "SIGUSR1", "SIGUSR2", "SIGALRM", "SIGCHLD", "SIGPIPE", "SIGTERM", "SIGINT", "other" };

static struct {
	atomic64_t count, native, sum_us, max_us, slow10, slow100, over_unmatched;
	atomic64_t hist[BUCKETS];
} st[SLOTS];

/* ---- spurious TIF_SIGPENDING recorder ---- */
#define RING 16
enum { K_WAKE = 1, K_EXIT = 2, K_WRITE = 4 };
static struct sigstat_ring_ent {
	u64 pc_or_val;
	u64 blocked;
	u32 kind, pid;
	char comm[16];
} ring[RING];
static atomic_t ring_idx;
static atomic64_t spurious_wake, exit_spurious, write_exit_spurious;

extern int lkl_cpu_get(void);	/* the blob's symbolization base (same convention as the census sleep PCs) */

static bool nothing_deliverable(struct task_struct *t)
{
	sigset_t a;

	if (t->jobctl & JOBCTL_PENDING_MASK)
		return false;
	sigandnsets(&a, &t->pending.signal, &t->blocked);
	if (!sigisemptyset(&a))
		return false;
	if (t->signal) {
		sigandnsets(&a, &t->signal->shared_pending.signal, &t->blocked);
		if (!sigisemptyset(&a))
			return false;
	}
	return true;
}

static void ring_add(struct task_struct *t, u32 kind, u64 val)
{
	struct sigstat_ring_ent *e = &ring[(u32)atomic_inc_return(&ring_idx) % RING];

	e->pc_or_val = val;
	e->blocked = t->blocked.sig[0];
	e->kind = kind;
	e->pid = task_pid_nr(t);
	memcpy(e->comm, t->comm, sizeof(e->comm));
}

void lkl_sigstat_note_wake(struct task_struct *t, unsigned long caller)
{
	if (!nothing_deliverable(t))
		return;
	atomic64_inc(&spurious_wake);
	ring_add(t, K_WAKE, (u64)caller - (u64)(unsigned long)&lkl_cpu_get);
}

void lkl_sigstat_note_exit_flag(struct task_struct *t)
{
	if (!nothing_deliverable(t))
		return;
	atomic64_inc(&exit_spurious);
}

/* write/writev (x86-64 1/20, ia32 4/146) returned with the flag set and nothing deliverable: the partial-write signature */
void lkl_sigstat_note_syscall_exit(struct task_struct *t, long nr, long result)
{
	if ((nr != 1 && nr != 20 && nr != 4 && nr != 146) || result <= 0)
		return;
	if (!test_tsk_thread_flag(t, TIF_SIGPENDING) || !nothing_deliverable(t))
		return;
	atomic64_inc(&write_exit_spurious);
	ring_add(t, K_WRITE, (u64)result);
}

static int slot_of(int sig)
{
	switch (sig) {
	case 10: return 0;	/* SIGUSR1 (x86) */
	case 12: return 1;	/* SIGUSR2 */
	case 14: return 2;	/* SIGALRM */
	case 17: return 3;	/* SIGCHLD */
	case 13: return 4;	/* SIGPIPE */
	case 15: return 5;	/* SIGTERM */
	case 2: return 6;	/* SIGINT */
	default: return 7;
	}
}

void lkl_sigstat_note_sent(struct task_struct *t, int sig)
{
	int s = slot_of(sig);
	u64 now = ktime_get_ns();

	/* a second signal of the same kind while one is pending coalesces: keep the OLDEST stamp (that is the wait of the pending one) */
	if (!READ_ONCE(t->thread.sigstat_sent[s])) {
		WRITE_ONCE(t->thread.sigstat_sent[s], now | 1);
		if (READ_ONCE(t->thread.ext_user_parked))
			atomic64_inc(&st[s].native);
	}
}

void lkl_sigstat_note_dequeued(struct task_struct *t, int sig)
{
	int s = slot_of(sig), k;
	u64 sent = READ_ONCE(t->thread.sigstat_sent[s]), us;

	if (!sent) {
		atomic64_inc(&st[s].over_unmatched);	/* sent before the stats were enabled, or sent without a wake (self / blocked then unblocked) */
		return;
	}
	WRITE_ONCE(t->thread.sigstat_sent[s], 0);
	us = (ktime_get_ns() - (sent & ~1ULL)) / 1000;
	atomic64_inc(&st[s].count);
	atomic64_add(us, &st[s].sum_us);
	if (us > (u64)atomic64_read(&st[s].max_us))
		atomic64_set(&st[s].max_us, us);
	if (us >= 10000)
		atomic64_inc(&st[s].slow10);
	if (us >= 100000)
		atomic64_inc(&st[s].slow100);
	k = us ? fls64(us) : 0;
	if (k >= BUCKETS)
		k = BUCKETS - 1;
	atomic64_inc(&st[s].hist[k]);
}

static void sigstat_reset(void)
{
	int s, k;

	atomic64_set(&spurious_wake, 0); atomic64_set(&exit_spurious, 0);
	atomic64_set(&write_exit_spurious, 0);
	memset(ring, 0, sizeof(ring));

	for (s = 0; s < SLOTS; s++) {
		atomic64_set(&st[s].count, 0); atomic64_set(&st[s].native, 0); atomic64_set(&st[s].sum_us, 0); atomic64_set(&st[s].max_us, 0);
		atomic64_set(&st[s].slow10, 0); atomic64_set(&st[s].slow100, 0); atomic64_set(&st[s].over_unmatched, 0);
		for (k = 0; k < BUCKETS; k++)
			atomic64_set(&st[s].hist[k], 0);
	}
}

static int sigstat_show(struct seq_file *m, void *v)
{
	int s, k;

	seq_printf(m, "sigstat %s\n", READ_ONCE(lkl_sigstat_on) ? "on" : "off");
	seq_printf(m, "spurious spurious_wake=%lld exit_flag_nothing_deliverable=%lld write_exit_spurious=%lld\n",
		   atomic64_read(&spurious_wake), atomic64_read(&exit_spurious),
		   atomic64_read(&write_exit_spurious));
	for (k = 0; k < RING; k++) {
		const struct sigstat_ring_ent *e = &ring[k];

		if (e->kind)
			seq_printf(m, "ring kind=%s val=%llx blocked=%llx pid=%u comm=%.16s\n",
				   e->kind == K_WAKE ? "wake(pc-rel-lkl_cpu_get)" : e->kind == K_WRITE ? "write-result" : "exit",
				   e->pc_or_val, e->blocked, e->pid, e->comm);
	}
	for (s = 0; s < SLOTS; s++) {
		s64 n = atomic64_read(&st[s].count);

		if (!n && !atomic64_read(&st[s].over_unmatched))
			continue;
		seq_printf(m, "%s count=%lld sent_to_native=%lld avg_us=%lld max_us=%lld over10ms=%lld over100ms=%lld unmatched=%lld hist_log2_us=",
			   slot_name[s], n, atomic64_read(&st[s].native), n ? atomic64_read(&st[s].sum_us) / n : 0, atomic64_read(&st[s].max_us),
			   atomic64_read(&st[s].slow10), atomic64_read(&st[s].slow100), atomic64_read(&st[s].over_unmatched));
		for (k = 0; k < BUCKETS; k++)
			seq_printf(m, "%s%lld", k ? "," : "", atomic64_read(&st[s].hist[k]));
		seq_putc(m, '\n');
	}
	return 0;
}

static int sigstat_open(struct inode *inode, struct file *file)
{
	return single_open(file, sigstat_show, NULL);
}

static ssize_t sigstat_write(struct file *file, const char __user *buf, size_t len, loff_t *off)
{
	char cmd[16];

	if (!len || len >= sizeof(cmd))
		return -EINVAL;
	if (copy_from_user(cmd, buf, len))
		return -EFAULT;
	cmd[len] = 0;
	if (cmd[0] == '1') {
		sigstat_reset();
		WRITE_ONCE(lkl_sigstat_on, true);
	} else if (cmd[0] == '0') {
		WRITE_ONCE(lkl_sigstat_on, false);
	} else if (!strncmp(cmd, "reset", 5)) {
		sigstat_reset();
	} else {
		return -EINVAL;
	}
	return len;
}

static const struct proc_ops sigstat_ops = {
	.proc_open = sigstat_open,
	.proc_read = seq_read,
	.proc_write = sigstat_write,
	.proc_lseek = seq_lseek,
	.proc_release = single_release,
};

static int __init sigstat_early(char *str)
{
	WRITE_ONCE(lkl_sigstat_on, str && *str == '1');
	return 0;
}
early_param("lkl_sigstat", sigstat_early);

static int __init sigstat_init(void)
{
	proc_create("lkl_sigstat", 0600, NULL, &sigstat_ops);
	return 0;
}
device_initcall(sigstat_init);
