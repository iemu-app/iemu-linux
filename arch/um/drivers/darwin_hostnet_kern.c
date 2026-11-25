// SPDX-License-Identifier: GPL-2.0
/*
 * Darwin host network: a guest that mirrors the host's network instead of
 * joining a user network.  Its host sockets carry every TCP, UDP and ping
 * socket to the host, so no frame needs to leave the guest; what the guest
 * needs is a network device whose addresses are the host's own, for the
 * framework that manages it and for the programs that list the guest's
 * addresses and bind them.
 *
 * hostlink0 is that device's carrier: an Ethernet device a virt_wifi
 * station stacks on (Android's wlan0).  Nothing it is given leaves it.  It
 * answers the station's DHCP with the IPv4 address of the host's primary
 * interface, a router on that subnet and the name server the host's
 * sockets answer, so the station's address is the host's; it answers ARP
 * for every address but the station's own, so the guest's neighbours are
 * always reachable; it drops the rest.  When the host's lease changes, the
 * carrier drops for a while, the station is disconnected, and it connects
 * and asks again.
 *
 * Without a primary IPv4 address the lease is 192.0.0.2/29, the address
 * block of RFC 7335, so the station stays connected while the host has
 * only IPv6; while the host has no network at all, the lease stays as it
 * was.
 */

#include <linux/etherdevice.h>
#include <linux/if_arp.h>
#include <linux/init.h>
#include <linux/interrupt.h>
#include <linux/ip.h>
#include <linux/netdevice.h>
#include <linux/rtnetlink.h>
#include <linux/skbuff.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/udp.h>
#include <linux/workqueue.h>
#include <net/checksum.h>
#include <net/ip.h>
#include <net/if_inet6.h>
#include <net/addrconf.h>
#include <darwin_hostnet.h>
#include <irq_kern.h>

static_assert(sizeof(struct darwin_uml_hnet_interface) == 32);
static_assert(sizeof(struct darwin_uml_hnet_address) == 24);
static_assert(sizeof(struct darwin_uml_hnet_state) == 44);

/* Room for a snapshot; a host with more lists only these. */
#define HOSTNET_INTERFACES 64
#define HOSTNET_ADDRESSES 256

/* How long the carrier stays off when the lease changes: longer than
 * linkwatch takes to report it, so the station sees the loss. */
#define HOSTNET_CARRIER_HOLD (2 * HZ)

#define DHCP_SERVER_PORT 67
#define DHCP_CLIENT_PORT 68
#define DHCP_FIXED_SIZE 236
#define DHCP_MAGIC 0x63825363
#define DHCP_MINIMUM_REPLY 300

#define DHCP_DISCOVER 1
#define DHCP_OFFER 2
#define DHCP_REQUEST 3
#define DHCP_ACK 5
#define DHCP_NAK 6
#define DHCP_INFORM 8

#define DHCP_OPTION_PAD 0
#define DHCP_OPTION_SUBNET_MASK 1
#define DHCP_OPTION_ROUTER 3
#define DHCP_OPTION_DNS 6
#define DHCP_OPTION_MTU 26
#define DHCP_OPTION_BROADCAST 28
#define DHCP_OPTION_VENDOR 43
#define DHCP_OPTION_REQUESTED_ADDRESS 50
#define DHCP_OPTION_LEASE_TIME 51
#define DHCP_OPTION_MESSAGE_TYPE 53
#define DHCP_OPTION_SERVER 54
#define DHCP_OPTION_END 255

/* Android's hint that a network is metered (DhcpResults.hasMeteredHint). */
static const char hostnet_metered_hint[] = "ANDROID_METERED";

struct hostnet_lease {
	__be32 address;
	__be32 netmask;
	__be32 router;
	__be32 name_server;
	unsigned int mtu;
	bool metered;
};

struct hostnet {
	struct net_device *device;
	struct work_struct refresh;
	struct delayed_work carrier;
	int irq;
	/* Guards lease and leased. */
	spinlock_t lock;
	struct hostnet_lease lease;
	bool leased;
	/* The router's hardware address: the BOOTP server and every
	 * neighbour the guest resolves. */
	u8 server_mac[ETH_ALEN];
};

