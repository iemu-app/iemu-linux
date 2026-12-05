// SPDX-License-Identifier: GPL-2.0
/*
 * The fake DHCP server of a Darwin hostmirror or hostnet device.  Nothing
 * on the other side of such a device answers the guest's link-layer
 * protocols, so the device does: it answers DHCP with the IPv4 address of
 * the host interface it shows, a router on that subnet, the name server the
 * host's sockets answer and an infinite lease; it answers ARP for every
 * address but the guest's own, so every neighbour is reachable; and a
 * hostnet device, whose IPv6 is the guest's own, answers neighbour
 * solicitations the same way and router solicitations with the host's
 * IPv6 prefixes, which the guest does not treat as on link.
 *
 * Without an IPv4 address on the host interface the lease is 192.0.0.2/29,
 * the address block of RFC 7335, so a guest that waits for DHCP stays
 * connected while the host has only IPv6.
 */

#include <linux/icmpv6.h>
#include <linux/if_arp.h>
#include <linux/ip.h>
#include <linux/ipv6.h>
#include <linux/netdevice.h>
#include <linux/udp.h>
#include <net/addrconf.h>
#include <net/checksum.h>
#include <net/ip.h>
#include <net/ip6_checksum.h>
#include <net/ipv6.h>
#include <net/ndisc.h>
#include <linux/unaligned.h>
#include "darwin_hostnet_internal.h"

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
#define DHCP_OPTION_REQUESTED_ADDRESS 50
#define DHCP_OPTION_LEASE_TIME 51
#define DHCP_OPTION_MESSAGE_TYPE 53
#define DHCP_OPTION_SERVER 54
#define DHCP_OPTION_END 255

/* A router advertisement's lifetime as a default router, and a prefix's
 * lifetimes; the advertising device repeats itself well within them. */
#define HOSTNET_ROUTER_LIFETIME 9000
#define HOSTNET_PREFIX_LIFETIME 0xffffffffu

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

static __be32 hostnet_mask(unsigned int prefix)
{
	return prefix == 0 ? 0 : htonl(~0u << (32 - prefix));
}

void hostnet_fakedhcp_init(struct hostnet_fakedhcp *dhcp, bool ipv6)
{
	memset(dhcp, 0, sizeof(*dhcp));
	spin_lock_init(&dhcp->lock);
	dhcp->ipv6 = ipv6;
	eth_random_addr(dhcp->server_mac);
}

const struct darwin_uml_hnet_interface *
hostnet_interface(const struct hostnet_snapshot *snapshot, u32 index)
{
	unsigned int i;

	for (i = 0; i < snapshot->interfaces; i++)
		if (snapshot->interface[i].index == index)
			return &snapshot->interface[i];
	return NULL;
}

static bool hostnet_link_local(const struct darwin_uml_hnet_address *a)
{
	if (a->family == DARWIN_UML_HNET_INET)
		return a->address[0] == 169 && a->address[1] == 254;
	return a->address[0] == 0xfe && (a->address[1] & 0xc0) == 0x80;
}

bool hostnet_routable(const struct hostnet_snapshot *snapshot, u32 index)
{
	unsigned int i;

	for (i = 0; i < snapshot->addresses; i++)
		if (snapshot->address[i].interface == index &&
		    !hostnet_link_local(&snapshot->address[i]))
			return true;
	return false;
}

/* The IPv4 router of host interface `index`: the path's when it is the
 * primary, else that of a default route through it. */
static __be32 hostnet_router(const struct hostnet_snapshot *snapshot,
			     u32 index)
{
	__be32 gateway = 0;
	unsigned int i;

	if (index == snapshot->state.primary)
		memcpy(&gateway, snapshot->state.gateway, 4);
	for (i = 0; !gateway && i < snapshot->routes; i++) {
		const struct darwin_uml_hnet_route *r = &snapshot->route[i];

		if (r->interface == index && r->family == DARWIN_UML_HNET_INET &&
		    r->prefix == 0 && (r->flags & DARWIN_UML_HNET_ROUTE_GATEWAY))
			memcpy(&gateway, r->gateway, 4);
	}
	return gateway;
}

