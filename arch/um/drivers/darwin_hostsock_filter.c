// SPDX-License-Identifier: GPL-2.0
/*
 * The guest's firewall over Darwin host sockets.
 *
 * A host socket's traffic never passes the guest's stack, so the guest's
 * firewall sees a packet that stands for it instead: the connection's first
 * packet, or a datagram's to or from a peer the socket has not met, passes
 * routing and the netfilter hooks a locally generated packet passes
 * (LOCAL_OUT and POST_ROUTING) or a received one (PRE_ROUTING and
 * LOCAL_IN), as the socket's own, so that owner, mark and address rules
 * match it as they would the real one; and every send and receive passes
 * the socket's cgroup skb programs (BPF_CGROUP_INET_EGRESS and _INGRESS),
 * with the bytes it carries, so that per-UID accounting and firewalls built
 * on them see the traffic.  A drop fails the operation with EPERM.
 *
 * What the stand-in does not give: matches on the stream's later packets,
 * their sizes or sequence (byte or packet counts beyond the first, length,
 * TCP flags past SYN), the source port of a socket the host has not bound
 * yet, and NAT, whose rewriting the host's socket does not follow.  A REJECT
 * fails the operation with EPERM, as a DROP does.
 *
 * A stand-in is untracked: conntrack, and with it NAT, leaves it alone, as
 * it would a packet the raw table's NOTRACK marked, so no connection of the
 * guest's table stands for a flow the guest never carries; a match on
 * conntrack state (ct state, -m conntrack, -m state) sees UNTRACKED.  A
 * stand-in the guest has no route for passes only the cgroup programs, as
 * hooks may route a packet again, and a received one without a device of
 * its address comes in on loopback.  A hook that orphans the stand-in from
 * its socket (TPROXY, NAT's early-demux check) finds a destructor that
 * holds nothing.
 */

#include <linux/bpf-cgroup.h>
#include <linux/icmp.h>
#include <linux/icmpv6.h>
#include <linux/inetdevice.h>
#include <linux/ip.h>
#include <linux/ipv6.h>
#include <linux/moduleparam.h>
#include <linux/netfilter.h>
#include <linux/skbuff.h>
#include <linux/tcp.h>
#include <linux/udp.h>
#include <net/addrconf.h>
#include <net/ip.h>
#include <net/ip6_route.h>
#include <net/ipv6.h>
#include <net/netfilter/nf_conntrack.h>
#include <net/route.h>
#include <net/sock.h>
#include <net/tcp.h>
#include <darwin_hostsock.h>
#include "darwin_hostsock_internal.h"

static bool hostsock_filter = true;
#undef MODULE_PARAM_PREFIX
#define MODULE_PARAM_PREFIX "darwin_hostsock_kern."
module_param_named(filter, hostsock_filter, bool, 0644);
MODULE_PARM_DESC(filter, "Run the guest's firewall over host sockets' traffic");

/* An address as IPv4 when it is one or maps one. */
static bool hostsock_inet4(const struct darwin_uml_hsock_address *a,
			   __be32 *address)
{
	static const u8 mapped[12] = { [10] = 0xff, [11] = 0xff };

	if (a->family == DARWIN_UML_HSOCK_INET) {
		memcpy(address, a->address, 4);
		return true;
	}
	if (a->family == DARWIN_UML_HSOCK_INET6 &&
	    !memcmp(a->address, mapped, sizeof(mapped))) {
		memcpy(address, a->address + 12, 4);
		return true;
	}
	if (a->family == 0) {
		*address = 0;
		return true;
	}
	return false;
}

/* The stand-in holds no reference on its socket; a hook that orphans it
 * has nothing to give back. */
static void hostsock_skb_destructor(struct sk_buff *skb)
{
}

/* Points the stand-in at `sk` again, after whatever a hook gave it. */
static void hostsock_skb_own(struct sk_buff *skb, struct sock *sk)
{
	skb_orphan(skb);
	skb->sk = sk;
	skb->destructor = hostsock_skb_destructor;
}

static int hostsock_nf_done(struct net *net, struct sock *sk,
			    struct sk_buff *skb)
{
	/* Only a queued packet's verdict comes here; it was let through. */
	kfree_skb(skb);
	return 0;
}

/* Runs one netfilter hook; 0 lets the packet on, which the caller still
 * owns unless it was queued (*gone). */
static int hostsock_nf(u8 pf, unsigned int hook, struct sock *sk,
		       struct sk_buff *skb, struct net_device *in,
		       struct net_device *out, bool *gone)
{
	int verdict = nf_hook(pf, hook, sock_net(sk), sk, skb, in, out,
			      hostsock_nf_done);

	if (verdict == 1)
		return 0;
	*gone = true;
	return verdict < 0 ? -EPERM : 0;
}

struct hostsock_packet {
	bool inet4;
	u8 protocol;
	u8 tcp_flags;
	union {
		__be32 v4;
		struct in6_addr v6;
	} source, destination;
	__be16 source_port;
	__be16 destination_port;
	unsigned int payload;
};

