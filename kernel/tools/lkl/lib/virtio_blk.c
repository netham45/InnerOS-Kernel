#include <pthread.h>
#include <string.h>
#include <lkl_host.h>
#include <lkl/linux/virtio_blk.h>
#include "virtio.h"
#include "endian.h"
#define BLK_IO_THREADS 4
#define BLK_QUEUE_DEPTH 32

struct blk_job {
	struct blk_job *next;
	struct virtio_req *req;
	struct lkl_blk_req io;
	struct virtio_blk_req_trailer *status;
	uint64_t order;
};


struct virtio_blk_dev {
	struct virtio_dev dev;
	struct lkl_virtio_blk_config config;
	struct lkl_dev_blk_ops *ops;
	struct lkl_disk disk;
	pthread_mutex_t lock;
	pthread_cond_t ready;
	struct blk_job *first;
	struct blk_job *last;
	struct blk_job *available;
	struct blk_job jobs[BLK_QUEUE_DEPTH];
	uint64_t issued_order;
	uint64_t next_order;
	int stopping;
	int threads;
	pthread_t workers[BLK_IO_THREADS];
};

struct virtio_blk_req_trailer {
	uint8_t status;
};

static int blk_check_features(struct virtio_dev *dev)
{
	if (dev->driver_features == dev->device_features)
		return 0;

	return -LKL_EINVAL;
}
static void *blk_io_thread(void *arg)
{
	struct virtio_blk_dev *dev = arg;
	struct blk_job *job;
	struct virtio_req *finished;

	for (;;) {
		pthread_mutex_lock(&dev->lock);
		while (!dev->first && !dev->stopping)
			pthread_cond_wait(&dev->ready, &dev->lock);
		if (!dev->first) {
			pthread_mutex_unlock(&dev->lock);
			break;
		}
		job = dev->first;
		dev->first = job->next;
		if (!dev->first)
			dev->last = NULL;
		/* Writes and flushes form one ordered sequence. A flush cannot
		 * overtake any outstanding write, nor can a later write pass it. */
		while (job->order && job->order != dev->next_order)
			pthread_cond_wait(&dev->ready, &dev->lock);
		pthread_mutex_unlock(&dev->lock);

		job->status->status = dev->ops->request(dev->disk, &job->io);
		if (job->order) {
			pthread_mutex_lock(&dev->lock);
			dev->next_order++;
			pthread_cond_broadcast(&dev->ready);
			pthread_mutex_unlock(&dev->lock);
		}
		finished = job->req;
		pthread_mutex_lock(&dev->lock);
		job->next = dev->available;
		dev->available = job;
		pthread_mutex_unlock(&dev->lock);
		virtio_req_complete(finished, 0);
	}
	return NULL;
}

static void blk_shutdown(struct virtio_dev *virtio)
{
	struct virtio_blk_dev *dev = container_of(virtio, struct virtio_blk_dev,
						  dev);
	int i;

	pthread_mutex_lock(&dev->lock);
	dev->stopping = 1;
	pthread_cond_broadcast(&dev->ready);
	pthread_mutex_unlock(&dev->lock);
	for (i = 0; i < dev->threads; i++)
		pthread_join(dev->workers[i], NULL);
	pthread_cond_destroy(&dev->ready);
	pthread_mutex_destroy(&dev->lock);
}


