// SPDX-License-Identifier: GPL-2.0-only
/*
 * virtio_rawhid.c - the guest side of the LKL raw HID device (core/dev/dev_rawhid.c, core/dev/lkl_rawhid.h): up to four HID devices the host
 * reads at report level.  Each plugged slot becomes a hid_device with the host's bus, ids, name and report descriptor; the stock HID drivers
 * and hidraw speak its protocol.  Input reports go to hid_input_report, output and SET_REPORT requests to the host; GET_REPORT is not
 * supported (-EIO).
 *
 * The event queue is handled in order.  Input reports are delivered on the interrupt: a work item would wait for whatever else runs on this
 * CPU's shared worker.  PLUG and UNPLUG can sleep and are left to a work item, which has the queue until it is empty.  hid_add_device runs on
 * the slot's own work item, so the inputs a driver waits for during its probe (hid-nintendo's handshake) still flow.  A slot's generation,
 * taken from the PLUG / UNPLUG message, is stamped on every output; the host drops outputs of a generation that is no longer plugged, and
 * inputs of another generation are ignored here.
 */
#include <linux/module.h>
#include <linux/virtio.h>
#include <linux/virtio_config.h>
#include <linux/hid.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/workqueue.h>
#include <linux/scatterlist.h>

/* Wire protocol, mirrored in core/dev/dev_rawhid.c. */
#define VIRTIO_ID_LKL_RAWHID	0x4c4b4801
#define RAWHID_SLOTS		4
#define RAWHID_RDESC_MAX	1024
#define RAWHID_REPORT_MAX	640
#define RAWHID_NAME_MAX		128
#define RAWHID_MSG_PLUG		1
#define RAWHID_MSG_UNPLUG	2
#define RAWHID_MSG_INPUT	3
#define RAWHID_MSG_OUTPUT	4
#define RAWHID_EVT_BUFS		64

struct rawhid_hdr {
	u8 type;
	u8 slot;
	__le16 generation;
	__le16 len;
	u8 rtype;			/* OUTPUT: HID_OUTPUT_REPORT / HID_FEATURE_REPORT */
	u8 reserved;
} __packed;

struct rawhid_plug {
	__le16 bus, vendor, product, version;
	char name[RAWHID_NAME_MAX];
	__le32 rdesc_len;
	u8 rdesc[RAWHID_RDESC_MAX];
} __packed;

struct rawhid_msg {
	struct rawhid_hdr hdr;
	union {
		struct rawhid_plug plug;
		u8 report[RAWHID_REPORT_MAX];
	} u;
} __packed;

struct virtio_rawhid;

struct rawhid_slot {
	struct virtio_rawhid *vr;
	unsigned int index;
	struct hid_device *hdev;	/* allocated on PLUG; added by add_work */
	u8 *rdesc;
	unsigned int rdesc_len;
	u16 generation;			/* odd while plugged */
	struct work_struct add_work;
};

struct virtio_rawhid {
	struct virtio_device *vdev;
	struct virtqueue *evt, *out;
	spinlock_t lock;		/* ready, the virtqueues */
	bool ready;
	struct rawhid_msg *lifecycle;	/* the work item has the event queue, from this PLUG / UNPLUG on ... */
	unsigned int lifecycle_len;	/* ... of so many bytes */
	struct work_struct lifecycle_work;
	struct rawhid_msg *evts;
	unsigned int nevts;
	struct rawhid_slot slot[RAWHID_SLOTS];
};

static const struct hid_ll_driver rawhid_ll_driver;

static void rawhid_queue_evtbuf(struct virtio_rawhid *vr, struct rawhid_msg *msg)
{
	struct scatterlist sg[1];

	sg_init_one(sg, msg, sizeof(*msg));
	virtqueue_add_inbuf(vr->evt, sg, 1, msg, GFP_ATOMIC);
}

/* ---- slots (lifecycle work) ---------------------------------------------------------------------------------------- */

static void rawhid_add_work(struct work_struct *work)
{
	struct rawhid_slot *s = container_of(work, struct rawhid_slot, add_work);
	int err = hid_add_device(s->hdev);

	/* A device that failed stays allocated (it has no driver: inputs are refused) until the slot's next PLUG / UNPLUG. */
	if (err)
		dev_err(&s->vr->vdev->dev, "slot %u: cannot add HID device: %d\n", s->index, err);
}