/* The stand-in packet, network header first, its payload zero bytes. */
static struct sk_buff *hostsock_build(const struct hostsock_packet *p,
				      struct sock *sk)
{
	unsigned int network = p->inet4 ? sizeof(struct iphdr) :
		sizeof(struct ipv6hdr);
	unsigned int transport = p->protocol == IPPROTO_TCP ?
		sizeof(struct tcphdr) : 8;
	unsigned int payload = min_t(unsigned int, p->payload,
				     min_t(unsigned int,
					   MAX_SKB_FRAGS * PAGE_SIZE,
					   65535 - network - transport));
	unsigned int frag = 0;
	struct sk_buff *skb;
	u8 *header;

	skb = alloc_skb(MAX_HEADER + network + transport, GFP_KERNEL);
	if (!skb)
		return NULL;
	skb_reserve(skb, MAX_HEADER);
	skb_reset_network_header(skb);
	header = skb_put_zero(skb, network + transport);
	skb_set_transport_header(skb, network);
	if (p->inet4) {
		struct iphdr *ip = (struct iphdr *)header;

		ip->version = 4;
		ip->ihl = 5;
		ip->tot_len = htons(network + transport + payload);
		ip->frag_off = htons(IP_DF);
		ip->ttl = 64;
		ip->protocol = p->protocol;
		ip->saddr = p->source.v4;
		ip->daddr = p->destination.v4;
		ip_send_check(ip);
		skb->protocol = htons(ETH_P_IP);
	} else {
		struct ipv6hdr *ip6 = (struct ipv6hdr *)header;

		ip6->version = 6;
		ip6->payload_len = htons(transport + payload);
		ip6->nexthdr = p->protocol;
		ip6->hop_limit = 64;
		ip6->saddr = p->source.v6;
		ip6->daddr = p->destination.v6;
		skb->protocol = htons(ETH_P_IPV6);
	}
	header += network;
	if (p->protocol == IPPROTO_TCP) {
		struct tcphdr *tcp = (struct tcphdr *)header;

		tcp->source = p->source_port;
		tcp->dest = p->destination_port;
		tcp->doff = sizeof(*tcp) / 4;
		tcp_flag_byte(tcp) = p->tcp_flags;
		tcp->window = htons(65535);
	} else if (p->protocol == IPPROTO_UDP) {
		struct udphdr *udp = (struct udphdr *)header;

		udp->source = p->source_port;
		udp->dest = p->destination_port;
		udp->len = htons(transport + payload);
	} else {
		/* An echo request or reply; the port is its identifier. */
		struct icmphdr *icmp = (struct icmphdr *)header;

		if (p->protocol == IPPROTO_ICMP)
			icmp->type = p->tcp_flags ? ICMP_ECHOREPLY : ICMP_ECHO;
		else
			icmp->type = p->tcp_flags ? ICMPV6_ECHO_REPLY :
				ICMPV6_ECHO_REQUEST;
		icmp->un.echo.id = p->source_port | p->destination_port;
	}
	while (payload) {
		unsigned int size = min_t(unsigned int, payload, PAGE_SIZE);

		get_page(ZERO_PAGE(0));
		skb_fill_page_desc(skb, frag++, ZERO_PAGE(0), 0, size);
		skb->len += size;
		skb->data_len += size;
		skb->truesize += size;
		payload -= size;
	}
	skb->ip_summed = CHECKSUM_UNNECESSARY;
	hostsock_skb_own(skb, sk);
#if IS_ENABLED(CONFIG_NF_CONNTRACK)
	nf_ct_set(skb, NULL, IP_CT_UNTRACKED);
#endif
	skb->mark = READ_ONCE(sk->sk_mark);
	skb->priority = READ_ONCE(sk->sk_priority);
	return skb;
}

/* Routes an outgoing stand-in, filling in its source; NULL when the guest
 * has no route, which is no reason to stop the host's socket. */
static struct dst_entry *hostsock_route(struct sock *sk,
					struct hostsock_packet *p)
{
	struct net *net = sock_net(sk);

	if (p->inet4) {
		struct flowi4 fl4;
		struct rtable *rt;

		flowi4_init_output(&fl4, READ_ONCE(sk->sk_bound_dev_if),
				   READ_ONCE(sk->sk_mark), 0, RT_SCOPE_UNIVERSE,
				   p->protocol, 0, p->destination.v4,
				   p->source.v4, p->destination_port,
				   p->source_port, sock_net_uid(net, sk));
		rt = ip_route_output_key(net, &fl4);
		if (IS_ERR(rt))
			return NULL;
		if (!p->source.v4)
			p->source.v4 = fl4.saddr;
		return &rt->dst;
	}
#if IS_ENABLED(CONFIG_IPV6)
	{
		struct flowi6 fl6 = {
			.flowi6_oif = READ_ONCE(sk->sk_bound_dev_if),
			.flowi6_mark = READ_ONCE(sk->sk_mark),
			.flowi6_proto = p->protocol,
			.flowi6_uid = sock_net_uid(net, sk),
			.daddr = p->destination.v6,
			.saddr = p->source.v6,
			.fl6_dport = p->destination_port,
			.fl6_sport = p->source_port,
		};
		struct dst_entry *dst = ip6_route_output(net, sk, &fl6);

		if (dst->error) {
			dst_release(dst);
			return NULL;
		}
		if (ipv6_addr_any(&p->source.v6))
			ipv6_dev_get_saddr(net, dst->dev, &p->destination.v6, 0,
					   &p->source.v6);
		return dst;
	}
#else
	return NULL;
#endif
}