static int blk_enqueue(struct virtio_dev *dev, int q, struct virtio_req *req)
{
	struct virtio_blk_dev *blk_dev;
	struct lkl_virtio_blk_outhdr *h;
	struct virtio_blk_req_trailer *t;
	struct blk_job *job;
	uint32_t type;

	(void)q;

	if (req->buf_count < 2) {
		lkl_printf("virtio_blk: no status buf\n");
		goto out;
	}

	h = req->buf[0].iov_base;
	t = req->buf[req->buf_count - 1].iov_base;
	blk_dev = container_of(dev, struct virtio_blk_dev, dev);

	t->status = LKL_DEV_BLK_STATUS_IOERR;

	if (req->buf[0].iov_len != sizeof(*h)) {
		lkl_printf("virtio_blk: bad header buf\n");
		goto out;
	}

	if (req->buf[req->buf_count - 1].iov_len != sizeof(*t)) {
		lkl_printf("virtio_blk: bad status buf\n");
		goto out;
	}

	type = le32toh(h->type);
	if (req->buf_count < 3 &&
	    type != LKL_DEV_BLK_TYPE_FLUSH &&
	    type != LKL_DEV_BLK_TYPE_FLUSH_OUT)
		goto out;
	pthread_mutex_lock(&blk_dev->lock);
	job = blk_dev->available;
	if (job)
		blk_dev->available = job->next;
	pthread_mutex_unlock(&blk_dev->lock);
	if (!job)
		goto out;
	job->next = NULL;
	job->order = 0;
	job->req = req;
	job->status = t;
	job->io.type = type;
	job->io.prio = le32toh(h->ioprio);
	job->io.sector = le64toh(h->sector);
	job->io.buf = &req->buf[1];
	job->io.count = req->buf_count - 2;

	pthread_mutex_lock(&blk_dev->lock);
	if (type == LKL_DEV_BLK_TYPE_WRITE ||
	    type == LKL_DEV_BLK_TYPE_FLUSH ||
	    type == LKL_DEV_BLK_TYPE_FLUSH_OUT)
		job->order = ++blk_dev->issued_order;
	if (blk_dev->last)
		blk_dev->last->next = job;
	else
		blk_dev->first = job;
	blk_dev->last = job;
	pthread_cond_broadcast(&blk_dev->ready);
	pthread_mutex_unlock(&blk_dev->lock);
	return 0;

out:
	virtio_req_complete(req, 0);
	return 0;
}

static struct virtio_dev_ops blk_ops = {
	.check_features = blk_check_features,
	.enqueue = blk_enqueue,
	.shutdown = blk_shutdown,
};


int lkl_disk_add(struct lkl_disk *disk)
{
	struct virtio_blk_dev *dev;
	unsigned long long capacity;
	int ret;

	dev = lkl_host_ops.mem_alloc(sizeof(*dev));
	if (!dev)
		return -LKL_ENOMEM;
	memset(dev, 0, sizeof(*dev));

	disk->dev = dev;

	dev->dev.device_id = LKL_VIRTIO_ID_BLOCK;
	dev->dev.vendor_id = 0;
	dev->dev.device_features = 1ULL << LKL_VIRTIO_BLK_F_FLUSH;
	dev->dev.config_gen = 0;
	dev->dev.config_data = &dev->config;
	dev->dev.config_len = sizeof(dev->config);
	dev->dev.ops = &blk_ops;
	if (disk->ops)
		dev->ops = disk->ops;
	else
		dev->ops = &lkl_dev_blk_ops;
	dev->disk = *disk;

	ret = dev->ops->get_capacity(*disk, &capacity);
	if (ret) {
		ret = -LKL_ENOMEM;
		goto out_free;
	}
	dev->config.capacity = htole64(capacity / 512);
	dev->next_order = 1;
	ret = pthread_mutex_init(&dev->lock, NULL);
	for (int i = 0; i < BLK_QUEUE_DEPTH; i++) {
		dev->jobs[i].next = dev->available;
		dev->available = &dev->jobs[i];
	}
	if (ret)
		goto out_free;
	ret = pthread_cond_init(&dev->ready, NULL);
	if (ret) {
		pthread_mutex_destroy(&dev->lock);
		goto out_free;
	}
	for (dev->threads = 0; dev->threads < BLK_IO_THREADS;
	     dev->threads++) {
		if (pthread_create(&dev->workers[dev->threads], NULL,
				   blk_io_thread, dev) != 0) {
			ret = -LKL_ENOMEM;
			goto out_shutdown;
		}
	}
	ret = virtio_dev_setup(&dev->dev, 1, BLK_QUEUE_DEPTH);
	if (ret)
		goto out_shutdown;

	return dev->dev.virtio_mmio_id;

out_shutdown:
	blk_shutdown(&dev->dev);
out_free:
	disk->dev = NULL;
	lkl_host_ops.mem_free(dev);

	return ret;
}

int lkl_disk_remove(struct lkl_disk disk)
{
	struct virtio_blk_dev *dev;
	int ret;

	dev = (struct virtio_blk_dev *)disk.dev;
	if (!dev)
		return -LKL_EINVAL;

	ret = virtio_dev_cleanup(&dev->dev);
	if (ret < 0)
		return ret;

	lkl_host_ops.mem_free(dev);

	return 0;
}
