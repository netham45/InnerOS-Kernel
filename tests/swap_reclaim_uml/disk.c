// SPDX-License-Identifier: GPL-2.0
/*
 * The host side of the swap disk for tests/swap_reclaim_uml_host.py: a virtio-blk device with two queues, driven by the repo's own virtio_blk.c.  Its 3.5 GiB live in
 * memory: the test's pages hold one word each, so a page is kept as that word, and whole only if there is more in it.  It answers as core/dev/dev_blk_swap.inc does on the console: a write is done when it is copied into 8 MiB of buffers, which seven writers empty at
 * 64 KiB per 1.9 ms each (230 MB/s), and otherwise waits its turn; a read takes 1.9 ms, twenty at once.  The times are those of the pf297 session.
 * With disk.root=1 it is the root disk of the desktop check instead: a read takes 0.5 ms, a write is done when it is written, three at once, and every two seconds one of
 * them takes 0.8 s, as some did there behind a game's reads.
 */
#include <linux/delay.h>
#include <linux/hrtimer.h>
#include <linux/kthread.h>
#include <linux/mm.h>
#include <linux/module.h>
#include <linux/proc_fs.h>
#include <linux/sizes.h>
#include <linux/virtio.h>
#include <linux/virtio_blk.h>
#include <linux/virtio_config.h>
#include <linux/virtio_ids.h>
#include <linux/virtio_ring.h>
#include <linux/vmalloc.h>

#define DISK_BYTES	(3584ULL << 20)
#define DISK_PAGES	(DISK_BYTES >> PAGE_SHIFT)
#define BUFFERS		(8ULL << 20)
#define HOST_NS		1900000ULL	/* one host call */
#define WRITERS		7
#define READERS		20
#define QUEUES		2
#define RING		1024
#define T_SWAPMAP	0x20000001U
#define ROOT_WRITERS	3
#define ROOT_READ_NS	500000ULL
#define ROOT_LATE_NS	800000000ULL
#define ROOT_LATE_EVERY	2000000000ULL

static bool root;
module_param(root, bool, 0444);

struct disk_req {
	struct list_head node;
	struct disk_queue *q;
	u16 head;
	u32 len;
	u64 due;
};

struct disk_queue {
	struct virtqueue *vq;
	struct vring ring;
	u16 seen;
	bool done;		/* answers the driver has not been told of */
	struct disk_req req[RING];
};

static struct {
	struct virtio_device vdev;
	struct virtio_blk_config config;
	u8 status;
	spinlock_t lock;
	struct hrtimer timer;
	struct disk_queue q[QUEUES];
	unsigned int nq;
	struct list_head writes, writing, reads, reading;
	unsigned int readers, writers;
	u64 buffered, last, late;
	u64 *word;		/* of each page of the disk: what is in it, if that is one word at its start */
	void **whole;		/* the page itself otherwise */
} disk;

static struct vring_desc *desc_at(struct disk_queue *q, u16 n)
{
	return &q->ring.desc[n];
}

static void disk_page(u64 n, u8 *mem, bool write)
{
	BUG_ON(n >= DISK_PAGES);
	if (!write) {
		if (disk.whole[n]) {
			memcpy(mem, disk.whole[n], PAGE_SIZE);
			return;
		}
		memset(mem, 0, PAGE_SIZE);
		memcpy(mem, &disk.word[n], sizeof(u64));
	} else if (disk.whole[n] || memchr_inv(mem + sizeof(u64), 0, PAGE_SIZE - sizeof(u64))) {
		if (!disk.whole[n])
			disk.whole[n] = (void *)__get_free_page(GFP_ATOMIC | __GFP_HIGH);
		BUG_ON(!disk.whole[n]);
		memcpy(disk.whole[n], mem, PAGE_SIZE);
	} else {
		memcpy(&disk.word[n], mem, sizeof(u64));
	}
}

