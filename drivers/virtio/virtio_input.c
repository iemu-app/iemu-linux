// SPDX-License-Identifier: GPL-2.0-only
#include <linux/module.h>
#include <linux/virtio.h>
#include <linux/virtio_config.h>
#include <linux/input.h>
#include <linux/slab.h>
#include <linux/delay.h>
#include <linux/rcupdate.h>
#include <linux/workqueue.h>

#include <uapi/linux/virtio_ids.h>
#include <uapi/linux/virtio_input.h>
#include <linux/input/mt.h>

#include "virtio_input_uml.h"

/*
 * What the device reports about itself: the identity, every bitmap and the
 * range of every absolute axis, as one read of its configuration left them.
 */
struct virtinput_absinfo {
	u32 min, max, res, fuzz, flat;
};

struct virtinput_config {
	char name[64];
	char serial[64];
	u16 bustype, vendor, product, version;
	unsigned long propbit[BITS_TO_LONGS(INPUT_PROP_CNT)];
	unsigned long evbit[BITS_TO_LONGS(EV_CNT)];
	unsigned long keybit[BITS_TO_LONGS(KEY_CNT)];
	unsigned long relbit[BITS_TO_LONGS(REL_CNT)];
	unsigned long absbit[BITS_TO_LONGS(ABS_CNT)];
	unsigned long mscbit[BITS_TO_LONGS(MSC_CNT)];
	unsigned long swbit[BITS_TO_LONGS(SW_CNT)];
	unsigned long ledbit[BITS_TO_LONGS(LED_CNT)];
	unsigned long sndbit[BITS_TO_LONGS(SND_CNT)];
	struct virtinput_absinfo abs[ABS_CNT];
};

struct virtio_input {
	struct virtio_device       *vdev;
	/*
	 * The input device, or NULL while the device reports no event type.
	 * Only the configuration work, probe and remove change it.
	 */
	struct input_dev __rcu     *idev;
	/*
	 * What idev was registered from, and the owner of the strings it
	 * names: set exactly while idev is.
	 */
	struct virtinput_config    *config;
	struct work_struct         config_work;
	char                       phys[64];
	struct virtqueue           *evt, *sts;
	struct virtio_input_event  evts[64];
	spinlock_t                 lock;
	bool                       ready;
};

static void virtinput_queue_evtbuf(struct virtio_input *vi,
				   struct virtio_input_event *evtbuf)
{
	struct scatterlist sg[1];

	sg_init_one(sg, evtbuf, sizeof(*evtbuf));
	virtqueue_add_inbuf(vi->evt, sg, 1, evtbuf, GFP_ATOMIC);
}

static void virtinput_recv_events(struct virtqueue *vq)
{
	struct virtio_input *vi = vq->vdev->priv;
	struct virtio_input_event *event;
	struct input_dev *idev;
	unsigned long flags;
	unsigned int len;

	spin_lock_irqsave(&vi->lock, flags);
	if (vi->ready) {
		while ((event = virtqueue_get_buf(vi->evt, &len)) != NULL) {
			spin_unlock_irqrestore(&vi->lock, flags);
			/*
			 * Without an input device the event has nowhere to
			 * go, and its buffer is posted again all the same.
			 */
			rcu_read_lock();
			idev = rcu_dereference(vi->idev);
			if (idev)
				input_event(idev,
					    le16_to_cpu(event->type),
					    le16_to_cpu(event->code),
					    le32_to_cpu(event->value));
			rcu_read_unlock();
			spin_lock_irqsave(&vi->lock, flags);
			if (!vi->ready)
				continue;
			virtinput_queue_evtbuf(vi, event);
		}
		if (vi->ready)
			virtqueue_kick(vq);
	}
	spin_unlock_irqrestore(&vi->lock, flags);
}

/*
 * On error we are losing the status update, which isn't critical as
 * this is typically used for stuff like keyboard leds.
 */
