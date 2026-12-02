// SPDX-License-Identifier: GPL-2.0-only
/*
 * Kernarium host battery transport.
 *
 * This is a local experimental Virtio protocol. Device ID 65535 is the
 * backwards-growing experimental ID reserved by the Virtio specification.
 * The device has no configuration space and one queue, status, on which the
 * driver sends a request and the device answers with the host battery's
 * state {le32 version; u8 percentage; u8 status; u8 present;
 * u8 external_power}:
 *
 *   version 1, {le32 version}: the device answers at once, and the driver
 *     asks again every five seconds;
 *   version 2, {le32 version; u8 percentage; u8 status; u8 present;
 *     u8 external_power}, with feature bit 0 (KERNARIUM_BATTERY_F_WATCH): the
 *     request carries the state the driver has, and the device answers once
 *     its own state differs, so the driver keeps one request with the device
 *     and sends the next when the answer comes. The first request carries no
 *     state (percentage 255) and is answered at once.
 *
 * A suspend disables the queue: the request waits in the ring and the device
 * answers it after the resume. The driver is not a wake source.
 */

#include <linux/types.h>
#include <linux/device.h>
#include <linux/err.h>
#include <linux/jiffies.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/power_supply.h>
#include <linux/scatterlist.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/string.h>
#include <linux/virtio.h>
#include <linux/virtio_config.h>
#include <linux/workqueue.h>

#define VIRTIO_ID_KERNARIUM_BATTERY	65535
#define KERNARIUM_BATTERY_VERSION	1
#define KERNARIUM_BATTERY_WATCH_VERSION	2
#define KERNARIUM_BATTERY_F_WATCH	0
#define KERNARIUM_BATTERY_NO_STATE	255
#define KERNARIUM_BATTERY_POLL_MS	5000

enum kernarium_battery_status {
	KERNARIUM_BATTERY_STATUS_UNKNOWN,
	KERNARIUM_BATTERY_STATUS_CHARGING,
	KERNARIUM_BATTERY_STATUS_DISCHARGING,
	KERNARIUM_BATTERY_STATUS_NOT_CHARGING,
	KERNARIUM_BATTERY_STATUS_FULL,
};

struct kernarium_battery_request {
	__le32 version;
} __packed;

struct kernarium_battery_watch {
	__le32 version;
	u8 percentage;
	u8 status;
	u8 present;
	u8 external_power;
} __packed;

struct kernarium_battery_state {
	__le32 version;
	u8 percentage;
	u8 status;
	u8 present;
	u8 external_power;
} __packed;

struct kernarium_battery {
	struct virtio_device *vdev;
	struct virtqueue *vq;
	struct delayed_work poll_work;
	/* Serializes cached state and virtqueue access against its callback. */
	spinlock_t lock;
	/* The device answers a request only when its state has changed. */
	bool watch;
	/* The cached state came from the device. */
	bool known;
	bool request_pending;
	union {
		struct kernarium_battery_request poll;
		struct kernarium_battery_watch watch;
	} request;
	struct kernarium_battery_state response;
	u8 percentage;
	u8 status;
	bool present;
	bool external_power;
	struct power_supply *battery;
	struct power_supply *mains;
};

static enum power_supply_property kernarium_battery_properties[] = {
	POWER_SUPPLY_PROP_STATUS,
	POWER_SUPPLY_PROP_PRESENT,
	POWER_SUPPLY_PROP_CAPACITY,
};

static enum power_supply_property kernarium_mains_properties[] = {
	POWER_SUPPLY_PROP_ONLINE,
};

static int kernarium_power_supply_status(u8 status)
{
	switch (status) {
	case KERNARIUM_BATTERY_STATUS_CHARGING:
		return POWER_SUPPLY_STATUS_CHARGING;
	case KERNARIUM_BATTERY_STATUS_DISCHARGING:
		return POWER_SUPPLY_STATUS_DISCHARGING;
	case KERNARIUM_BATTERY_STATUS_NOT_CHARGING:
		return POWER_SUPPLY_STATUS_NOT_CHARGING;
	case KERNARIUM_BATTERY_STATUS_FULL:
		return POWER_SUPPLY_STATUS_FULL;
	default:
		return POWER_SUPPLY_STATUS_UNKNOWN;
	}
}

static int kernarium_battery_get_property(struct power_supply *psy,
					  enum power_supply_property property,
					  union power_supply_propval *value)
{
	struct kernarium_battery *battery = power_supply_get_drvdata(psy);
	unsigned long flags;
	u8 percentage;
	u8 status;
	bool present;

	spin_lock_irqsave(&battery->lock, flags);
	percentage = battery->percentage;
	status = battery->status;
	present = battery->present;
	spin_unlock_irqrestore(&battery->lock, flags);