/* Copy the request's data between the guest's pages and the disk. */
static void disk_copy(struct disk_req *r, bool write)
{
	struct vring_desc *d = desc_at(r->q, r->head);
	struct virtio_blk_outhdr *h = phys_to_virt(le64_to_cpu(d->addr));
	u64 at = le64_to_cpu(h->sector) << 9;

	for (d = desc_at(r->q, le16_to_cpu(d->next)); le16_to_cpu(d->flags) & VRING_DESC_F_NEXT; d = desc_at(r->q, le16_to_cpu(d->next))) {
		u32 n = le32_to_cpu(d->len);
		void *mem = phys_to_virt(le64_to_cpu(d->addr));

		BUG_ON((at | n) & ~PAGE_MASK);
		for (; n; n -= PAGE_SIZE, at += PAGE_SIZE, mem += PAGE_SIZE)
			disk_page(at >> PAGE_SHIFT, mem, write);
	}
}

static void disk_answer(struct disk_req *r)
{
	struct disk_queue *q = r->q;
	struct vring_desc *d = desc_at(q, r->head);
	u16 idx = le16_to_cpu(q->ring.used->idx);

	while (le16_to_cpu(d->flags) & VRING_DESC_F_NEXT)
		d = desc_at(q, le16_to_cpu(d->next));
	*(u8 *)phys_to_virt(le64_to_cpu(d->addr)) = VIRTIO_BLK_S_OK;
	q->ring.used->ring[idx % RING].id = cpu_to_le32(r->head);
	q->ring.used->ring[idx % RING].len = cpu_to_le32(r->len + 1);
	smp_wmb();
	q->ring.used->idx = cpu_to_le16(idx + 1);
	q->done = true;
}

static bool disk_notify(struct virtqueue *vq)
{
	struct disk_queue *q = vq->priv;
	unsigned long flags;

	spin_lock_irqsave(&disk.lock, flags);
	while (q->seen != le16_to_cpu(READ_ONCE(q->ring.avail->idx))) {
		struct disk_req *r;
		struct vring_desc *d;
		u32 type;
		u16 head;

		smp_rmb();
		head = le16_to_cpu(q->ring.avail->ring[q->seen++ % RING]);
		r = &q->req[head];
		r->q = q;
		r->head = head;
		r->len = 0;
		d = desc_at(q, head);
		type = le32_to_cpu(((struct virtio_blk_outhdr *)phys_to_virt(le64_to_cpu(d->addr)))->type);
		for (d = desc_at(q, le16_to_cpu(d->next)); le16_to_cpu(d->flags) & VRING_DESC_F_NEXT; d = desc_at(q, le16_to_cpu(d->next)))
			r->len += le32_to_cpu(d->len);
		if (type == VIRTIO_BLK_T_OUT)
			list_add_tail(&r->node, &disk.writes);
		else if (type == VIRTIO_BLK_T_IN)
			list_add_tail(&r->node, &disk.reads);
		else
			disk_answer(r);		/* a flush, the map of live pages */
	}
	if (!hrtimer_is_queued(&disk.timer))
		hrtimer_start(&disk.timer, ns_to_ktime(30000), HRTIMER_MODE_REL);
	spin_unlock_irqrestore(&disk.lock, flags);
	return true;
}

static enum hrtimer_restart disk_tick(struct hrtimer *t)
{
	struct disk_req *r, *next;
	bool done[QUEUES] = { }, busy;
	unsigned long flags;
	u64 now, out;
	unsigned int i;