void hostnet_compute_lease(const struct hostnet_snapshot *snapshot, u32 index,
			   struct hostnet_lease *lease)
{
	const struct darwin_uml_hnet_address *chosen = NULL;
	const struct darwin_uml_hnet_interface *interface;
	unsigned int prefix = 29;
	__be32 network;
	__be32 gateway;
	unsigned int i;

	if (index == 0)
		index = snapshot->state.primary;
	memset(lease, 0, sizeof(*lease));
	lease->address = htonl(0xc0000002); /* 192.0.0.2 */
	lease->mtu = ETH_DATA_LEN;
	for (i = 0; index && i < snapshot->addresses; i++) {
		const struct darwin_uml_hnet_address *a = &snapshot->address[i];

		if (a->interface != index || hostnet_link_local(a))
			continue;
		if (a->family == DARWIN_UML_HNET_INET && a->prefix <= 32) {
			if (!chosen ||
			    ((chosen->flags & DARWIN_UML_HNET_ADDRESS_DEPRECATED) &&
			     !(a->flags & DARWIN_UML_HNET_ADDRESS_DEPRECATED)))
				chosen = a;
		} else if (a->family == DARWIN_UML_HNET_INET6 &&
			   a->prefix <= 64 &&
			   !(a->flags & DARWIN_UML_HNET_ADDRESS_DEPRECATED) &&
			   lease->prefixes < HOSTNET_PREFIXES) {
			struct in6_addr p = {};
			unsigned int k;
			bool known = false;

			memcpy(&p, a->address, 8);
			for (k = 0; k < lease->prefixes; k++)
				known |= ipv6_addr_equal(&lease->prefix[k], &p);
			if (!known)
				lease->prefix[lease->prefixes++] = p;
		}
	}
	lease->ipv6_router = lease->prefixes != 0;
	if (chosen) {
		memcpy(&lease->address, chosen->address, 4);
		prefix = chosen->prefix;
		/* A point-to-point or host address leaves no room for a
		 * router: the guest is told of a /24 around it. */
		if (prefix > 30)
			prefix = 24;
	}
	interface = index ? hostnet_interface(snapshot, index) : NULL;
	if (interface && interface->mtu >= 576)
		lease->mtu = min_t(unsigned int, interface->mtu, ETH_DATA_LEN);
	lease->netmask = hostnet_mask(prefix);
	network = lease->address & lease->netmask;
	gateway = chosen ? hostnet_router(snapshot, index) : 0;
	if (gateway && gateway != lease->address &&
	    (gateway & lease->netmask) == network)
		lease->router = gateway;
	else if (htonl(ntohl(network) + 1) != lease->address)
		lease->router = htonl(ntohl(network) + 1);
	else
		lease->router = htonl(ntohl(network) + 2);
	memcpy(&lease->name_server, snapshot->state.name_server, 4);
}

bool hostnet_fakedhcp_set(struct hostnet_fakedhcp *dhcp,
			  const struct hostnet_lease *lease)
{
	bool changed;

	spin_lock_bh(&dhcp->lock);
	changed = dhcp->leased &&
		  (dhcp->lease.address != lease->address ||
		   dhcp->lease.netmask != lease->netmask ||
		   dhcp->lease.router != lease->router ||
		   dhcp->lease.name_server != lease->name_server ||
		   dhcp->lease.mtu != lease->mtu);
	dhcp->lease = *lease;
	dhcp->leased = true;
	spin_unlock_bh(&dhcp->lock);
	return changed;
}

void hostnet_deliver(struct net_device *dev, struct sk_buff *skb)
{
	skb->protocol = eth_type_trans(skb, dev);
	DEV_STATS_INC(dev, rx_packets);
	DEV_STATS_ADD(dev, rx_bytes, skb->len + ETH_HLEN);
	netif_rx(skb);
}