struct hostnet_bootp {
	u8 op;
	u8 htype;
	u8 hlen;
	u8 hops;
	__be32 xid;
	__be16 secs;
	__be16 flags;
	__be32 ciaddr;
	__be32 yiaddr;
	__be32 siaddr;
	__be32 giaddr;
	u8 chaddr[16];
	u8 sname[64];
	u8 file[128];
	__be32 magic;
} __packed;

static_assert(sizeof(struct hostnet_bootp) == DHCP_FIXED_SIZE + 4);

static struct hostnet *hostnet_of(struct net_device *device)
{
	return *(struct hostnet **)netdev_priv(device);
}

static __be32 hostnet_mask(unsigned int prefix)
{
	return prefix == 0 ? 0 : htonl(~0u << (32 - prefix));
}

/* The lease the host's present snapshot gives. */
static void hostnet_compute_lease(const struct darwin_uml_hnet_state *state,
				  const struct darwin_uml_hnet_interface *ifs,
				  unsigned int interfaces,
				  const struct darwin_uml_hnet_address *addrs,
				  unsigned int addresses,
				  struct hostnet_lease *lease)
{
	const struct darwin_uml_hnet_address *chosen = NULL;
	unsigned int prefix = 29;
	__be32 network;
	__be32 gateway;
	unsigned int index;

	memset(lease, 0, sizeof(*lease));
	lease->address = htonl(0xc0000002); /* 192.0.0.2 */
	lease->mtu = ETH_DATA_LEN;
	for (index = 0; index < addresses; ++index) {
		const struct darwin_uml_hnet_address *a = &addrs[index];

		if (a->interface != state->primary ||
		    a->family != DARWIN_UML_HNET_INET || a->prefix > 32)
			continue;
		if (!chosen || ((chosen->flags &
				 DARWIN_UML_HNET_ADDRESS_DEPRECATED) &&
				!(a->flags & DARWIN_UML_HNET_ADDRESS_DEPRECATED)))
			chosen = a;
	}
	if (chosen && state->primary != 0) {
		memcpy(&lease->address, chosen->address, 4);
		prefix = chosen->prefix;
		/* A point-to-point or host address leaves no room for a
		 * router: the guest is told of a /24 around it. */
		if (prefix > 30)
			prefix = 24;
	}
	for (index = 0; index < interfaces; ++index)
		if (ifs[index].index == state->primary && ifs[index].mtu >= 576)
			lease->mtu = min_t(unsigned int, ifs[index].mtu,
					   ETH_DATA_LEN);
	lease->netmask = hostnet_mask(prefix);
	network = lease->address & lease->netmask;
	memcpy(&gateway, state->gateway, 4);
	if (chosen && gateway != 0 && gateway != lease->address &&
	    (gateway & lease->netmask) == network)
		lease->router = gateway;
	else if (htonl(ntohl(network) + 1) != lease->address)
		lease->router = htonl(ntohl(network) + 1);
	else
		lease->router = htonl(ntohl(network) + 2);
	memcpy(&lease->name_server, state->name_server, 4);
	lease->metered = chosen &&
		(state->path & (DARWIN_UML_HNET_PATH_EXPENSIVE |
				DARWIN_UML_HNET_PATH_CONSTRAINED));
}

static void hostnet_carrier_on(struct work_struct *work)
{
	struct hostnet *hn = container_of(work, struct hostnet, carrier.work);

	netif_carrier_on(hn->device);
}