static void rawhid_slot_clear(struct rawhid_slot *s)
{
	flush_work(&s->add_work);
	if (s->hdev) {
		hid_destroy_device(s->hdev);
		s->hdev = NULL;
	}
	kfree(s->rdesc);
	s->rdesc = NULL;
	s->rdesc_len = 0;
}

static void rawhid_plug(struct rawhid_slot *s, u16 generation, const struct rawhid_plug *p, unsigned int len)
{
	struct virtio_rawhid *vr = s->vr;
	struct hid_device *hdev;
	unsigned int rdesc_len, name_len;

	rawhid_slot_clear(s);
	WRITE_ONCE(s->generation, generation);
	if (len < offsetof(struct rawhid_plug, rdesc))
		return;
	rdesc_len = le32_to_cpu(p->rdesc_len);
	if (rdesc_len == 0 || rdesc_len > RAWHID_RDESC_MAX || rdesc_len > len - offsetof(struct rawhid_plug, rdesc))
		return;
	s->rdesc = kmemdup(p->rdesc, rdesc_len, GFP_KERNEL);
	if (!s->rdesc)
		return;
	s->rdesc_len = rdesc_len;
	hdev = hid_allocate_device();
	if (IS_ERR(hdev)) {
		dev_err(&vr->vdev->dev, "slot %u: cannot allocate HID device\n", s->index);
		return;
	}
	hdev->ll_driver = &rawhid_ll_driver;
	hdev->driver_data = s;
	hdev->dev.parent = &vr->vdev->dev;
	hdev->bus = le16_to_cpu(p->bus);
	hdev->vendor = le16_to_cpu(p->vendor);
	hdev->product = le16_to_cpu(p->product);
	hdev->version = le16_to_cpu(p->version);
	name_len = strnlen(p->name, RAWHID_NAME_MAX);
	if (name_len >= sizeof(hdev->name))
		name_len = sizeof(hdev->name) - 1;
	memcpy(hdev->name, p->name, name_len);
	hdev->name[name_len] = 0;
	snprintf(hdev->phys, sizeof(hdev->phys), "virtio%d/rawhid%u", vr->vdev->index, s->index);
	s->hdev = hdev;
	schedule_work(&s->add_work);
}

static void rawhid_handle(struct virtio_rawhid *vr, struct rawhid_msg *msg, unsigned int len)
{
	struct rawhid_slot *s;
	unsigned int plen;
	u16 generation;

	if (len < sizeof(msg->hdr) || msg->hdr.slot >= RAWHID_SLOTS)
		return;
	s = &vr->slot[msg->hdr.slot];
	generation = le16_to_cpu(msg->hdr.generation);
	plen = le16_to_cpu(msg->hdr.len);
	if (plen > len - sizeof(msg->hdr))
		return;
	switch (msg->hdr.type) {
	case RAWHID_MSG_PLUG:
		rawhid_plug(s, generation, &msg->u.plug, plen);
		break;
	case RAWHID_MSG_UNPLUG:
		rawhid_slot_clear(s);
		WRITE_ONCE(s->generation, generation);
		break;
	case RAWHID_MSG_INPUT:
		/* max_buffer_size = RAWHID_REPORT_MAX: hid-core pads a short report within report[] only. */
		if (s->hdev && generation == s->generation && plen != 0 && plen <= RAWHID_REPORT_MAX)
			hid_input_report(s->hdev, HID_INPUT_REPORT, msg->u.report, plen, 1);
		break;
	}
}

static void rawhid_run_events(struct virtio_rawhid *vr, bool in_work)
{
	struct rawhid_msg *msg;
	unsigned long flags;
	unsigned int len;

	spin_lock_irqsave(&vr->lock, flags);
	if (!vr->ready || (vr->lifecycle && !in_work))
		goto unlock;
	if (in_work) {
		msg = vr->lifecycle;
		len = vr->lifecycle_len;
	} else {
		msg = virtqueue_get_buf(vr->evt, &len);
	}
	while (msg) {
		len = min_t(unsigned int, len, sizeof(*msg));
		if (!in_work && len >= sizeof(msg->hdr) && msg->hdr.type != RAWHID_MSG_INPUT) {
			vr->lifecycle = msg;
			vr->lifecycle_len = len;
			schedule_work(&vr->lifecycle_work);
			break;
		}
		spin_unlock_irqrestore(&vr->lock, flags);
		rawhid_handle(vr, msg, len);
		spin_lock_irqsave(&vr->lock, flags);
		if (!vr->ready)
			goto unlock;
		rawhid_queue_evtbuf(vr, msg);
		msg = virtqueue_get_buf(vr->evt, &len);
	}
	if (in_work)
		vr->lifecycle = NULL;
	virtqueue_kick(vr->evt);
unlock:
	spin_unlock_irqrestore(&vr->lock, flags);
}