/* The frame's own EtherType: a packet socket may leave skb->protocol 0. */
static __be16 hostnet_ethertype(const struct sk_buff *skb)
{
	return skb->len < ETH_HLEN ? 0 :
		((const struct ethhdr *)skb->data)->h_proto;
}

static u8 *hostnet_option(u8 *cursor, u8 code, const void *value, u8 length)
{
	*cursor++ = code;
	*cursor++ = length;
	memcpy(cursor, value, length);
	return cursor + length;
}

/* `grant` gives the lease; an INFORM gets the network's parameters only. */
static void hostnet_dhcp_reply(struct hostnet_fakedhcp *dhcp,
			       struct net_device *dev,
			       const struct hostnet_bootp *request, u8 type,
			       bool grant, const struct hostnet_lease *lease)
{
	struct hostnet_bootp *reply;
	unsigned int length;
	struct sk_buff *skb;
	struct udphdr *udp;
	struct iphdr *ip;
	struct ethhdr *eth;
	__be16 mtu = htons(lease->mtu);
	u8 *cursor;
	u8 *options;
	__be32 value;

	/* Fixed part, cookie and at most 64 bytes of options. */
	length = max_t(unsigned int, sizeof(*reply) + 64, DHCP_MINIMUM_REPLY);
	skb = netdev_alloc_skb_ip_align(dev, ETH_HLEN + sizeof(*ip) +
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
		cursor = hostnet_option(cursor, DHCP_OPTION_MTU, &mtu, 2);
	}
	*cursor++ = DHCP_OPTION_END;
	WARN_ON_ONCE(cursor - options > 64);

	udp->source = htons(DHCP_SERVER_PORT);
	udp->dest = htons(DHCP_CLIENT_PORT);
	udp->len = htons(sizeof(*udp) + length);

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
	memcpy(eth->h_source, dhcp->server_mac, ETH_ALEN);
	eth->h_proto = htons(ETH_P_IP);
	hostnet_deliver(dev, skb);
}

/* Answers a client's DHCP request; false when the frame is not one. */
static bool hostnet_dhcp(struct hostnet_fakedhcp *dhcp, struct net_device *dev,
			 struct sk_buff *skb)
{
	const struct hostnet_bootp *request;
	struct hostnet_lease lease;
	const struct udphdr *udp;
	const struct iphdr *ip;
	__be32 requested = 0;
	__be32 server = 0;
	unsigned int offset;
	unsigned int end;
	u8 type = 0;

	if (hostnet_ethertype(skb) != htons(ETH_P_IP) ||
	    skb->len < ETH_HLEN + sizeof(*ip) + sizeof(*udp) + sizeof(*request) ||
	    skb_linearize(skb) != 0)
		return false;
	ip = (const struct iphdr *)(skb->data + ETH_HLEN);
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
	spin_lock_bh(&dhcp->lock);
	lease = dhcp->lease;
	if (!dhcp->leased)
		type = 0;
	spin_unlock_bh(&dhcp->lock);

	switch (type) {
	case DHCP_DISCOVER:
		hostnet_dhcp_reply(dhcp, dev, request, DHCP_OFFER, true, &lease);
		break;
	case DHCP_REQUEST:
		/* A request that chose another server is not ours to answer. */
		if (server && server != lease.router)
			break;
		if (!requested)
			requested = request->ciaddr;
		if (requested == lease.address)
			hostnet_dhcp_reply(dhcp, dev, request, DHCP_ACK, true,
					   &lease);
		else
			hostnet_dhcp_reply(dhcp, dev, request, DHCP_NAK, false,
					   &lease);
		break;
	case DHCP_INFORM:
		hostnet_dhcp_reply(dhcp, dev, request, DHCP_ACK, false, &lease);
		break;
	default:
		/* Releases and declines change nothing: the lease is the
		 * host's. */
		break;
	}
	return true;
}

