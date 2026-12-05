// SPDX-License-Identifier: GPL-2.0

#include <linux/etherdevice.h>
#include <linux/init.h>
#include <linux/interrupt.h>
#include <linux/moduleparam.h>
#include <linux/netdevice.h>
#include <linux/pm_wakeup.h>
#include <linux/skbuff.h>
#include <linux/string.h>
#include <net/darwin_hostnet.h>
#include <darwin_net.h>
#include <darwin_hostnet.h>
#include <irq_kern.h>
#include <kern_util.h>

/* The bridge's DARWIN_UML_NET_FRAME_SIZE, which kernel code cannot include. */
#define DARWIN_NET_FRAME_SIZE 2048

/*
 * Received frames wake a suspend the guest started itself, as a phone's
 * wireless interface does, and keep the guest awake for this long after each
 * burst, so that the stack and the task the frames are for can answer before
 * an automatic suspend begins again.  A suspend the host asked for is not
 * woken by the network.  darwin_net_kern.guest_wake=0 turns the wake and the
 * hold off.
 */
#define DARWIN_NET_RX_WAKE_MS 500

static bool darwin_net_guest_wake = true;
module_param_named(guest_wake, darwin_net_guest_wake, bool, 0444);
MODULE_PARM_DESC(guest_wake, "Let received frames wake a suspend the guest started");

static struct wakeup_source *darwin_net_wakeup;

/*
 * darwin_net.mode=null|host|tproxy: how the host connects the guest
 * (include/net/darwin_hostnet.h).  /sys/module/darwin_net/parameters/mode
 * reads the mode in effect, which for an unstated one is "host" when the
 * host offers its network to mirror and "user" when it offers a user
 * network.
 */
static enum darwin_net_mode darwin_net_mode_value;

static const char *const darwin_net_mode_names[] = {
	[DARWIN_NET_MODE_NULL] = "null",
	[DARWIN_NET_MODE_HOST] = "host",
	[DARWIN_NET_MODE_TPROXY] = "tproxy",
};

enum darwin_net_mode darwin_net_mode(void)
{
	return darwin_net_mode_value;
}

static int darwin_net_mode_set(const char *value,
			       const struct kernel_param *kp)
{
	unsigned int mode;

	for (mode = DARWIN_NET_MODE_NULL;
	     mode < ARRAY_SIZE(darwin_net_mode_names); mode++)
		if (sysfs_streq(value, darwin_net_mode_names[mode])) {
			darwin_net_mode_value = mode;
			return 0;
		}
	pr_warn("Darwin network: unknown mode \"%s\"\n", value);
	return -EINVAL;
}

static int darwin_net_mode_get(char *buffer, const struct kernel_param *kp)
{
	const char *name;

	if (darwin_net_mode_value != DARWIN_NET_MODE_UNSET)
		name = darwin_net_mode_names[darwin_net_mode_value];
	else if (IS_ENABLED(CONFIG_UML_DARWIN_HOST_NETWORK) &&
		 darwin_uml_hnet_irq_fd() >= 0)
		name = "host";
	else
		name = "user";
	return sysfs_emit(buffer, "%s\n", name);
}

static const struct kernel_param_ops darwin_net_mode_ops = {
	.set = darwin_net_mode_set,
	.get = darwin_net_mode_get,
};

#undef MODULE_PARAM_PREFIX
#define MODULE_PARAM_PREFIX "darwin_net."
module_param_cb(mode, &darwin_net_mode_ops, NULL, 0444);
MODULE_PARM_DESC(mode, "How the host connects the guest: null, host or tproxy");

struct darwin_net_private {
	struct net_device *device;
	struct napi_struct napi;
	int backend_ready;
	int receive_irq;
	unsigned char receive_frame[DARWIN_NET_FRAME_SIZE];
};

/*
 * NAPI owns the receive path. The host readiness descriptor is level
 * triggered, so draining it from the interrupt handler re-arms the interrupt
 * immediately and a sustained stream never lets the CPU leave interrupt
 * context - a textbook receive livelock. Budgeted softirq polling is what
 * bounds that, exactly as arch/um/drivers/vector_kern.c already does.
 */
static int darwin_net_poll(struct napi_struct *napi, int budget)
{
	struct darwin_net_private *private =
		container_of(napi, struct darwin_net_private, napi);
	struct net_device *device = private->device;
	int work_done = 0;

	/* Serialized by NAPI, so the single receive frame needs no lock. */
	while (work_done < budget) {
		struct sk_buff *buffer;
		int length = darwin_uml_net_read(private->receive_frame,
						 sizeof(private->receive_frame));

		if (length <= 0)
			break;
		work_done++;
		/* The provider is the embedder's: a frame longer than the buffer
		 * would copy past it, and one shorter than an Ethernet header
		 * would let eth_type_trans() read past the copied data. */
		if (length < ETH_HLEN ||
		    length > (int)sizeof(private->receive_frame)) {
			device->stats.rx_length_errors++;
			device->stats.rx_errors++;
			continue;
		}
		buffer = netdev_alloc_skb_ip_align(device, length);
		if (buffer == NULL) {
			device->stats.rx_dropped++;
			continue;
		}
		skb_put_data(buffer, private->receive_frame, length);
		buffer->protocol = eth_type_trans(buffer, device);
		device->stats.rx_packets++;
		device->stats.rx_bytes += length;
		napi_gro_receive(napi, buffer);
	}
	/* Short of budget means the descriptor drained; anything that arrives
	 * after this point raises the level-triggered interrupt again. */
	if (work_done < budget)
		napi_complete_done(napi, work_done);
	return work_done;
}