/* The guest device that holds a local address; NULL for none. RCU. */
static struct net_device *hostsock_device(struct sock *sk,
					  const struct hostsock_packet *p)
{
	struct net *net = sock_net(sk);

	if (p->inet4)
		return ipv4_is_loopback(p->destination.v4) ?
			net->loopback_dev :
			__ip_dev_find(net, p->destination.v4, false);
#if IS_ENABLED(CONFIG_IPV6)
	if (ipv6_addr_loopback(&p->destination.v6))
		return net->loopback_dev;
	return ipv6_dev_find(net, &p->destination.v6, NULL);
#else
	return NULL;
#endif
}

int darwin_hostsock_filter(struct sock *sk, bool out, bool first, u8 protocol,
			   u8 tcp_flags,
			   const struct darwin_uml_hsock_address *local,
			   const struct darwin_uml_hsock_address *remote,
			   unsigned int payload)
{
	struct hostsock_packet p = {
		.protocol = protocol,
		.tcp_flags = tcp_flags,
		.payload = payload,
	};
	const struct darwin_uml_hsock_address *source = out ? local : remote;
	const struct darwin_uml_hsock_address *destination = out ? remote :
		local;
	struct dst_entry *dst = NULL;
	struct net_device *dev = NULL;
	struct sk_buff *skb;
	bool gone = false;
	u8 pf;
	int error = 0;

	if (!READ_ONCE(hostsock_filter))
		return 0;
	if (!first && !(out ? cgroup_bpf_enabled(CGROUP_INET_EGRESS) :
			cgroup_bpf_enabled(CGROUP_INET_INGRESS)))
		return 0;
	p.inet4 = hostsock_inet4(destination, &p.destination.v4) &&
		  hostsock_inet4(source, &p.source.v4);
	if (!p.inet4) {
		if (destination->family != DARWIN_UML_HSOCK_INET6)
			return 0;
		memcpy(&p.destination.v6, destination->address, 16);
		if (source->family == DARWIN_UML_HSOCK_INET6)
			memcpy(&p.source.v6, source->address, 16);
		else
			p.source.v6 = in6addr_any;
		if (protocol == IPPROTO_ICMP)
			p.protocol = IPPROTO_ICMPV6;
	} else if (protocol == IPPROTO_ICMPV6) {
		p.protocol = IPPROTO_ICMP;
	}
	p.source_port = source->port;
	p.destination_port = destination->port;
	pf = p.inet4 ? NFPROTO_IPV4 : NFPROTO_IPV6;

	if (out && first)
		dst = hostsock_route(sk, &p);
	skb = hostsock_build(&p, sk);
	if (!skb) {
		dst_release(dst);
		return 0;
	}
	rcu_read_lock();
	if (dst) {
		skb_dst_set(skb, dst);
		dev = dst->dev;
	} else if (!out) {
		dev = hostsock_device(sk, &p);
		if (!dev)
			dev = sock_net(sk)->loopback_dev;
	}
	skb->dev = dev;
	if (first && out && dst) {
		error = hostsock_nf(pf, NF_INET_LOCAL_OUT, sk, skb, NULL, dev,
				    &gone);
		if (!error && !gone) {
			if (skb_dst(skb))
				dev = skb_dst(skb)->dev;
			error = hostsock_nf(pf, NF_INET_POST_ROUTING, sk, skb,
					    NULL, dev, &gone);
		}
	} else if (first && !out) {
		error = hostsock_nf(pf, NF_INET_PRE_ROUTING, sk, skb, dev, NULL,
				    &gone);
		if (!error && !gone)
			error = hostsock_nf(pf, NF_INET_LOCAL_IN, sk, skb, dev,
					    NULL, &gone);
	}
	if (!error && !gone) {
		int verdict;

		hostsock_skb_own(skb, sk);
		verdict = out ? BPF_CGROUP_RUN_PROG_INET_EGRESS(sk, skb) :
			BPF_CGROUP_RUN_PROG_INET_INGRESS(sk, skb);
		if (out ? (verdict == NET_XMIT_DROP || verdict < 0) : verdict)
			error = -EPERM;
	}
	rcu_read_unlock();
	if (!gone) {
		skb_orphan(skb);
		kfree_skb(skb);
	}
	return error;
}