/* Answers an ARP request for any address but the guest's own. */
static bool hostnet_arp(struct hostnet_fakedhcp *dhcp, struct net_device *dev,
			struct sk_buff *skb)
{
	struct sk_buff *reply;
	struct arphdr *arp;
	__be32 sender_ip;
	__be32 target_ip;
	__be32 own;
	u8 sender_mac[ETH_ALEN];
	u8 *payload;

	if (hostnet_ethertype(skb) != htons(ETH_P_ARP) ||
	    skb->len < ETH_HLEN + sizeof(*arp) + 2 * (ETH_ALEN + 4) ||
	    skb_linearize(skb) != 0)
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
	spin_lock_bh(&dhcp->lock);
	own = dhcp->leased ? dhcp->lease.address : 0;
	spin_unlock_bh(&dhcp->lock);
	/* A probe (no sender address) and an announcement (the sender's own
	 * address) look for a conflict, which there never is. */
	if (sender_ip == 0 || target_ip == sender_ip || target_ip == own)
		return true;

	reply = netdev_alloc_skb_ip_align(dev, ETH_HLEN + sizeof(*arp) +
					  2 * (ETH_ALEN + 4));
	if (!reply)
		return true;
	{
		struct ethhdr *eth = skb_put_zero(reply, ETH_HLEN);
		struct arphdr *answer = skb_put_zero(reply, sizeof(*answer));
		u8 *cursor = skb_put_zero(reply, 2 * (ETH_ALEN + 4));

		memcpy(eth->h_dest, sender_mac, ETH_ALEN);
		memcpy(eth->h_source, dhcp->server_mac, ETH_ALEN);
		eth->h_proto = htons(ETH_P_ARP);
		*answer = *arp;
		answer->ar_op = htons(ARPOP_REPLY);
		memcpy(cursor, dhcp->server_mac, ETH_ALEN);
		memcpy(cursor + ETH_ALEN, &target_ip, 4);
		memcpy(cursor + ETH_ALEN + 4, sender_mac, ETH_ALEN);
		memcpy(cursor + 2 * ETH_ALEN + 4, &sender_ip, 4);
	}
	hostnet_deliver(dev, reply);
	return true;
}

/* The router's link-local address, from its hardware address. */
static void hostnet_router_address(const struct hostnet_fakedhcp *dhcp,
				   struct in6_addr *address)
{
	memset(address, 0, sizeof(*address));
	address->s6_addr[0] = 0xfe;
	address->s6_addr[1] = 0x80;
	address->s6_addr[8] = dhcp->server_mac[0] ^ 0x02;
	address->s6_addr[9] = dhcp->server_mac[1];
	address->s6_addr[10] = dhcp->server_mac[2];
	address->s6_addr[11] = 0xff;
	address->s6_addr[12] = 0xfe;
	address->s6_addr[13] = dhcp->server_mac[3];
	address->s6_addr[14] = dhcp->server_mac[4];
	address->s6_addr[15] = dhcp->server_mac[5];
}

/* Builds and delivers an ICMPv6 message of `length` bytes, which `fill`
 * writes after the IPv6 header. */