	spin_lock_irqsave(&disk.lock, flags);
	now = ktime_get_ns();
	out = (now - disk.last) * WRITERS * SZ_64K / HOST_NS;
	disk.last = now;
	disk.buffered -= min(out, disk.buffered);
	while (!root && (r = list_first_entry_or_null(&disk.writes, struct disk_req, node)) && disk.buffered + r->len <= BUFFERS) {
		list_del(&r->node);
		disk_copy(r, true);
		disk.buffered += r->len;
		disk_answer(r);
	}
	list_for_each_entry_safe(r, next, &disk.reading, node) {
		if (r->due > now)
			break;
		list_del(&r->node);
		disk.readers--;
		disk_copy(r, false);
		disk_answer(r);
	}
	while (disk.readers < READERS && (r = list_first_entry_or_null(&disk.reads, struct disk_req, node))) {
		list_move_tail(&r->node, &disk.reading);
		disk.readers++;
		r->due = now + (root ? ROOT_READ_NS : HOST_NS);
	}
	list_for_each_entry_safe(r, next, &disk.writing, node) {
		if (r->due > now)
			continue;
		list_del(&r->node);
		disk.writers--;
		disk_copy(r, true);
		disk_answer(r);
	}
	while (root && disk.writers < ROOT_WRITERS && (r = list_first_entry_or_null(&disk.writes, struct disk_req, node))) {
		list_move_tail(&r->node, &disk.writing);
		disk.writers++;
		r->due = now + HOST_NS * DIV_ROUND_UP(r->len, SZ_64K);
		if (now - disk.late > ROOT_LATE_EVERY) {
			disk.late = now;
			r->due = now + ROOT_LATE_NS;
		}
	}
	busy = !list_empty(&disk.writes) || !list_empty(&disk.writing) || !list_empty(&disk.reading);
	for (i = 0; i < disk.nq; i++) {
		done[i] = disk.q[i].done;
		disk.q[i].done = false;
	}
	spin_unlock_irqrestore(&disk.lock, flags);
	for (i = 0; i < disk.nq; i++)
		if (done[i])
			vring_interrupt(0, disk.q[i].vq);
	spin_lock_irqsave(&disk.lock, flags);
	if (busy && !hrtimer_is_queued(t))
		hrtimer_start(t, ns_to_ktime(200000), HRTIMER_MODE_REL);
	spin_unlock_irqrestore(&disk.lock, flags);
	return HRTIMER_NORESTART;
}

static void disk_get(struct virtio_device *vdev, unsigned int offset, void *buf, unsigned int len)
{
	memcpy(buf, (u8 *)&disk.config + offset, len);
}

static u8 disk_get_status(struct virtio_device *vdev)
{
	return disk.status;
}

static void disk_set_status(struct virtio_device *vdev, u8 status)
{
	disk.status = status;
}

static void disk_reset(struct virtio_device *vdev)
{
	disk.status = 0;
}

static u64 disk_features(struct virtio_device *vdev)
{
	return BIT_ULL(VIRTIO_F_VERSION_1) | BIT_ULL(VIRTIO_BLK_F_SEG_MAX) | BIT_ULL(VIRTIO_BLK_F_BLK_SIZE) | BIT_ULL(VIRTIO_BLK_F_FLUSH) |
	       BIT_ULL(VIRTIO_BLK_F_MQ) | (root ? 0 : BIT_ULL(61)) | BIT_ULL(62);	/* the live-page map of a swap disk; solid state */
}

static int disk_finalize(struct virtio_device *vdev)
{
	vring_transport_features(vdev);
	return 0;
}

static int disk_find_vqs(struct virtio_device *vdev, unsigned int n, struct virtqueue *vqs[], struct virtqueue_info info[], struct irq_affinity *desc)
{
	unsigned int i;

	if (n > QUEUES)
		return -EINVAL;
	for (i = 0; i < n; i++) {
		struct disk_queue *q = &disk.q[i];

		q->vq = vring_create_virtqueue(i, RING, PAGE_SIZE, vdev, true, false, false, disk_notify, info[i].callback, info[i].name);
		if (!q->vq)
			return -ENOMEM;
		q->vq->priv = q;
		q->ring.num = RING;
		q->ring.desc = phys_to_virt(virtqueue_get_desc_addr(q->vq));
		q->ring.avail = phys_to_virt(virtqueue_get_avail_addr(q->vq));
		q->ring.used = phys_to_virt(virtqueue_get_used_addr(q->vq));
		vqs[i] = q->vq;
	}
	disk.nq = n;
	return 0;
}