static int virtinput_send_status(struct virtio_input *vi,
				 struct input_dev *idev,
				 u16 type, u16 code, s32 value)
{
	struct virtio_input_event *stsbuf;
	struct scatterlist sg[1];
	unsigned long flags;
	int rc;

	/*
	 * Since 29cc309d8bf1 (HID: hid-multitouch: forward MSC_TIMESTAMP),
	 * EV_MSC/MSC_TIMESTAMP is added to each before EV_SYN event.
	 * EV_MSC is configured as INPUT_PASS_TO_ALL.
	 * In case of touch device:
	 *   BE pass EV_MSC/MSC_TIMESTAMP to FE on receiving event from evdev.
	 *   FE pass EV_MSC/MSC_TIMESTAMP back to BE.
	 *   BE writes EV_MSC/MSC_TIMESTAMP to evdev due to INPUT_PASS_TO_ALL.
	 *   BE receives extra EV_MSC/MSC_TIMESTAMP and pass to FE.
	 *   >>> Each new frame becomes larger and larger.
	 * Disable EV_MSC/MSC_TIMESTAMP forwarding for MT.
	 */
	if (idev && idev->mt && type == EV_MSC && code == MSC_TIMESTAMP)
		return 0;

	stsbuf = kzalloc(sizeof(*stsbuf), GFP_ATOMIC);
	if (!stsbuf)
		return -ENOMEM;

	stsbuf->type  = cpu_to_le16(type);
	stsbuf->code  = cpu_to_le16(code);
	stsbuf->value = cpu_to_le32(value);
	sg_init_one(sg, stsbuf, sizeof(*stsbuf));

	spin_lock_irqsave(&vi->lock, flags);
	if (vi->ready) {
		rc = virtqueue_add_outbuf(vi->sts, sg, 1, stsbuf, GFP_ATOMIC);
		virtqueue_kick(vi->sts);
	} else {
		rc = -ENODEV;
	}
	spin_unlock_irqrestore(&vi->lock, flags);

	if (rc != 0)
		kfree(stsbuf);
	return rc;
}

static void virtinput_recv_status(struct virtqueue *vq)
{
	struct virtio_input *vi = vq->vdev->priv;
	struct virtio_input_event *stsbuf;
	unsigned long flags;
	unsigned int len;

	spin_lock_irqsave(&vi->lock, flags);
	while ((stsbuf = virtqueue_get_buf(vi->sts, &len)) != NULL)
		kfree(stsbuf);
	spin_unlock_irqrestore(&vi->lock, flags);
}

static int virtinput_status(struct input_dev *idev, unsigned int type,
			    unsigned int code, int value)
{
	struct virtio_input *vi = input_get_drvdata(idev);

	return virtinput_send_status(vi, idev, type, code, value);
}

/*
 * Read the configuration again. The queue is freezable, so that an input
 * device is never registered or unregistered while the system suspends.
 */
static void virtinput_queue_config(struct virtio_input *vi)
{
	queue_work(system_freezable_wq, &vi->config_work);
}

/*
 * Tell the device whether the input device exists, so that it holds the
 * events it has for it until it does (virtio_input_uml.h). The status queue
 * can be full for a moment, and a notice that is lost leaves the device
 * holding its events, so wait a little for room. When there is still none,
 * the configuration work runs again, which answers the change once more
 * rather than leave it unanswered. Returns the result of the last try.
 */
static int virtinput_notify_registration(struct virtio_input *vi,
					 bool registered)
{
	int rc = 0, tries;

	for (tries = 0; tries < 20; tries++) {
		rc = virtinput_send_status(vi, NULL, VIRTIO_INPUT_UML_EV_NOTICE,
					   VIRTIO_INPUT_UML_NOTICE_REGISTRATION,
					   registered);
		if (rc != -ENOSPC && rc != -ENOMEM)
			break;
		msleep(5);
	}
	if (rc == -ENOSPC || rc == -ENOMEM) {
		virtinput_queue_config(vi);
	} else if (rc && rc != -ENODEV) {
		/* -ENODEV is the device going away, at removal or freeze. */
		dev_warn(&vi->vdev->dev,
			 "cannot tell the device about its input device: %d\n",
			 rc);
	}
	return rc;
}

static u8 virtinput_cfg_select(struct virtio_input *vi,
			       u8 select, u8 subsel)
{
	u8 size;

	virtio_cwrite_le(vi->vdev, struct virtio_input_config, select, &select);
	virtio_cwrite_le(vi->vdev, struct virtio_input_config, subsel, &subsel);
	virtio_cread_le(vi->vdev, struct virtio_input_config, size, &size);
	return size;
}

