// SPDX-License-Identifier: GPL-2.0
/*
 * /proc/lkl_virtq: one line per virtqueue (asm/lkl_virtq.h).  used_idx != last_used that persists across reads is a lost interrupt or a stuck callback;
 * avail - used_idx is what the device still owes (outstanding buffers).  Read-only, no locks beyond the registry's.
 */
#include <linux/init.h>
#include <linux/proc_fs.h>
#include <linux/seq_file.h>
#include <linux/slab.h>

#include <asm/lkl_virtq.h>

#define LKL_VIRTQ_MAX 128

static int lkl_virtq_show(struct seq_file *m, void *v)
{
	struct lkl_virtq_info *q = kmalloc_array(LKL_VIRTQ_MAX, sizeof(*q), GFP_KERNEL);
	int i, n;

	if (!q)
		return -ENOMEM;
	n = lkl_virtq_snapshot(q, LKL_VIRTQ_MAX);
	seq_puts(m, "dev q name num num_free last_used avail_idx used_idx outstanding unseen broken packed\n");
	for (i = 0; i < n; i++) {
		struct lkl_virtq_info *p = &q[i];
		/* 16-bit ring indexes: differences wrap in u16 */
		u16 outstanding = p->used_idx < 0 ? 0 : (u16)(p->avail_idx - p->used_idx);
		u16 unseen = p->used_idx < 0 ? 0 : (u16)(p->used_idx - p->last_used);

		seq_printf(m, "%s %u %s %u %u %u %u %d %u %u %d %d\n", p->dev, p->index, p->name[0] ? p->name : "-", p->num, p->num_free,
			   p->last_used, p->avail_idx, p->used_idx, outstanding, unseen, p->broken, p->packed);
	}
	kfree(q);
	return 0;
}

static int lkl_virtq_open(struct inode *inode, struct file *file)
{
	return single_open_size(file, lkl_virtq_show, NULL, 8192);
}

static const struct proc_ops lkl_virtq_ops = {
	.proc_open = lkl_virtq_open,
	.proc_read = seq_read,
	.proc_lseek = seq_lseek,
	.proc_release = single_release,
};

static int __init lkl_virtq_init(void)
{
	proc_create("lkl_virtq", 0444, NULL, &lkl_virtq_ops);
	return 0;
}
late_initcall(lkl_virtq_init);
