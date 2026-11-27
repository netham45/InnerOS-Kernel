// SPDX-License-Identifier: GPL-2.0
/* /proc/lkl_shmem: counters of shmem allocation-class failures (asm/lkl_shmem_stats.h). */
#include <linux/atomic.h>
#include <linux/init.h>
#include <linux/proc_fs.h>
#include <linux/seq_file.h>

#include <asm/lkl_shmem_stats.h>

static atomic_long_t lkl_shmem_count[LKL_SHMEM_NCAUSES];
static unsigned long lkl_shmem_last_ip[LKL_SHMEM_NCAUSES];

static const char * const lkl_shmem_names[LKL_SHMEM_NCAUSES] = {
	"alloc_folio", "memcg_charge", "acct_size", "acct_blocks", "get_folio_nomem", "get_folio_nospc",
};

void lkl_shmem_note(enum lkl_shmem_cause cause, unsigned long ip)
{
	if (cause >= LKL_SHMEM_NCAUSES)
		return;
	atomic_long_inc(&lkl_shmem_count[cause]);
	WRITE_ONCE(lkl_shmem_last_ip[cause], ip);
}

static int lkl_shmem_show(struct seq_file *m, void *v)
{
	unsigned int i;

	for (i = 0; i < LKL_SHMEM_NCAUSES; i++)
		seq_printf(m, "%s %ld last %pS\n", lkl_shmem_names[i], atomic_long_read(&lkl_shmem_count[i]),
			   (void *)READ_ONCE(lkl_shmem_last_ip[i]));
	return 0;
}

static int lkl_shmem_open(struct inode *inode, struct file *file)
{
	return single_open(file, lkl_shmem_show, NULL);
}

static const struct proc_ops lkl_shmem_ops = {
	.proc_open = lkl_shmem_open,
	.proc_read = seq_read,
	.proc_lseek = seq_lseek,
	.proc_release = single_release,
};

static int __init lkl_shmem_stats_init(void)
{
	proc_create("lkl_shmem", 0444, NULL, &lkl_shmem_ops);
	return 0;
}
late_initcall(lkl_shmem_stats_init);