static void virtinput_cfg_bits(struct virtio_input *vi, int select, int subsel,
			       unsigned long *bits, unsigned int bitcount,
			       unsigned long *evbit)
{
	unsigned int bit;
	u8 *virtio_bits;
	u8 bytes;

	bytes = virtinput_cfg_select(vi, select, subsel);
	if (!bytes)
		return;
	if (bitcount > bytes * 8)
		bitcount = bytes * 8;

	/*
	 * Bitmap in virtio config space is a simple stream of bytes,
	 * with the first byte carrying bits 0-7, second bits 8-15 and
	 * so on.
	 */
	virtio_bits = kzalloc(bytes, GFP_KERNEL);
	if (!virtio_bits)
		return;
	virtio_cread_bytes(vi->vdev, offsetof(struct virtio_input_config,
					      u.bitmap),
			   virtio_bits, bytes);
	for (bit = 0; bit < bitcount; bit++) {
		if (virtio_bits[bit / 8] & (1 << (bit % 8)))
			__set_bit(bit, bits);
	}
	kfree(virtio_bits);

	if (select == VIRTIO_INPUT_CFG_EV_BITS)
		__set_bit(subsel, evbit);
}

static void virtinput_cfg_abs(struct virtio_input *vi, int abs,
			      struct virtinput_absinfo *info)
{
	virtinput_cfg_select(vi, VIRTIO_INPUT_CFG_ABS_INFO, abs);
	virtio_cread_le(vi->vdev, struct virtio_input_config, u.abs.min,
			&info->min);
	virtio_cread_le(vi->vdev, struct virtio_input_config, u.abs.max,
			&info->max);
	virtio_cread_le(vi->vdev, struct virtio_input_config, u.abs.res,
			&info->res);
	virtio_cread_le(vi->vdev, struct virtio_input_config, u.abs.fuzz,
			&info->fuzz);
	virtio_cread_le(vi->vdev, struct virtio_input_config, u.abs.flat,
			&info->flat);
}

static int virtinput_init_vqs(struct virtio_input *vi)
{
	struct virtqueue_info vqs_info[] = {
		{ "events", virtinput_recv_events },
		{ "status", virtinput_recv_status },
	};
	struct virtqueue *vqs[2];
	int err;

	err = virtio_find_vqs(vi->vdev, 2, vqs, vqs_info, NULL);
	if (err)
		return err;
	vi->evt = vqs[0];
	vi->sts = vqs[1];

	return 0;
}

static void virtinput_fill_evt(struct virtio_input *vi)
{
	unsigned long flags;
	int i, size;

	spin_lock_irqsave(&vi->lock, flags);
	size = virtqueue_get_vring_size(vi->evt);
	if (size > ARRAY_SIZE(vi->evts))
		size = ARRAY_SIZE(vi->evts);
	for (i = 0; i < size; i++)
		virtinput_queue_evtbuf(vi, &vi->evts[i]);
	virtqueue_kick(vi->evt);
	spin_unlock_irqrestore(&vi->lock, flags);
}

/* Read everything the device reports about itself, in one pass. */
static void virtinput_read_config(struct virtio_input *vi,
				  struct virtinput_config *cfg)
{
	struct virtio_device *vdev = vi->vdev;
	size_t size;
	int abs;

	size = virtinput_cfg_select(vi, VIRTIO_INPUT_CFG_ID_NAME, 0);
	virtio_cread_bytes(vdev, offsetof(struct virtio_input_config,
					  u.string),
			   cfg->name, min(size, sizeof(cfg->name)));
	size = virtinput_cfg_select(vi, VIRTIO_INPUT_CFG_ID_SERIAL, 0);
	virtio_cread_bytes(vdev, offsetof(struct virtio_input_config,
					  u.string),
			   cfg->serial, min(size, sizeof(cfg->serial)));