static void hostnet_refresh(struct work_struct *work)
{
	struct hostnet *hn = container_of(work, struct hostnet, refresh);
	struct darwin_uml_hnet_interface *interfaces;
	struct darwin_uml_hnet_address *addresses;
	struct darwin_uml_hnet_state state;
	struct hostnet_lease lease;
	bool changed;
	int result;

	interfaces = kcalloc(HOSTNET_INTERFACES, sizeof(*interfaces),
			     GFP_KERNEL);
	addresses = kcalloc(HOSTNET_ADDRESSES, sizeof(*addresses), GFP_KERNEL);
	if (!interfaces || !addresses)
		goto out;
	result = darwin_uml_hnet_read(&state, interfaces, HOSTNET_INTERFACES,
				      addresses, HOSTNET_ADDRESSES);
	if (result < 0) {
		netdev_warn(hn->device, "cannot read the host network (%d)\n",
			    result);
		goto out;
	}
	/* While the host has no network the station keeps its lease, so a
	 * path that drops and comes back as it was costs no reconnect. */
	if (hn->leased && !(state.path & DARWIN_UML_HNET_PATH_SATISFIED))
		goto out;
	hostnet_compute_lease(&state, interfaces,
			      min_t(u32, state.interfaces, HOSTNET_INTERFACES),
			      addresses,
			      min_t(u32, state.addresses, HOSTNET_ADDRESSES),
			      &lease);
	spin_lock_bh(&hn->lock);
	changed = hn->leased && memcmp(&hn->lease, &lease, sizeof(lease));
	hn->lease = lease;
	hn->leased = true;
	spin_unlock_bh(&hn->lock);
	if (changed) {
		netdev_info(hn->device, "the host's lease is now %pI4/%pI4\n",
			    &lease.address, &lease.netmask);
		netif_carrier_off(hn->device);
		mod_delayed_work(system_wq, &hn->carrier, HOSTNET_CARRIER_HOLD);
	}
out:
	kfree(addresses);
	kfree(interfaces);
}

static irqreturn_t hostnet_interrupt(int irq, void *data)
{
	struct hostnet *hn = data;
	struct darwin_uml_hnet_state state;

	(void)irq;
	/* The descriptor is level triggered: reading the state with no room
	 * for the lists quiets it, and the work reads the whole snapshot. */
	darwin_uml_hnet_read(&state, NULL, 0, NULL, 0);
	schedule_work(&hn->refresh);
	return IRQ_HANDLED;
}

/* The frame's own EtherType: a packet socket may leave skb->protocol 0. */
static __be16 hostnet_ethertype(const struct sk_buff *skb)
{
	return skb->len < ETH_HLEN ? 0 :
		((const struct ethhdr *)skb->data)->h_proto;
}

static void hostnet_deliver(struct net_device *device, struct sk_buff *skb)
{
	skb->protocol = eth_type_trans(skb, device);
	device->stats.rx_packets++;
	device->stats.rx_bytes += skb->len + ETH_HLEN;
	netif_rx(skb);
}

static u8 *hostnet_option(u8 *cursor, u8 code, const void *value, u8 length)
{
	*cursor++ = code;
	*cursor++ = length;
	memcpy(cursor, value, length);
	return cursor + length;
}