static void rawhid_lifecycle_work(struct work_struct *work)
{
	rawhid_run_events(container_of(work, struct virtio_rawhid, lifecycle_work), true);
}

static void rawhid_recv_events(struct virtqueue *vq)
{
	rawhid_run_events(vq->vdev->priv, false);
}

/* ---- outputs ----------------------------------------------------------------------------------------------------------------- */

static void rawhid_reap_out(struct virtio_rawhid *vr)
{
	unsigned int len;
	void *buf;

	while ((buf = virtqueue_get_buf(vr->out, &len)) != NULL)
		kfree(buf);
}

static void rawhid_recv_out(struct virtqueue *vq)
{
	struct virtio_rawhid *vr = vq->vdev->priv;
	unsigned long flags;

	spin_lock_irqsave(&vr->lock, flags);
	rawhid_reap_out(vr);
	spin_unlock_irqrestore(&vr->lock, flags);
}

/* Queue one report for the host; any context.  The host takes it without an answer. */
static int rawhid_send(struct hid_device *hdev, u8 rtype, const u8 *buf, size_t len)
{
	struct rawhid_slot *s = hdev->driver_data;
	struct virtio_rawhid *vr = s->vr;
	struct rawhid_msg *msg;
	struct scatterlist sg[1];
	unsigned long flags;
	int rc;

	if (len == 0 || len > RAWHID_REPORT_MAX)
		return -EINVAL;
	msg = kmalloc(sizeof(msg->hdr) + len, GFP_ATOMIC);
	if (!msg)
		return -ENOMEM;
	msg->hdr.type = RAWHID_MSG_OUTPUT;
	msg->hdr.slot = s->index;
	msg->hdr.generation = cpu_to_le16(READ_ONCE(s->generation));
	msg->hdr.len = cpu_to_le16(len);
	msg->hdr.rtype = rtype;
	msg->hdr.reserved = 0;
	memcpy(msg->u.report, buf, len);
	sg_init_one(sg, msg, sizeof(msg->hdr) + len);

	spin_lock_irqsave(&vr->lock, flags);
	if (vr->ready) {
		rawhid_reap_out(vr);
		rc = virtqueue_add_outbuf(vr->out, sg, 1, msg, GFP_ATOMIC);
		if (!rc)
			virtqueue_kick(vr->out);
	} else {
		rc = -ENODEV;
	}
	spin_unlock_irqrestore(&vr->lock, flags);
	if (rc) {
		kfree(msg);
		return rc;
	}
	return len;
}

/* ---- hid_ll_driver ----------------------------------------------------------------------------------------------------------- */

static int rawhid_ll_start(struct hid_device *hdev)
{
	return 0;
}

static void rawhid_ll_stop(struct hid_device *hdev)
{
}

static int rawhid_ll_open(struct hid_device *hdev)
{
	return 0;
}

static void rawhid_ll_close(struct hid_device *hdev)
{
}

static int rawhid_ll_parse(struct hid_device *hdev)
{
	struct rawhid_slot *s = hdev->driver_data;

	return hid_parse_report(hdev, s->rdesc, s->rdesc_len);
}

static int rawhid_ll_raw_request(struct hid_device *hdev, unsigned char reportnum, __u8 *buf, size_t len,
				 unsigned char rtype, int reqtype)
{
	if (reqtype != HID_REQ_SET_REPORT)
		return -EIO;		/* GET_REPORT: the host has no request/answer channel */
	if (rtype != HID_OUTPUT_REPORT && rtype != HID_FEATURE_REPORT)
		return -EINVAL;
	return rawhid_send(hdev, rtype, buf, len);
}

static int rawhid_ll_output_report(struct hid_device *hdev, __u8 *buf, size_t len)
{
	return rawhid_send(hdev, HID_OUTPUT_REPORT, buf, len);
}