	size = virtinput_cfg_select(vi, VIRTIO_INPUT_CFG_ID_DEVIDS, 0);
	if (size >= sizeof(struct virtio_input_devids)) {
		virtio_cread_le(vdev, struct virtio_input_config,
				u.ids.bustype, &cfg->bustype);
		virtio_cread_le(vdev, struct virtio_input_config,
				u.ids.vendor, &cfg->vendor);
		virtio_cread_le(vdev, struct virtio_input_config,
				u.ids.product, &cfg->product);
		virtio_cread_le(vdev, struct virtio_input_config,
				u.ids.version, &cfg->version);
	} else {
		cfg->bustype = BUS_VIRTUAL;
	}

	virtinput_cfg_bits(vi, VIRTIO_INPUT_CFG_PROP_BITS, 0,
			   cfg->propbit, INPUT_PROP_CNT, cfg->evbit);
	size = virtinput_cfg_select(vi, VIRTIO_INPUT_CFG_EV_BITS, EV_REP);
	if (size)
		__set_bit(EV_REP, cfg->evbit);

	/* device -> kernel */
	virtinput_cfg_bits(vi, VIRTIO_INPUT_CFG_EV_BITS, EV_KEY,
			   cfg->keybit, KEY_CNT, cfg->evbit);
	virtinput_cfg_bits(vi, VIRTIO_INPUT_CFG_EV_BITS, EV_REL,
			   cfg->relbit, REL_CNT, cfg->evbit);
	virtinput_cfg_bits(vi, VIRTIO_INPUT_CFG_EV_BITS, EV_ABS,
			   cfg->absbit, ABS_CNT, cfg->evbit);
	virtinput_cfg_bits(vi, VIRTIO_INPUT_CFG_EV_BITS, EV_MSC,
			   cfg->mscbit, MSC_CNT, cfg->evbit);
	virtinput_cfg_bits(vi, VIRTIO_INPUT_CFG_EV_BITS, EV_SW,
			   cfg->swbit,  SW_CNT, cfg->evbit);

	/* kernel -> device */
	virtinput_cfg_bits(vi, VIRTIO_INPUT_CFG_EV_BITS, EV_LED,
			   cfg->ledbit, LED_CNT, cfg->evbit);
	virtinput_cfg_bits(vi, VIRTIO_INPUT_CFG_EV_BITS, EV_SND,
			   cfg->sndbit, SND_CNT, cfg->evbit);

	if (test_bit(EV_ABS, cfg->evbit)) {
		for (abs = 0; abs < ABS_CNT; abs++) {
			if (test_bit(abs, cfg->absbit))
				virtinput_cfg_abs(vi, abs, &cfg->abs[abs]);
		}
	}
}

/* A device that reports no event type has no input device. */
static bool virtinput_config_empty(const struct virtinput_config *cfg)
{
	return bitmap_empty(cfg->evbit, EV_CNT);
}

/*
 * Register an input device from cfg, which stays the owner of the strings
 * the device names and must outlive it.
 */
static int virtinput_register(struct virtio_input *vi,
			      struct virtinput_config *cfg)
{
	struct input_dev *idev;
	int abs, err, nslots;

	idev = input_allocate_device();
	if (!idev)
		return -ENOMEM;
	input_set_drvdata(idev, vi);

	snprintf(vi->phys, sizeof(vi->phys),
		 "virtio%d/input0", vi->vdev->index);
	idev->name = cfg->name;
	idev->phys = vi->phys;
	idev->uniq = cfg->serial;
	idev->id.bustype = cfg->bustype;
	idev->id.vendor = cfg->vendor;
	idev->id.product = cfg->product;
	idev->id.version = cfg->version;

	bitmap_copy(idev->propbit, cfg->propbit, INPUT_PROP_CNT);
	bitmap_copy(idev->evbit, cfg->evbit, EV_CNT);
	bitmap_copy(idev->keybit, cfg->keybit, KEY_CNT);
	bitmap_copy(idev->relbit, cfg->relbit, REL_CNT);
	bitmap_copy(idev->absbit, cfg->absbit, ABS_CNT);
	bitmap_copy(idev->mscbit, cfg->mscbit, MSC_CNT);
	bitmap_copy(idev->swbit, cfg->swbit, SW_CNT);
	bitmap_copy(idev->ledbit, cfg->ledbit, LED_CNT);
	bitmap_copy(idev->sndbit, cfg->sndbit, SND_CNT);