static void hostnet_icmp6_send(struct hostnet_fakedhcp *dhcp,
			       struct net_device *dev, const u8 *destination_mac,
			       const struct in6_addr *source,
			       const struct in6_addr *destination,
			       const void *message, unsigned int length)
{
	struct ipv6hdr *ip6;
	struct ethhdr *eth;
	struct sk_buff *skb;
	struct icmp6hdr *icmp;

	skb = netdev_alloc_skb_ip_align(dev, ETH_HLEN + sizeof(*ip6) + length);
	if (!skb)
		return;
	eth = skb_put_zero(skb, ETH_HLEN);
	ip6 = skb_put_zero(skb, sizeof(*ip6));
	icmp = skb_put_data(skb, message, length);
	ip6->version = 6;
	ip6->payload_len = htons(length);
	ip6->nexthdr = IPPROTO_ICMPV6;
	ip6->hop_limit = 255;
	ip6->saddr = *source;
	ip6->daddr = *destination;
	icmp->icmp6_cksum = 0;
	icmp->icmp6_cksum = csum_ipv6_magic(source, destination, length,
					    IPPROTO_ICMPV6,
					    csum_partial(icmp, length, 0));
	memcpy(eth->h_dest, destination_mac, ETH_ALEN);
	memcpy(eth->h_source, dhcp->server_mac, ETH_ALEN);
	eth->h_proto = htons(ETH_P_IPV6);
	hostnet_deliver(dev, skb);
}

struct hostnet_ra_prefix {
	u8 type;
	u8 length;
	u8 prefix_length;
	u8 flags;
	__be32 valid;
	__be32 preferred;
	__be32 reserved;
	struct in6_addr prefix;
} __packed;

static void hostnet_advertise(struct hostnet_fakedhcp *dhcp,
			      struct net_device *dev,
			      const struct in6_addr *retired,
			      unsigned int retired_count)
{
	static const u8 all_nodes_mac[ETH_ALEN] = {
		0x33, 0x33, 0x00, 0x00, 0x00, 0x01 };
	struct in6_addr source;
	struct in6_addr all_nodes;
	struct hostnet_lease lease;
	struct {
		struct icmp6hdr header;
		__be32 reachable;
		__be32 retransmit;
		u8 lla[8];
		u8 mtu[8];
		struct hostnet_ra_prefix prefix[2 * HOSTNET_PREFIXES];
	} __packed message = {};
	unsigned int count = 0;
	unsigned int i;

	spin_lock_bh(&dhcp->lock);
	lease = dhcp->lease;
	if (!dhcp->leased)
		lease.ipv6_router = false, lease.prefixes = 0;
	spin_unlock_bh(&dhcp->lock);

	message.header.icmp6_type = NDISC_ROUTER_ADVERTISEMENT;
	message.header.icmp6_hop_limit = 64;
	message.header.icmp6_rt_lifetime =
		htons(lease.ipv6_router ? HOSTNET_ROUTER_LIFETIME : 0);
	message.lla[0] = ND_OPT_SOURCE_LL_ADDR;
	message.lla[1] = 1;
	memcpy(&message.lla[2], dhcp->server_mac, ETH_ALEN);
	message.mtu[0] = ND_OPT_MTU;
	message.mtu[1] = 1;
	put_unaligned_be32(lease.mtu ? lease.mtu : ETH_DATA_LEN,
			   &message.mtu[4]);
	for (i = 0; i < lease.prefixes + retired_count &&
		    count < ARRAY_SIZE(message.prefix); i++) {
		struct hostnet_ra_prefix *p = &message.prefix[count++];
		bool live = i < lease.prefixes;

		p->type = ND_OPT_PREFIX_INFO;
		p->length = 4;
		p->prefix_length = 64;
		/* Autonomous, not on link: every packet goes to the router. */
		p->flags = 0x40;
		p->valid = live ? htonl(HOSTNET_PREFIX_LIFETIME) : 0;
		p->preferred = live ? htonl(HOSTNET_PREFIX_LIFETIME) : 0;
		p->prefix = live ? lease.prefix[i] :
			retired[i - lease.prefixes];
	}
	hostnet_router_address(dhcp, &source);
	ipv6_addr_set(&all_nodes, htonl(0xff020000), 0, 0, htonl(1));
	hostnet_icmp6_send(dhcp, dev, all_nodes_mac, &source, &all_nodes,
			   &message, offsetof(typeof(message), prefix) +
			   count * sizeof(message.prefix[0]));
}

