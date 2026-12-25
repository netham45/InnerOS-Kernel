// SPDX-License-Identifier: GPL-2.0
/*
 * Disks for tests/storage_uml_host.py: like the console's, what was written is only safe after a flush.  /proc/storage_test takes one command per write:
 *   freeze | sync     what the host asks for (kernel/arch/lkl/kernel/storage.c); reading the file gives "<ticket's answer> <tickets asked>"
 *   hang N | go N     disk N keeps every request to itself | gives them all their end
 *   fail N            every request to disk N fails
 *   cut N M           disk M becomes what is safe on disk N at this moment
 */
#include <linux/blkdev.h>
#include <linux/highmem.h>
#include <linux/module.h>
#include <linux/proc_fs.h>
#include <linux/seq_file.h>
#include <linux/uaccess.h>
#include <linux/vmalloc.h>

#define DISKS 4
#define DISK_PAGES (256ul << 20 >> PAGE_SHIFT)

u32 lkl_storage_want(int freeze);
long lkl_storage_kick(void);
int lkl_storage_answer(u32 ticket);

struct tdisk {
	spinlock_t lock;
	void **now, **safe;		/* pages, NULL = zeros: what reads give, what a cut leaves */
	unsigned long *dirty;
	bool hang, fail;
	struct bio_list held;
	struct gendisk *gd;
};
static struct tdisk disks[DISKS];
static u32 ticket;

static void *slot(void **pages, unsigned long i)
{
	if (!pages[i])
		pages[i] = (void *)get_zeroed_page(GFP_ATOMIC);
	BUG_ON(!pages[i]);
	return pages[i];
}

static void flush(struct tdisk *d)
{
	unsigned long i;

	for_each_set_bit(i, d->dirty, DISK_PAGES)
		copy_page(slot(d->safe, i), d->now[i]);
	bitmap_zero(d->dirty, DISK_PAGES);
}

static void work(struct tdisk *d, struct bio *bio)
{
	loff_t at = (loff_t)bio->bi_iter.bi_sector << SECTOR_SHIFT;
	struct bvec_iter iter;
	struct bio_vec bv;

	if (d->fail) {
		bio_io_error(bio);
		return;
	}
	spin_lock_irq(&d->lock);
	if (bio->bi_opf & REQ_PREFLUSH)
		flush(d);
	bio_for_each_segment(bv, bio, iter) {
		char *mem = bvec_kmap_local(&bv);
		unsigned int done = 0;

		while (done < bv.bv_len) {
			const unsigned long i = at >> PAGE_SHIFT;
			const unsigned int off = offset_in_page(at), n = min_t(unsigned int, bv.bv_len - done, PAGE_SIZE - off);

			if (op_is_write(bio->bi_opf)) {
				memcpy(slot(d->now, i) + off, mem + done, n);
				__set_bit(i, d->dirty);
				if (bio->bi_opf & REQ_FUA)
					memcpy(slot(d->safe, i) + off, mem + done, n);
			} else if (d->now[i]) {
				memcpy(mem + done, d->now[i] + off, n);
			} else {
				memset(mem + done, 0, n);
			}
			done += n;
			at += n;
		}
		kunmap_local(mem);
	}
	spin_unlock_irq(&d->lock);
	bio_endio(bio);
}

static void tdisk_submit_bio(struct bio *bio)
{
	struct tdisk *d = bio->bi_bdev->bd_disk->private_data;

	spin_lock_irq(&d->lock);
	if (d->hang) {
		bio_list_add(&d->held, bio);
		spin_unlock_irq(&d->lock);
		return;
	}
	spin_unlock_irq(&d->lock);
	work(d, bio);
}

static const struct block_device_operations tdisk_fops = { .owner = THIS_MODULE, .submit_bio = tdisk_submit_bio };

static void release(struct tdisk *d)
{
	struct bio_list held;
	struct bio *bio;

	spin_lock_irq(&d->lock);
	d->hang = false;
	held = d->held;
	bio_list_init(&d->held);
	spin_unlock_irq(&d->lock);
	while ((bio = bio_list_pop(&held)))
		work(d, bio);
}

static void cut(struct tdisk *from, struct tdisk *to)
{
	unsigned long i;

	for (i = 0; i < DISK_PAGES; i++) {
		if (from->safe[i])
			copy_page(slot(to->now, i), from->safe[i]);
		else if (to->now[i])
			clear_page(to->now[i]);
	}
	invalidate_bdev(to->gd->part0);
}

static ssize_t ctl_write(struct file *file, const char __user *ubuf, size_t len, loff_t *pos)
{
	char buf[32] = { 0 };
	unsigned int n = 0, m = 0;
	long err;

	if (len >= sizeof(buf) || copy_from_user(buf, ubuf, len))
		return -EINVAL;
	if (!strcmp(buf, "freeze") || !strcmp(buf, "sync")) {
		ticket = lkl_storage_want(buf[0] == 'f');
		err = lkl_storage_kick();
		return err < 0 ? err : len;
	}
	if (sscanf(buf, "cut %u %u", &n, &m) == 2 && n < DISKS && m < DISKS)
		cut(&disks[n], &disks[m]);
	else if (sscanf(buf, "hang %u", &n) == 1 && n < DISKS)
		disks[n].hang = true;
	else if (sscanf(buf, "go %u", &n) == 1 && n < DISKS)
		release(&disks[n]);
	else if (sscanf(buf, "fail %u", &n) == 1 && n < DISKS)
		disks[n].fail = true;
	else
		return -EINVAL;
	return len;
}

static int ctl_show(struct seq_file *m, void *v)
{
	seq_printf(m, "%d %u\n", lkl_storage_answer(ticket), ticket);
	return 0;
}
static int ctl_open(struct inode *inode, struct file *file) { return single_open(file, ctl_show, NULL); }
static const struct proc_ops ctl_ops = { .proc_open = ctl_open, .proc_read = seq_read, .proc_lseek = seq_lseek, .proc_release = single_release, .proc_write = ctl_write };

static int __init storage_test_init(void)
{
	const int major = register_blkdev(0, "tdisk");
	int i;

	if (major < 0)
		return major;
	for (i = 0; i < DISKS; i++) {
		struct queue_limits lim = { .physical_block_size = PAGE_SIZE, .features = BLK_FEAT_WRITE_CACHE | BLK_FEAT_FUA };
		struct tdisk *d = &disks[i];

		spin_lock_init(&d->lock);
		bio_list_init(&d->held);
		d->now = vzalloc(array_size(DISK_PAGES, sizeof(void *)));
		d->safe = vzalloc(array_size(DISK_PAGES, sizeof(void *)));
		d->dirty = vzalloc(BITS_TO_LONGS(DISK_PAGES) * sizeof(long));
		d->gd = blk_alloc_disk(&lim, NUMA_NO_NODE);
		if (!d->now || !d->safe || !d->dirty || IS_ERR(d->gd))
			return -ENOMEM;
		d->gd->major = major;
		d->gd->first_minor = i;
		d->gd->minors = 1;
		d->gd->fops = &tdisk_fops;
		d->gd->private_data = d;
		snprintf(d->gd->disk_name, DISK_NAME_LEN, "tdisk%d", i);
		set_capacity(d->gd, DISK_PAGES << (PAGE_SHIFT - SECTOR_SHIFT));
		if (add_disk(d->gd))
			return -EIO;
	}
	proc_create("storage_test", 0600, NULL, &ctl_ops);
	return 0;
}
late_initcall(storage_test_init);