	idev->dev.parent = &vi->vdev->dev;
	idev->event = virtinput_status;

	if (test_bit(EV_ABS, idev->evbit)) {
		for (abs = 0; abs < ABS_CNT; abs++) {
			if (!test_bit(abs, idev->absbit))
				continue;
			input_set_abs_params(idev, abs, cfg->abs[abs].min,
					     cfg->abs[abs].max,
					     cfg->abs[abs].fuzz,
					     cfg->abs[abs].flat);
			input_abs_set_res(idev, abs, cfg->abs[abs].res);
		}

		if (test_bit(ABS_MT_SLOT, idev->absbit)) {
			nslots = input_abs_get_max(idev, ABS_MT_SLOT) + 1;
			err = input_mt_init_slots(idev, nslots, 0);
			if (err)
				goto err_free;
		}
	}

	err = input_register_device(idev);
	if (err)
		goto err_free;

	vi->config = cfg;
	rcu_assign_pointer(vi->idev, idev);
	return 0;

err_free:
	input_free_device(idev);
	return err;
}

/*
 * Remove the input device, which releases its keys in the input core. Its
 * configuration goes with it. The events that arrive after this are dropped.
 */
static void virtinput_unregister(struct virtio_input *vi)
{
	struct input_dev *idev = rcu_dereference_protected(vi->idev, true);

	if (!idev)
		return;
	rcu_assign_pointer(vi->idev, NULL);
	/* Wait out the event delivery that may still be using it. */
	synchronize_rcu();
	input_unregister_device(idev);
	kfree(vi->config);
	vi->config = NULL;
}

/*
 * The host plugs and unplugs the device while the guest runs and raises a
 * configuration change for each. The device answers what it can do when it is
 * read and nothing ties the reads of one change together, so read it all
 * again, and register the input device afresh when anything differs from what
 * it was registered with. Answer every change that leaves a registered input
 * device, also one that finds it registered already (virtio_input_uml.h).
 */
static void virtinput_config_work(struct work_struct *work)
{
	struct virtio_input *vi =
		container_of(work, struct virtio_input, config_work);
	struct virtinput_config *cfg;
	unsigned long flags;
	bool ready;
	int err;

	spin_lock_irqsave(&vi->lock, flags);
	ready = vi->ready;
	spin_unlock_irqrestore(&vi->lock, flags);
	if (!ready)
		return;

	cfg = kzalloc(sizeof(*cfg), GFP_KERNEL);
	if (!cfg) {
		/* The change must not go unanswered; try again shortly. */
		msleep(10);
		virtinput_queue_config(vi);
		return;
	}
	virtinput_read_config(vi, cfg);

	/*
	 * A change that came in while the device was read may have split the
	 * reads between two states of it, and the work queued for that change
	 * reads and answers it all again, so drop this one.
	 */
	if (work_pending(work)) {
		kfree(cfg);
		return;
	}

	if (rcu_access_pointer(vi->idev)) {
		if (!memcmp(cfg, vi->config, sizeof(*cfg))) {
			kfree(cfg);
			virtinput_notify_registration(vi, true);
			return;
		}
		virtinput_unregister(vi);
		virtinput_notify_registration(vi, false);
	}

	if (virtinput_config_empty(cfg)) {
		kfree(cfg);
		return;
	}
	err = virtinput_register(vi, cfg);
	if (err) {
		dev_err(&vi->vdev->dev,
			"cannot register the input device: %d\n", err);
		kfree(cfg);
		return;
	}
	virtinput_notify_registration(vi, true);
}

static void virtinput_config_changed(struct virtio_device *vdev)
{
	struct virtio_input *vi = vdev->priv;

	/* Called with the configuration lock held, and reading is a request. */
	virtinput_queue_config(vi);
}