void hostnet_fakedhcp_advertise(struct hostnet_fakedhcp *dhcp,
				struct net_device *dev)
{
	if (dhcp->ipv6)
		hostnet_advertise(dhcp, dev, NULL, 0);
}

/* Answers a neighbour solicitation for any address but one the guest is
 * checking for itself, and a router solicitation. */
static bool hostnet_ndisc(struct hostnet_fakedhcp *dhcp, struct net_device *dev,
			  struct sk_buff *skb)
{
	const struct ethhdr *eth;
	const struct ipv6hdr *ip6;
	const struct icmp6hdr *icmp;
	unsigned int length;

	if (hostnet_ethertype(skb) != htons(ETH_P_IPV6) ||
	    skb->len < ETH_HLEN + sizeof(*ip6) + sizeof(*icmp) ||
	    skb_linearize(skb) != 0)
		return false;
	eth = (const struct ethhdr *)skb->data;
	ip6 = (const struct ipv6hdr *)(skb->data + ETH_HLEN);
	if (ip6->nexthdr != IPPROTO_ICMPV6)
		return false;
	length = min_t(unsigned int, ntohs(ip6->payload_len),
		       skb->len - ETH_HLEN - sizeof(*ip6));
	icmp = (const struct icmp6hdr *)(ip6 + 1);
	switch (icmp->icmp6_type) {
	case NDISC_ROUTER_SOLICITATION:
		hostnet_advertise(dhcp, dev, NULL, 0);
		return true;
	case NDISC_NEIGHBOUR_SOLICITATION: {
		const struct in6_addr *target;
		struct {
			struct icmp6hdr header;
			struct in6_addr target;
			u8 lla[8];
		} __packed answer = {};

		if (length < sizeof(*icmp) + sizeof(*target))
			return true;
		target = (const struct in6_addr *)(icmp + 1);
		if (ipv6_addr_any(&ip6->saddr) ||
		    ipv6_addr_is_multicast(target))
			return true;
		answer.header.icmp6_type = NDISC_NEIGHBOUR_ADVERTISEMENT;
		answer.header.icmp6_router = 1;
		answer.header.icmp6_solicited = 1;
		answer.header.icmp6_override = 1;
		answer.target = *target;
		answer.lla[0] = ND_OPT_TARGET_LL_ADDR;
		answer.lla[1] = 1;
		memcpy(&answer.lla[2], dhcp->server_mac, ETH_ALEN);
		hostnet_icmp6_send(dhcp, dev, eth->h_source, target,
				   &ip6->saddr, &answer, sizeof(answer));
		return true;
	}
	case NDISC_ROUTER_ADVERTISEMENT:
	case NDISC_NEIGHBOUR_ADVERTISEMENT:
	case NDISC_REDIRECT:
		return true;
	default:
		return false;
	}
}

bool hostnet_fakedhcp_answer(struct hostnet_fakedhcp *dhcp,
			     struct net_device *dev, struct sk_buff *skb)
{
	if (hostnet_dhcp(dhcp, dev, skb) || hostnet_arp(dhcp, dev, skb))
		return true;
	return dhcp->ipv6 && hostnet_ndisc(dhcp, dev, skb);
}

void hostnet_fakedhcp_readvertise(struct hostnet_fakedhcp *dhcp,
				  struct net_device *dev,
				  const struct hostnet_lease *old)
{
	struct in6_addr retired[HOSTNET_PREFIXES];
	unsigned int count = 0;
	unsigned int i, k;

	if (!dhcp->ipv6)
		return;
	spin_lock_bh(&dhcp->lock);
	for (i = 0; i < old->prefixes; i++) {
		bool kept = false;

		for (k = 0; k < dhcp->lease.prefixes; k++)
			kept |= ipv6_addr_equal(&old->prefix[i],
						&dhcp->lease.prefix[k]);
		if (!kept)
			retired[count++] = old->prefix[i];
	}
	spin_unlock_bh(&dhcp->lock);
	hostnet_advertise(dhcp, dev, retired, count);
}