static irqreturn_t darwin_net_interrupt(int irq, void *data)
{
	struct net_device *device = data;
	struct darwin_net_private *private = netdev_priv(device);

	(void)irq;
	if (!private->backend_ready || !netif_running(device))
		return IRQ_NONE;
	/*
	 * A frame that arrives while the guest starts a suspend aborts it, and
	 * one that ended a suspend holds the guest awake.  The host's own
	 * suspend ignores both: only the host's wake ends it.
	 */
	if (darwin_net_wakeup && !um_suspend_host_requested())
		pm_wakeup_ws_event(darwin_net_wakeup, DARWIN_NET_RX_WAKE_MS,
				   true);
	napi_schedule(&private->napi);
	return IRQ_HANDLED;
}

static netdev_tx_t darwin_net_transmit(struct sk_buff *buffer,
				       struct net_device *device)
{
	struct darwin_net_private *private = netdev_priv(device);
	int result;

	if (!private->backend_ready) {
		device->stats.tx_dropped++;
		dev_kfree_skb(buffer);
		return NETDEV_TX_OK;
	}
	result = darwin_uml_net_write(buffer->data, buffer->len);
	if (result == 0) {
		device->stats.tx_packets++;
		device->stats.tx_bytes += buffer->len;
	} else {
		device->stats.tx_dropped++;
		device->stats.tx_errors++;
	}
	dev_kfree_skb(buffer);
	return NETDEV_TX_OK;
}

static int darwin_net_open_device(struct net_device *device)
{
	struct darwin_net_private *private = netdev_priv(device);
	int descriptor;
	int irq;

	if (!private->backend_ready)
		return -ENETDOWN;
	descriptor = darwin_uml_net_irq_fd();
	if (descriptor < 0)
		return -ENODEV;
	netif_napi_add(device, &private->napi, darwin_net_poll);
	napi_enable(&private->napi);
	irq = um_request_irq(UM_IRQ_ALLOC, descriptor, IRQ_READ,
			     darwin_net_interrupt, 0, device->name, device);
	if (irq < 0) {
		napi_disable(&private->napi);
		netif_napi_del(&private->napi);
		return irq;
	}
	private->receive_irq = irq;
	device->irq = irq;
	if (darwin_net_wakeup)
		um_irq_set_guest_wake(irq, darwin_net_guest_wake);
	netif_carrier_on(device);
	netif_start_queue(device);
	return 0;
}

static int darwin_net_close_device(struct net_device *device)
{
	struct darwin_net_private *private = netdev_priv(device);

	netif_stop_queue(device);
	if (private->receive_irq >= 0) {
		um_free_irq(private->receive_irq, device);
		private->receive_irq = -1;
	}
	napi_disable(&private->napi);
	netif_napi_del(&private->napi);
	return 0;
}

static const struct net_device_ops darwin_net_device_ops = {
	.ndo_open = darwin_net_open_device,
	.ndo_stop = darwin_net_close_device,
	.ndo_start_xmit = darwin_net_transmit,
	.ndo_set_mac_address = eth_mac_addr,
	.ndo_validate_addr = eth_validate_addr,
};

static int __init darwin_net_init(void)
{
	struct darwin_net_private *private;
	struct net_device *device;
	unsigned char mac[ETH_ALEN] = { };
	unsigned int mtu = ETH_DATA_LEN;
	int backend_result;
	int result;

	/* Only a run that states no mode and offers no host network to
	 * mirror has a user network. */
	if (darwin_net_mode_value != DARWIN_NET_MODE_UNSET ||
	    (IS_ENABLED(CONFIG_UML_DARWIN_HOST_NETWORK) &&
	     darwin_uml_hnet_irq_fd() >= 0))
		return 0;
	device = alloc_etherdev(sizeof(*private));
	if (device == NULL)
		return -ENOMEM;
	private = netdev_priv(device);
	private->device = device;
	private->receive_irq = -1;
	backend_result = darwin_uml_net_open(mac, &mtu);
	private->backend_ready = backend_result == 0;
	device->netdev_ops = &darwin_net_device_ops;
	device->min_mtu = ETH_MIN_MTU;
	device->max_mtu = DARWIN_NET_FRAME_SIZE - ETH_HLEN;
	if (mtu >= device->min_mtu && mtu <= device->max_mtu)
		device->mtu = mtu;
	if (private->backend_ready && is_valid_ether_addr(mac))
		eth_hw_addr_set(device, mac);
	else
		eth_hw_addr_random(device);
	if (!private->backend_ready)
		netif_carrier_off(device);
	if (darwin_net_guest_wake)
		darwin_net_wakeup = wakeup_source_register(NULL,
							   "darwin-net-rx");
	result = register_netdev(device);
	if (result != 0) {
		wakeup_source_unregister(darwin_net_wakeup);
		darwin_net_wakeup = NULL;
		free_netdev(device);
		return result;
	}
	if (private->backend_ready)
		pr_info("Darwin user network: registered %s with user-mode NAT\n",
			device->name);
	else
		pr_warn("Darwin user network: %s registered without host carrier "
			"(%d)\n",
			device->name, backend_result);
	return 0;
}
late_initcall(darwin_net_init);