static int virtinput_probe(struct virtio_device *vdev)
{
	struct virtinput_config *cfg;
	struct virtio_input *vi;
	unsigned long flags;
	int err;

	if (!virtio_has_feature(vdev, VIRTIO_F_VERSION_1))
		return -ENODEV;

	vi = kzalloc(sizeof(*vi), GFP_KERNEL);
	if (!vi)
		return -ENOMEM;

	vdev->priv = vi;
	vi->vdev = vdev;
	spin_lock_init(&vi->lock);
	INIT_WORK(&vi->config_work, virtinput_config_work);

	err = virtinput_init_vqs(vi);
	if (err)
		goto err_init_vq;

	cfg = kzalloc(sizeof(*cfg), GFP_KERNEL);
	if (!cfg) {
		err = -ENOMEM;
		goto err_config_alloc;
	}
	virtinput_read_config(vi, cfg);

	virtio_device_ready(vdev);
	vi->ready = true;
	if (virtinput_config_empty(cfg)) {
		kfree(cfg);
	} else {
		err = virtinput_register(vi, cfg);
		if (err) {
			kfree(cfg);
			goto err_register;
		}
	}

	/*
	 * Post the event buffers whether or not there is an input device: the
	 * host answers a device as unplugged until its driver has done so, and
	 * the change that plugs it follows.
	 */
	virtinput_fill_evt(vi);
	if (rcu_access_pointer(vi->idev))
		virtinput_notify_registration(vi, true);
	return 0;

err_register:
	spin_lock_irqsave(&vi->lock, flags);
	vi->ready = false;
	spin_unlock_irqrestore(&vi->lock, flags);
	virtio_reset_device(vdev);
err_config_alloc:
	vdev->config->del_vqs(vdev);
err_init_vq:
	kfree(vi);
	return err;
}

static void virtinput_remove(struct virtio_device *vdev)
{
	struct virtio_input *vi = vdev->priv;
	void *buf;
	unsigned long flags;

	spin_lock_irqsave(&vi->lock, flags);
	vi->ready = false;
	spin_unlock_irqrestore(&vi->lock, flags);

	cancel_work_sync(&vi->config_work);
	/* Callbacks use vi->idev. */
	virtio_reset_device(vdev);
	virtinput_unregister(vi);
	while ((buf = virtqueue_detach_unused_buf(vi->sts)) != NULL)
		kfree(buf);
	vdev->config->del_vqs(vdev);
	kfree(vi);
}

#ifdef CONFIG_PM_SLEEP
static int virtinput_freeze(struct virtio_device *vdev)
{
	struct virtio_input *vi = vdev->priv;
	unsigned long flags;
	void *buf;

	spin_lock_irqsave(&vi->lock, flags);
	vi->ready = false;
	spin_unlock_irqrestore(&vi->lock, flags);

	cancel_work_sync(&vi->config_work);
	virtio_reset_device(vdev);
	while ((buf = virtqueue_detach_unused_buf(vi->sts)) != NULL)
		kfree(buf);
	vdev->config->del_vqs(vdev);
	return 0;
}

static int virtinput_restore(struct virtio_device *vdev)
{
	struct virtio_input *vi = vdev->priv;
	int err;

	err = virtinput_init_vqs(vi);
	if (err)
		return err;

	virtio_device_ready(vdev);
	vi->ready = true;
	virtinput_fill_evt(vi);
	/*
	 * The device was reset and may have been plugged or unplugged while
	 * the guest slept without a change reaching it.
	 */
	virtinput_queue_config(vi);
	return 0;
}
#endif

static unsigned int features[] = {
	/* none */
};
static const struct virtio_device_id id_table[] = {
	{ VIRTIO_ID_INPUT, VIRTIO_DEV_ANY_ID },
	{ 0 },
};

static struct virtio_driver virtio_input_driver = {
	.driver.name         = KBUILD_MODNAME,
	.feature_table       = features,
	.feature_table_size  = ARRAY_SIZE(features),
	.id_table            = id_table,
	.probe               = virtinput_probe,
	.remove              = virtinput_remove,
	.config_changed      = virtinput_config_changed,
#ifdef CONFIG_PM_SLEEP
	.freeze	             = virtinput_freeze,
	.restore             = virtinput_restore,
#endif
};

module_virtio_driver(virtio_input_driver);
MODULE_DEVICE_TABLE(virtio, id_table);

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("Virtio input device driver");
MODULE_AUTHOR("Gerd Hoffmann <kraxel@redhat.com>");