	switch (property) {
	case POWER_SUPPLY_PROP_STATUS:
		value->intval = kernarium_power_supply_status(status);
		return 0;
	case POWER_SUPPLY_PROP_PRESENT:
		value->intval = present;
		return 0;
	case POWER_SUPPLY_PROP_CAPACITY:
		value->intval = percentage;
		return 0;
	default:
		return -EINVAL;
	}
}

static int kernarium_mains_get_property(struct power_supply *psy,
					enum power_supply_property property,
					union power_supply_propval *value)
{
	struct kernarium_battery *battery = power_supply_get_drvdata(psy);
	unsigned long flags;
	bool external_power;

	if (property != POWER_SUPPLY_PROP_ONLINE)
		return -EINVAL;

	spin_lock_irqsave(&battery->lock, flags);
	external_power = battery->external_power;
	spin_unlock_irqrestore(&battery->lock, flags);
	value->intval = external_power;
	return 0;
}

static const struct power_supply_desc kernarium_battery_desc = {
	.name = "battery",
	.type = POWER_SUPPLY_TYPE_BATTERY,
	.properties = kernarium_battery_properties,
	.num_properties = ARRAY_SIZE(kernarium_battery_properties),
	.get_property = kernarium_battery_get_property,
};

static const struct power_supply_desc kernarium_mains_desc = {
	.name = "kernarium-mains",
	.type = POWER_SUPPLY_TYPE_MAINS,
	.properties = kernarium_mains_properties,
	.num_properties = ARRAY_SIZE(kernarium_mains_properties),
	.get_property = kernarium_mains_get_property,
};

static bool kernarium_battery_valid(const struct kernarium_battery *battery,
				    const struct kernarium_battery_state *state)
{
	u32 version = battery->watch ? KERNARIUM_BATTERY_WATCH_VERSION :
		KERNARIUM_BATTERY_VERSION;

	return le32_to_cpu(state->version) == version &&
		state->percentage <= 100 &&
		state->status <= KERNARIUM_BATTERY_STATUS_FULL &&
		state->present <= 1 && state->external_power <= 1;
}

static void kernarium_battery_done(struct virtqueue *vq)
{
	struct kernarium_battery *battery = vq->vdev->priv;
	struct kernarium_battery *token;
	unsigned long flags;
	unsigned int length;
	bool changed = false;
	bool answered = false;
	bool received = false;

	for (;;) {
		spin_lock_irqsave(&battery->lock, flags);
		token = virtqueue_get_buf(vq, &length);
		if (!token) {
			spin_unlock_irqrestore(&battery->lock, flags);
			break;
		}
		if (token != battery) {
			spin_unlock_irqrestore(&battery->lock, flags);
			dev_warn(&battery->vdev->dev,
				 "received an unknown battery response token\n");
			continue;
		}

		battery->request_pending = false;
		received = true;
		if (length == sizeof(battery->response) &&
		    kernarium_battery_valid(battery, &battery->response)) {
			answered = true;
			battery->known = true;
			changed = battery->percentage != battery->response.percentage ||
				battery->status != battery->response.status ||
				battery->present != battery->response.present ||
				battery->external_power !=
					battery->response.external_power;
			battery->percentage = battery->response.percentage;
			battery->status = battery->response.status;
			battery->present = battery->response.present;
			battery->external_power = battery->response.external_power;
		}
		spin_unlock_irqrestore(&battery->lock, flags);
	}

	if (changed) {
		power_supply_changed(battery->battery);
		power_supply_changed(battery->mains);
	}

	/*
	 * A watched request is sent again as soon as it is answered. One the
	 * device returned without a state, as a reset of the device does, is
	 * sent again after the poll interval rather than at once.
	 */
	if (battery->watch && received)
		schedule_delayed_work(&battery->poll_work, answered ? 0 :
				      msecs_to_jiffies(KERNARIUM_BATTERY_POLL_MS));
}