static void disk_del_vqs(struct virtio_device *vdev)
{
	while (disk.nq)
		vring_del_virtqueue(disk.q[--disk.nq].vq);
}

static const struct virtio_config_ops disk_ops = {
	.get = disk_get, .get_status = disk_get_status, .set_status = disk_set_status, .reset = disk_reset, .get_features = disk_features,
	.finalize_features = disk_finalize, .find_vqs = disk_find_vqs, .del_vqs = disk_del_vqs,
};

static void disk_release(struct device *dev)
{
}

/*
 * What a game that gets its GPU buffers does to everybody else: the pages that move out of a buffer's way take every free page down to MOVES_LEAVE, far below the min
 * watermark of the movable zone, MOVES_MOST at most.  Here for MOVES_TIME, then they all come back, and again.  A write to /proc/moves starts and ends it.
 */
#define MOVES_LEAVE	1024
#define MOVES_MOST	(SZ_128M >> PAGE_SHIFT)
#define MOVES_TIME	msecs_to_jiffies(250)

static int moves(void *unused)
{
	struct zone *zone = &NODE_DATA(0)->node_zones[ZONE_MOVABLE];
	struct page *page, *next;
	LIST_HEAD(pages);

	while (!kthread_should_stop()) {
		const unsigned long end = jiffies + MOVES_TIME;
		unsigned int held = 0;

		while (time_before(jiffies, end)) {
			while (held < MOVES_MOST && zone_page_state(zone, NR_FREE_PAGES) > MOVES_LEAVE &&
			       (page = alloc_page((GFP_HIGHUSER_MOVABLE & ~__GFP_RECLAIM) | __GFP_MEMALLOC | __GFP_NOWARN))) {
				list_add_tail(&page->lru, &pages);
				held++;
			}
			usleep_range(500, 1000);
		}
		list_for_each_entry_safe(page, next, &pages, lru)
			__free_page(page);
		INIT_LIST_HEAD(&pages);
		schedule_timeout_idle(MOVES_TIME);
	}
	return 0;
}

static ssize_t moves_write(struct file *file, const char __user *buf, size_t n, loff_t *at)
{
	static struct task_struct *task;

	if (task)
		kthread_stop(task);
	task = task ? NULL : kthread_run(moves, NULL, "moves");
	return n;
}

static const struct proc_ops moves_ops = { .proc_write = moves_write };

static int __init disk_init(void)
{
	proc_create("moves", 0200, NULL, &moves_ops);
	disk.word = vzalloc(array_size(DISK_PAGES, sizeof(*disk.word)));
	disk.whole = vzalloc(array_size(DISK_PAGES, sizeof(*disk.whole)));
	if (!disk.word || !disk.whole)
		return -ENOMEM;
	spin_lock_init(&disk.lock);
	INIT_LIST_HEAD(&disk.writes);
	INIT_LIST_HEAD(&disk.writing);
	INIT_LIST_HEAD(&disk.reads);
	INIT_LIST_HEAD(&disk.reading);
	hrtimer_init(&disk.timer, CLOCK_MONOTONIC, HRTIMER_MODE_REL);
	disk.timer.function = disk_tick;
	disk.config.capacity = cpu_to_le64(DISK_BYTES >> 9);
	disk.config.seg_max = cpu_to_le32(126);
	disk.config.blk_size = cpu_to_le32(4096);
	disk.config.num_queues = cpu_to_le16(QUEUES);
	disk.vdev.id.device = VIRTIO_ID_BLOCK;
	disk.vdev.id.vendor = VIRTIO_DEV_ANY_ID;
	disk.vdev.config = &disk_ops;
	disk.vdev.dev.release = disk_release;
	return register_virtio_device(&disk.vdev);
}
late_initcall(disk_init);
