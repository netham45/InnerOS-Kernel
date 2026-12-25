// SPDX-License-Identifier: GPL-2.0
/*
 * Tickets for guest-page blobs (docs/PS5_GPU_GUEST_MEMORY.md).
 *
 * A ticket is the server's id of one blob a context is going to make, handed out ahead with the promise that there is room for it.  A program that creates a
 * buffer with one goes on as soon as the command is queued; the answer brings the next ticket.  Without a ticket the create waits for its answer, so a
 * refusal is still the error of the create that was refused.
 */
#include "virtgpu_drv.h"

struct virtio_gpu_tickets {
	struct kref ref;		/* the file, and every create whose answer is to come */
	struct mutex turn;		/* creates take their tickets in the order they came: a large one is not passed by small ones for ever */
	spinlock_t lock;
	wait_queue_head_t wq;
	u32 ids[VIRTIO_GPU_TICKETS_MAX];
	u32 n;				/* tickets in ids */
	u32 units;			/* what blobs with tickets may take, in 64 KiB */
	u32 underway;			/* creates with a ticket whose answer is to come: each may bring new ones */
};

struct virtio_gpu_tickets *virtio_gpu_tickets_alloc(void)
{
	struct virtio_gpu_tickets *t = kzalloc(sizeof(*t), GFP_KERNEL);

	if (!t)
		return NULL;
	kref_init(&t->ref);
	mutex_init(&t->turn);
	spin_lock_init(&t->lock);
	init_waitqueue_head(&t->wq);
	return t;
}

static void virtio_gpu_tickets_free(struct kref *ref)
{
	struct virtio_gpu_tickets *t = container_of(ref, struct virtio_gpu_tickets, ref);

	mutex_destroy(&t->turn);
	kfree(t);
}

void virtio_gpu_tickets_put(struct virtio_gpu_tickets *t)
{
	if (t)
		kref_put(&t->ref, virtio_gpu_tickets_free);
}

/* Is there a ticket for @units, taken into *@id then?  Or none to wait for (*@id = 0)? */
static bool virtio_gpu_ticket_try(struct virtio_gpu_tickets *t, u32 units, u32 *id)
{
	bool settled;

	spin_lock(&t->lock);
	*id = 0;
	if (t->n && t->units >= units) {
		*id = t->ids[--t->n];
		t->units -= units;
		t->underway++;
	}
	settled = *id || !t->underway;
	spin_unlock(&t->lock);
	return settled;
}

/*
 * A ticket for a blob of @units * 64 KiB, with a reference on @t that virtio_gpu_ticket_done drops; *@id = 0: there is none, and the create has to wait for
 * its answer.  With all tickets underway it waits for the next one.  -ERESTARTSYS: killed.
 */
int virtio_gpu_ticket_take(struct virtio_gpu_tickets *t, u64 units, u32 *id)
{
	int ret;

	*id = 0;
	if (units > VIRTIO_GPU_TICKET_UNITS_MAX)
		return 0;
	ret = mutex_lock_killable(&t->turn);
	if (ret)
		return -ERESTARTSYS;
	ret = wait_event_killable(t->wq, virtio_gpu_ticket_try(t, units, id));
	mutex_unlock(&t->turn);
	if (*id)
		kref_get(&t->ref);
	return ret;
}

/* What an answer brought: @n tickets from @first on, and @units. */
void virtio_gpu_tickets_add(struct virtio_gpu_tickets *t, u32 n, u32 first, u32 units)
{
	u32 i;

	spin_lock(&t->lock);
	for (i = 0; i < n && t->n < VIRTIO_GPU_TICKETS_MAX; i++)
		t->ids[t->n++] = first + i;
	t->units += units;
	spin_unlock(&t->lock);
}

/* The context is lost: no ticket is good any more, and every further create gets its refusal from its own answer. */
void virtio_gpu_tickets_void(struct virtio_gpu_tickets *t)
{
	spin_lock(&t->lock);
	t->n = 0;
	t->units = 0;
	spin_unlock(&t->lock);
}

/* The create that took a ticket was answered, or could not be sent. */
void virtio_gpu_ticket_done(struct virtio_gpu_tickets *t)
{
	spin_lock(&t->lock);
	t->underway--;
	spin_unlock(&t->lock);
	wake_up(&t->wq);
	virtio_gpu_tickets_put(t);
}