static void kernarium_battery_poll(struct work_struct *work)
{
	struct kernarium_battery *battery;
	struct scatterlist request_sg;
	struct scatterlist response_sg;
	struct scatterlist *sgs[] = { &request_sg, &response_sg };
	size_t request_size;
	unsigned long flags;
	int error;

	battery = container_of(to_delayed_work(work),
			       struct kernarium_battery, poll_work);

	spin_lock_irqsave(&battery->lock, flags);
	if (battery->request_pending) {
		spin_unlock_irqrestore(&battery->lock, flags);
		goto reschedule;
	}

	if (battery->watch) {
		struct kernarium_battery_watch *watch = &battery->request.watch;

		watch->version = cpu_to_le32(KERNARIUM_BATTERY_WATCH_VERSION);
		watch->percentage = battery->known ? battery->percentage :
			KERNARIUM_BATTERY_NO_STATE;
		watch->status = battery->status;
		watch->present = battery->present;
		watch->external_power = battery->external_power;
		request_size = sizeof(*watch);
	} else {
		battery->request.poll.version =
			cpu_to_le32(KERNARIUM_BATTERY_VERSION);
		request_size = sizeof(battery->request.poll);
	}
	memset(&battery->response, 0, sizeof(battery->response));
	sg_init_one(&request_sg, &battery->request, request_size);
	sg_init_one(&response_sg, &battery->response, sizeof(battery->response));
	error = virtqueue_add_sgs(battery->vq, sgs, 1, 1, battery, GFP_ATOMIC);
	if (!error)
		battery->request_pending = true;
	spin_unlock_irqrestore(&battery->lock, flags);

	if (error) {
		dev_warn_ratelimited(&battery->vdev->dev,
				     "could not queue host battery request: %d\n",
				     error);
	} else if (!virtqueue_kick(battery->vq)) {
		dev_warn_ratelimited(&battery->vdev->dev,
				     "could not notify the host battery device\n");
	}

	/* A watched request that is with the device needs no timer. */
	if (battery->watch && !error)
		return;
reschedule:
	if (!battery->watch || !battery->request_pending)
		schedule_delayed_work(&battery->poll_work,
				      msecs_to_jiffies(KERNARIUM_BATTERY_POLL_MS));
}

static int kernarium_battery_probe(struct virtio_device *vdev)
{
	struct power_supply_config supply_config = {};
	struct kernarium_battery *battery;

	battery = devm_kzalloc(&vdev->dev, sizeof(*battery), GFP_KERNEL);
	if (!battery)
		return -ENOMEM;

	battery->vdev = vdev;
	battery->percentage = 100;
	battery->status = KERNARIUM_BATTERY_STATUS_FULL;
	battery->present = true;
	battery->external_power = true;
	battery->watch = virtio_has_feature(vdev, KERNARIUM_BATTERY_F_WATCH);
	spin_lock_init(&battery->lock);
	INIT_DELAYED_WORK(&battery->poll_work, kernarium_battery_poll);
	vdev->priv = battery;

	battery->vq = virtio_find_single_vq(vdev, kernarium_battery_done,
					    "status");
	if (IS_ERR(battery->vq))
		return dev_err_probe(&vdev->dev, PTR_ERR(battery->vq),
				     "could not create battery status queue\n");

	supply_config.drv_data = battery;
	battery->battery = devm_power_supply_register(&vdev->dev,
						      &kernarium_battery_desc,
						       &supply_config);
	if (IS_ERR(battery->battery))
		goto delete_queues;

	battery->mains = devm_power_supply_register(&vdev->dev,
						    &kernarium_mains_desc,
						     &supply_config);
	if (IS_ERR(battery->mains))
		goto delete_queues;

	schedule_delayed_work(&battery->poll_work, msecs_to_jiffies(100));
	return 0;

delete_queues:
	vdev->config->del_vqs(vdev);
	return dev_err_probe(&vdev->dev,
		IS_ERR(battery->mains) ? PTR_ERR(battery->mains) :
		PTR_ERR(battery->battery),
		"could not register battery power supplies\n");
}

static void kernarium_battery_remove(struct virtio_device *vdev)
{
	struct kernarium_battery *battery = vdev->priv;

	/*
	 * The reset ends the callbacks, which queue the work again in watch
	 * mode, before the work is cancelled.
	 */
	virtio_reset_device(vdev);
	cancel_delayed_work_sync(&battery->poll_work);
	vdev->config->del_vqs(vdev);
}

static const struct virtio_device_id kernarium_battery_id_table[] = {
	{ VIRTIO_ID_KERNARIUM_BATTERY, VIRTIO_DEV_ANY_ID },
	{ },
};
MODULE_DEVICE_TABLE(virtio, kernarium_battery_id_table);

static const unsigned int kernarium_battery_features[] = {
	KERNARIUM_BATTERY_F_WATCH,
};

static struct virtio_driver kernarium_battery_driver = {
	.driver.name = KBUILD_MODNAME,
	.driver.owner = THIS_MODULE,
	.feature_table = kernarium_battery_features,
	.feature_table_size = ARRAY_SIZE(kernarium_battery_features),
	.id_table = kernarium_battery_id_table,
	.probe = kernarium_battery_probe,
	.remove = kernarium_battery_remove,
};
module_virtio_driver(kernarium_battery_driver);

MODULE_DESCRIPTION("Kernarium host battery Virtio driver");
MODULE_LICENSE("GPL");