/* `grant` gives the lease; an INFORM gets the network's parameters only. */
static void hostnet_dhcp_reply(struct net_device *device,
			       const struct hostnet_bootp *request, u8 type,
			       bool grant, const struct hostnet_lease *lease)
{
	struct hostnet *hn = hostnet_of(device);
	struct hostnet_bootp *reply;
	unsigned int length;
	struct sk_buff *skb;
	struct udphdr *udp;
	struct iphdr *ip;
	struct ethhdr *eth;
	u8 *cursor;
	u8 *options;
	__be32 value;

	/* Fixed part, cookie and at most 80 bytes of options. */
	length = max_t(unsigned int, sizeof(*reply) + 80, DHCP_MINIMUM_REPLY);
	skb = netdev_alloc_skb_ip_align(device, ETH_HLEN + sizeof(*ip) +
					sizeof(*udp) + length);
	if (!skb)
		return;
	eth = skb_put_zero(skb, ETH_HLEN);
	ip = skb_put_zero(skb, sizeof(*ip));
	udp = skb_put_zero(skb, sizeof(*udp));
	reply = skb_put_zero(skb, length);

	reply->op = 2;
	reply->htype = request->htype;
	reply->hlen = request->hlen;
	reply->xid = request->xid;
	reply->flags = request->flags;
	reply->ciaddr = type == DHCP_NAK ? 0 : request->ciaddr;
	if (grant)
		reply->yiaddr = lease->address;
	memcpy(reply->chaddr, request->chaddr, sizeof(reply->chaddr));
	reply->magic = htonl(DHCP_MAGIC);
	options = cursor = (u8 *)(reply + 1);
	cursor = hostnet_option(cursor, DHCP_OPTION_MESSAGE_TYPE, &type, 1);
	cursor = hostnet_option(cursor, DHCP_OPTION_SERVER, &lease->router, 4);
	if (type != DHCP_NAK) {
		if (grant) {
			value = htonl(0xffffffff);
			cursor = hostnet_option(cursor, DHCP_OPTION_LEASE_TIME,
						&value, 4);
		}
		cursor = hostnet_option(cursor, DHCP_OPTION_SUBNET_MASK,
					&lease->netmask, 4);
		cursor = hostnet_option(cursor, DHCP_OPTION_ROUTER,
					&lease->router, 4);
		value = lease->address | ~lease->netmask;
		cursor = hostnet_option(cursor, DHCP_OPTION_BROADCAST, &value, 4);
		if (lease->name_server)
			cursor = hostnet_option(cursor, DHCP_OPTION_DNS,
						&lease->name_server, 4);
		{
			__be16 mtu = htons(lease->mtu);

			cursor = hostnet_option(cursor, DHCP_OPTION_MTU, &mtu, 2);
		}
		if (lease->metered)
			cursor = hostnet_option(cursor, DHCP_OPTION_VENDOR,
						hostnet_metered_hint,
						sizeof(hostnet_metered_hint) - 1);
	}
	*cursor++ = DHCP_OPTION_END;
	WARN_ON_ONCE(cursor - options > 80);

	udp->source = htons(DHCP_SERVER_PORT);
	udp->dest = htons(DHCP_CLIENT_PORT);
	udp->len = htons(sizeof(*udp) + length);
	udp->check = 0;

	ip->version = 4;
	ip->ihl = 5;
	ip->tot_len = htons(sizeof(*ip) + sizeof(*udp) + length);
	ip->ttl = 64;
	ip->protocol = IPPROTO_UDP;
	ip->saddr = lease->router;
	ip->daddr = htonl(INADDR_BROADCAST);
	ip->check = ip_fast_csum((u8 *)ip, ip->ihl);
	udp->check = csum_tcpudp_magic(ip->saddr, ip->daddr,
				       sizeof(*udp) + length, IPPROTO_UDP,
				       csum_partial(udp, sizeof(*udp) + length,
						    0));
	if (udp->check == 0)
		udp->check = CSUM_MANGLED_0;

	memcpy(eth->h_dest, request->chaddr, ETH_ALEN);
	memcpy(eth->h_source, hn->server_mac, ETH_ALEN);
	eth->h_proto = htons(ETH_P_IP);
	hostnet_deliver(device, skb);
}