static const struct hid_ll_driver rawhid_ll_driver = {
	.start = rawhid_ll_start,
	.stop = rawhid_ll_stop,
	.open = rawhid_ll_open,
	.close = rawhid_ll_close,
	.parse = rawhid_ll_parse,
	.raw_request = rawhid_ll_raw_request,
	.output_report = rawhid_ll_output_report,
	.max_buffer_size = RAWHID_REPORT_MAX,
};

/* ---- virtio driver ------------------------------------------------------------------------------------------------------------- */

static void rawhid_stop_events(struct virtio_rawhid *vr)
{
	unsigned long flags;

	spin_lock_irqsave(&vr->lock, flags);
	vr->ready = false;
	spin_unlock_irqrestore(&vr->lock, flags);
	virtio_synchronize_cbs(vr->vdev);
	cancel_work_sync(&vr->lifecycle_work);
	vr->lifecycle = NULL;
}

static int rawhid_probe(struct virtio_device *vdev)
{
	struct virtqueue_info vqs_info[] = {
		{ "events", rawhid_recv_events },
		{ "output", rawhid_recv_out },
	};
	struct virtqueue *vqs[2];
	struct virtio_rawhid *vr;
	unsigned long flags;
	unsigned int i;
	int err;

	if (!virtio_has_feature(vdev, VIRTIO_F_VERSION_1))
		return -ENODEV;
	vr = kzalloc(sizeof(*vr), GFP_KERNEL);
	if (!vr)
		return -ENOMEM;
	vdev->priv = vr;
	vr->vdev = vdev;
	spin_lock_init(&vr->lock);
	INIT_WORK(&vr->lifecycle_work, rawhid_lifecycle_work);
	for (i = 0; i < RAWHID_SLOTS; i++) {
		vr->slot[i].vr = vr;
		vr->slot[i].index = i;
		INIT_WORK(&vr->slot[i].add_work, rawhid_add_work);
	}
	err = virtio_find_vqs(vdev, 2, vqs, vqs_info, NULL);
	if (err)
		goto err_free;
	vr->evt = vqs[0];
	vr->out = vqs[1];
	vr->nevts = min_t(unsigned int, virtqueue_get_vring_size(vr->evt), RAWHID_EVT_BUFS);
	vr->evts = kcalloc(vr->nevts, sizeof(*vr->evts), GFP_KERNEL);
	if (!vr->evts) {
		err = -ENOMEM;
		goto err_vqs;
	}

	virtio_device_ready(vdev);
	spin_lock_irqsave(&vr->lock, flags);
	vr->ready = true;
	for (i = 0; i < vr->nevts; i++)
		rawhid_queue_evtbuf(vr, &vr->evts[i]);
	virtqueue_kick(vr->evt);
	spin_unlock_irqrestore(&vr->lock, flags);
	return 0;

err_vqs:
	vdev->config->del_vqs(vdev);
err_free:
	kfree(vr);
	return err;
}

static void rawhid_remove(struct virtio_device *vdev)
{
	struct virtio_rawhid *vr = vdev->priv;
	unsigned int i;
	void *buf;

	rawhid_stop_events(vr);
	for (i = 0; i < RAWHID_SLOTS; i++)
		rawhid_slot_clear(&vr->slot[i]);
	virtio_reset_device(vdev);
	while ((buf = virtqueue_detach_unused_buf(vr->out)) != NULL)
		kfree(buf);
	vdev->config->del_vqs(vdev);
	kfree(vr->evts);
	kfree(vr);
}

static unsigned int features[] = {
	/* none */
};
static const struct virtio_device_id id_table[] = {
	{ VIRTIO_ID_LKL_RAWHID, VIRTIO_DEV_ANY_ID },
	{ 0 },
};

static struct virtio_driver virtio_rawhid_driver = {
	.driver.name         = KBUILD_MODNAME,
	.feature_table       = features,
	.feature_table_size  = ARRAY_SIZE(features),
	.id_table            = id_table,
	.probe               = rawhid_probe,
	.remove              = rawhid_remove,
};

module_virtio_driver(virtio_rawhid_driver);
MODULE_DEVICE_TABLE(virtio, id_table);

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("InnerOS raw HID transport over virtio");