/* Answers a station's DHCP request; false when the frame is not one. */
static bool hostnet_dhcp(struct net_device *device, struct sk_buff *skb)
{
	struct hostnet *hn = hostnet_of(device);
	const struct hostnet_bootp *request;
	struct hostnet_lease lease;
	const struct udphdr *udp;
	const struct iphdr *ip;
	__be32 requested = 0;
	__be32 server = 0;
	unsigned int offset;
	unsigned int end;
	u8 type = 0;
	u8 *data;

	if (hostnet_ethertype(skb) != htons(ETH_P_IP) ||
	    skb_linearize(skb) != 0 ||
	    skb->len < ETH_HLEN + sizeof(*ip) + sizeof(*udp) + sizeof(*request))
		return false;
	data = skb->data + ETH_HLEN;
	ip = (const struct iphdr *)data;
	if (ip->version != 4 || ip->ihl < 5 || ip->protocol != IPPROTO_UDP ||
	    ip_is_fragment(ip))
		return false;
	offset = ETH_HLEN + ip->ihl * 4;
	if (skb->len < offset + sizeof(*udp) + sizeof(*request))
		return false;
	udp = (const struct udphdr *)(skb->data + offset);
	if (udp->dest != htons(DHCP_SERVER_PORT))
		return false;
	offset += sizeof(*udp);
	request = (const struct hostnet_bootp *)(skb->data + offset);
	if (request->op != 1 || request->htype != ARPHRD_ETHER ||
	    request->hlen != ETH_ALEN || request->magic != htonl(DHCP_MAGIC))
		return true;
	end = min_t(unsigned int, skb->len,
		    offset + ntohs(udp->len) - sizeof(*udp));
	offset += sizeof(*request);
	while (offset < end) {
		const u8 code = skb->data[offset];
		u8 length;

		if (code == DHCP_OPTION_END)
			break;
		if (code == DHCP_OPTION_PAD) {
			++offset;
			continue;
		}
		if (offset + 2 > end)
			break;
		length = skb->data[offset + 1];
		if (offset + 2 + length > end)
			break;
		if (code == DHCP_OPTION_MESSAGE_TYPE && length == 1)
			type = skb->data[offset + 2];
		else if (code == DHCP_OPTION_REQUESTED_ADDRESS && length == 4)
			memcpy(&requested, &skb->data[offset + 2], 4);
		else if (code == DHCP_OPTION_SERVER && length == 4)
			memcpy(&server, &skb->data[offset + 2], 4);
		offset += 2 + length;
	}
	spin_lock_bh(&hn->lock);
	lease = hn->lease;
	if (!hn->leased)
		type = 0;
	spin_unlock_bh(&hn->lock);

	switch (type) {
	case DHCP_DISCOVER:
		hostnet_dhcp_reply(device, request, DHCP_OFFER, true, &lease);
		break;
	case DHCP_REQUEST:
		/* A request that chose another server is not ours to answer. */
		if (server && server != lease.router)
			break;
		if (!requested)
			requested = request->ciaddr;
		if (requested == lease.address)
			hostnet_dhcp_reply(device, request, DHCP_ACK, true,
					   &lease);
		else
			hostnet_dhcp_reply(device, request, DHCP_NAK, false,
					   &lease);
		break;
	case DHCP_INFORM:
		hostnet_dhcp_reply(device, request, DHCP_ACK, false, &lease);
		break;
	default:
		/* Releases and declines change nothing: the lease is the
		 * host's. */
		break;
	}
	return true;
}

/* Answers an ARP request for any address but the station's own. */
static bool hostnet_arp(struct net_device *device, struct sk_buff *skb)
{
	struct hostnet *hn = hostnet_of(device);
	struct sk_buff *reply;
	struct arphdr *arp;
	__be32 sender_ip;
	__be32 target_ip;
	__be32 own;
	u8 sender_mac[ETH_ALEN];
	u8 *payload;

	if (hostnet_ethertype(skb) != htons(ETH_P_ARP) ||
	    skb_linearize(skb) != 0 ||
	    skb->len < ETH_HLEN + sizeof(*arp) + 2 * (ETH_ALEN + 4))
		return false;
	arp = (struct arphdr *)(skb->data + ETH_HLEN);
	if (arp->ar_hrd != htons(ARPHRD_ETHER) ||
	    arp->ar_pro != htons(ETH_P_IP) || arp->ar_hln != ETH_ALEN ||
	    arp->ar_pln != 4 || arp->ar_op != htons(ARPOP_REQUEST))
		return true;
	payload = (u8 *)(arp + 1);
	memcpy(sender_mac, payload, ETH_ALEN);
	memcpy(&sender_ip, payload + ETH_ALEN, 4);
	memcpy(&target_ip, payload + 2 * ETH_ALEN + 4, 4);
	spin_lock_bh(&hn->lock);
	own = hn->leased ? hn->lease.address : 0;
	spin_unlock_bh(&hn->lock);
	/* A probe (no sender address) and an announcement (the sender's own
	 * address) look for a conflict, which there never is. */
	if (sender_ip == 0 || target_ip == sender_ip || target_ip == own)
		return true;

	reply = netdev_alloc_skb_ip_align(device, ETH_HLEN + sizeof(*arp) +
					  2 * (ETH_ALEN + 4));
	if (!reply)
		return true;
	{
		struct ethhdr *eth = skb_put_zero(reply, ETH_HLEN);
		struct arphdr *answer = skb_put_zero(reply, sizeof(*answer));
		u8 *cursor = skb_put_zero(reply, 2 * (ETH_ALEN + 4));

		memcpy(eth->h_dest, sender_mac, ETH_ALEN);
		memcpy(eth->h_source, hn->server_mac, ETH_ALEN);
		eth->h_proto = htons(ETH_P_ARP);
		*answer = *arp;
		answer->ar_op = htons(ARPOP_REPLY);
		memcpy(cursor, hn->server_mac, ETH_ALEN);
		memcpy(cursor + ETH_ALEN, &target_ip, 4);
		memcpy(cursor + ETH_ALEN + 4, sender_mac, ETH_ALEN);
		memcpy(cursor + 2 * ETH_ALEN + 4, &sender_ip, 4);
	}
	hostnet_deliver(device, reply);
	return true;
}

static netdev_tx_t hostnet_transmit(struct sk_buff *skb,
				    struct net_device *device)
{
	device->stats.tx_packets++;
	device->stats.tx_bytes += skb->len;
	if (!hostnet_dhcp(device, skb))
		hostnet_arp(device, skb);
	dev_kfree_skb(skb);
	return NETDEV_TX_OK;
}

static int hostnet_open(struct net_device *device)
{
	netif_start_queue(device);
	return 0;
}

static int hostnet_stop(struct net_device *device)
{
	netif_stop_queue(device);
	return 0;
}

static const struct net_device_ops hostnet_device_ops = {
	.ndo_open = hostnet_open,
	.ndo_stop = hostnet_stop,
	.ndo_start_xmit = hostnet_transmit,
	.ndo_set_mac_address = eth_mac_addr,
	.ndo_validate_addr = eth_validate_addr,
};

static int __init darwin_hostnet_init(void)
{
	struct net_device *device;
	struct hostnet *hn;
	int descriptor;
	int result;

	descriptor = darwin_uml_hnet_irq_fd();
	if (descriptor < 0)
		return 0;
	hn = kzalloc(sizeof(*hn), GFP_KERNEL);
	if (!hn)
		return -ENOMEM;
	device = alloc_netdev(sizeof(hn), "hostlink%d", NET_NAME_ENUM,
			      ether_setup);
	if (!device) {
		kfree(hn);
		return -ENOMEM;
	}
	*(struct hostnet **)netdev_priv(device) = hn;
	hn->device = device;
	spin_lock_init(&hn->lock);
	INIT_WORK(&hn->refresh, hostnet_refresh);
	INIT_DELAYED_WORK(&hn->carrier, hostnet_carrier_on);
	eth_random_addr(hn->server_mac);
	device->netdev_ops = &hostnet_device_ops;
	/* Its station holds the guest's addresses; it holds none. */
	device->flags |= IFF_NOARP;
	device->priv_flags |= IFF_LIVE_ADDR_CHANGE | IFF_NO_QUEUE;
	device->max_mtu = ETH_DATA_LEN;
	eth_hw_addr_random(device);

	/* The first lease is in place before a station can ask. */
	hostnet_refresh(&hn->refresh);
	result = register_netdev(device);
	if (result != 0) {
		free_netdev(device);
		kfree(hn);
		return result;
	}
#if IS_ENABLED(CONFIG_IPV6)
	rtnl_lock();
	{
		struct inet6_dev *idev = __in6_dev_get(device);

		if (idev)
			WRITE_ONCE(idev->cnf.disable_ipv6, 1);
	}
	rtnl_unlock();
#endif
	hn->irq = um_request_irq(UM_IRQ_ALLOC, descriptor, IRQ_READ,
				 hostnet_interrupt, 0, "darwin-hostnet", hn);
	if (hn->irq < 0)
		netdev_warn(device, "no host network interrupt (%d): the lease "
			    "stays as it was at boot\n", hn->irq);
	netif_carrier_on(device);
	netdev_info(device, "mirrors the host's network; lease %pI4/%pI4\n",
		    &hn->lease.address, &hn->lease.netmask);
	return 0;
}
late_initcall(darwin_hostnet_init);
