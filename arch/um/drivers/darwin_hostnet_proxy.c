// SPDX-License-Identifier: GPL-2.0
/*
 * Darwin host network, tproxy mode: hostnet0 and the proxy behind it.
 *
 * The guest's own stack routes, filters and sends through hostnet0, an
 * Ethernet device whose other end is a point-to-point device ("hostnet") in
 * a network namespace of the kernel's own, the outside, which nothing in
 * the guest can enter.  Every packet hostnet0 transmits (after the guest's
 * OUTPUT and POSTROUTING, or its FORWARD for a container's or a tunnel's)
 * is received there, where a PREROUTING hook hands each flow to a proxy
 * that carries it on a host socket (darwin_hostsock_kern.c) to the
 * packet's own destination:
 *
 *  - a TCP connection is held at its SYN until the host's connect
 *    completes; then the SYN is let on to a transparent listener of the
 *    outside, whose TCP terminates the connection (nf_tproxy), and the
 *    proxy relays its bytes.  A refused connect resets the guest's, an
 *    unreachable destination answers it with ICMP;
 *  - a UDP flow, keyed by its addresses and ports, is a connected host
 *    datagram socket, closed after a while without traffic;
 *  - a ping is a host ICMP or ICMPv6 echo socket.
 *
 * What comes back reaches hostnet0's receive path, so the guest's
 * PREROUTING and INPUT see it.  The outside answers every destination:
 * packets from hostnet look up table 100, which holds a local default
 * route, and the outside's own route to everything is hostnet.
 *
 * When a TCP socket of the guest listens on hostnet0's address or on any,
 * the proxy listens on the same port on the host (where the run's reach
 * rule keeps a wildcard listener on the host's loopback unless it allows
 * the network) and turns each connection it accepts into one from the
 * peer's address that enters the guest through hostnet0; a peer on the
 * host's loopback appears as the router.  darwin_net.proxy_listeners=0
 * turns these listeners off, so that nothing outside reaches a service of
 * the guest unless the host forwards a port to it.  A forwarded connection
 * or datagram enters the same way: the guest socket driver asks for an
 * inbound socket (darwin_hostnet_inbound_socket()), the outside's
 * transparent socket bound to the host's peer and connected to the guest,
 * whose packets pass the guest's PREROUTING and INPUT as the network's do.
 *
 * hostnet0 answers DHCP with the IPv4 address of the host's primary
 * interface, as a hostmirror device does, and router solicitations with
 * the primary's IPv6 prefixes (darwin_hostnet_dhcp.c).  Other IP
 * protocols, multicast and broadcast do not leave the guest; only ping
 * travels as ICMP.
 */

#include <linux/hashtable.h>
#include <linux/icmp.h>
#include <linux/icmpv6.h>
#include <linux/if_arp.h>
#include <linux/inetdevice.h>
#include <linux/ip.h>
#include <linux/ipv6.h>
#include <linux/jhash.h>
#include <linux/moduleparam.h>
#include <linux/net.h>
#include <linux/netfilter.h>
#include <linux/netfilter_ipv4.h>
#include <linux/netfilter_ipv6.h>
#include <linux/rtnetlink.h>
#include <linux/fib_rules.h>
#include <linux/tcp.h>
#include <linux/udp.h>
#include <linux/workqueue.h>
#include <net/addrconf.h>
#include <net/darwin_hostnet.h>
#include <net/darwin_hostsock.h>
#include <net/inet_timewait_sock.h>
#include <net/ip.h>
#include <net/ip6_checksum.h>
#include <net/ipv6.h>
#include <net/net_namespace.h>
#include <net/netfilter/ipv4/nf_defrag_ipv4.h>
#include <net/netfilter/ipv6/nf_defrag_ipv6.h>
#include <net/netfilter/nf_tproxy.h>
#include <net/rtnetlink.h>
#include <net/sock.h>
#include <net/tcp.h>
#include <darwin_hostsock.h>
#include "darwin_hostnet_internal.h"

/* The outside's table that answers every destination. */
#define HOSTNET_TABLE 100
#define HOSTNET_RULE_PRIORITY 100
#define HOSTNET_PEER_NAME "hostnet"

/* The bytes a TCP relay holds in each direction. */
#define HOSTNET_TCP_BUFFER (32 * 1024)
/* A datagram's largest payload. */
#define HOSTNET_DATAGRAM (64 * 1024)
#define HOSTNET_FLOWS 8192
#define HOSTNET_UDP_IDLE (60 * HZ)
#define HOSTNET_DNS_IDLE (10 * HZ)
#define HOSTNET_PING_IDLE (30 * HZ)
/* How long a connection the host accepted waits for the guest's handshake. */
#define HOSTNET_HANDSHAKE (60 * HZ)
#define HOSTNET_COLLECT_INTERVAL (5 * HZ)
#define HOSTNET_ADVERTISE_INTERVAL (1800 * HZ)
#define HOSTNET_CARRIER_HOLD (2 * HZ)
/* Rounds of a relay before it lets another flow run. */
#define HOSTNET_RELAY_ROUNDS 16

enum hostnet_flow_state {
	/* An outgoing TCP connection whose host connect is in flight. */
	HOSTNET_CONNECTING,
	/* Its host socket is connected; the guest's handshake goes on. */
	HOSTNET_ACCEPTING,
	/* An incoming TCP connection the outside opens to the guest. */
	HOSTNET_OPENING,
	HOSTNET_RELAYING,
	HOSTNET_CLOSED,
};

struct hostnet_key {
	struct in6_addr guest;
	struct in6_addr remote;
	__be16 guest_port;
	__be16 remote_port;
	u8 protocol;
	u8 v6;
	u16 pad;
};

struct hostnet_flow {
	struct hlist_node node;
	struct darwin_hostsock_client client;
	struct kref ref;
	struct work_struct work;
	struct work_struct free_work;
	struct rcu_head rcu;
	struct hostnet_key key;
	enum hostnet_flow_state state;
	bool hashed;
	/* An outgoing connection the guest opened (as opposed to one the
	 * proxy opens to the guest's listener). */
	bool outgoing;
	/* The host socket, or -1. */
	int id;
	/* The outside's TCP socket of the connection. */
	struct socket *sock;
	/* The SYN held while the host connects. */
	struct sk_buff *syn;
	unsigned long last;
	/* TCP relay buffers: toward the host (up) and the guest (down). */
	u8 *up;
	u8 *down;
	unsigned int up_offset, up_length;
	unsigned int down_offset, down_length;
	bool guest_eof, host_eof, host_shut, guest_shut;
};

/* A host listener standing for guest listeners on one port. */
struct hostnet_listener {
	struct list_head node;
	struct darwin_hostsock_client client;
	struct work_struct work;
	int id;
	int family;
	u16 port;
	bool v6only;
	unsigned int users;
};

/* A guest socket that listens through a host listener. */
struct hostnet_guest_listener {
	struct list_head node;
	const struct sock *sk;
	int family;
	u16 port;
	bool v6only;
	bool listening;
};

struct hostnet_guest {
	struct net_device *dev;
	struct hostnet_fakedhcp dhcp;
	bool fakedhcp;
	bool holding;
	struct delayed_work carrier;
	struct delayed_work advertise;
};

struct hostnet_world {
	struct net *net;
	struct net_device *peer;
	struct net_device __rcu *guest;
	struct socket *listener[2];
	struct workqueue_struct *wq;
	spinlock_t lock;
	DECLARE_HASHTABLE(flows, 10);
	unsigned int count;
	struct delayed_work collect;
	struct work_struct accept_work;
	/* Guest listeners and their host listeners. */
	struct mutex listen_lock;
	struct list_head listeners;
	struct list_head guest_listeners;
	spinlock_t requests_lock;
	struct list_head requests;
	struct work_struct listen_work;
	/* The datagram buffer the receive work fills. */
	struct mutex datagram_lock;
	u8 *datagram;
};

static struct hostnet_world *world;
static struct rtnl_link_ops hostnet_link_ops;

/* Whether the proxy listens on the host for the guest's TCP listeners. */
static bool hostnet_proxy_listeners = true;

#undef MODULE_PARAM_PREFIX
#define MODULE_PARAM_PREFIX "darwin_net."
module_param_named(proxy_listeners, hostnet_proxy_listeners, bool, 0444);
MODULE_PARM_DESC(proxy_listeners,
		 "In tproxy mode, listen on the host for the guest's TCP listeners");

static void hostnet_flow_work(struct work_struct *work);
static void hostnet_flow_free(struct work_struct *work);

/* --- Packets toward the guest ------------------------------------------ */

/* Hands a packet, network header first, to hostnet0's receive path as a
 * frame from the router. */
static void hostnet_to_guest(struct sk_buff *skb)
{
	struct hostnet_guest *g;
	struct net_device *dev;
	struct ethhdr *eth;

	rcu_read_lock();
	dev = rcu_dereference(world->guest);
	if (!dev || !netif_running(dev) || skb_cow_head(skb, ETH_HLEN)) {
		rcu_read_unlock();
		kfree_skb(skb);
		return;
	}
	g = netdev_priv(dev);
	skb_orphan(skb);
	eth = skb_push(skb, ETH_HLEN);
	memcpy(eth->h_dest, dev->dev_addr, ETH_ALEN);
	memcpy(eth->h_source, g->dhcp.server_mac, ETH_ALEN);
	eth->h_proto = skb->protocol;
	skb_scrub_packet(skb, true);
	skb->dev = dev;
	hostnet_deliver(dev, skb);
	rcu_read_unlock();
}

/* A packet of `length` bytes after its IP header, with room before it. */
static struct sk_buff *hostnet_packet(bool v6, unsigned int length)
{
	unsigned int network = v6 ? sizeof(struct ipv6hdr) :
		sizeof(struct iphdr);
	struct sk_buff *skb = alloc_skb(LL_MAX_HEADER + network + length,
					GFP_ATOMIC);

	if (!skb)
		return NULL;
	skb_reserve(skb, LL_MAX_HEADER);
	skb_reset_network_header(skb);
	skb_put_zero(skb, network);
	skb_set_transport_header(skb, network);
	skb->protocol = htons(v6 ? ETH_P_IPV6 : ETH_P_IP);
	skb->ip_summed = CHECKSUM_UNNECESSARY;
	return skb;
}

/* Completes the IP header and the transport checksum at `check` (an offset
 * into the transport header, or -1 for none) and sends the packet in. */
static void hostnet_finish(struct sk_buff *skb, const struct hostnet_key *k,
			   bool from_remote, u8 protocol, int check)
{
	unsigned int length = skb->len - skb_transport_offset(skb);
	const struct in6_addr *source = from_remote ? &k->remote : &k->guest;
	const struct in6_addr *destination = from_remote ? &k->guest :
		&k->remote;
	__sum16 *field = check >= 0 ?
		(__sum16 *)(skb_transport_header(skb) + check) : NULL;
	__wsum sum;

	if (field)
		*field = 0;
	sum = csum_partial(skb_transport_header(skb), length, 0);
	if (k->v6) {
		struct ipv6hdr *ip6 = ipv6_hdr(skb);

		ip6->version = 6;
		ip6->payload_len = htons(length);
		ip6->nexthdr = protocol;
		ip6->hop_limit = 64;
		ip6->saddr = *source;
		ip6->daddr = *destination;
		if (field)
			*field = csum_ipv6_magic(source, destination, length,
						 protocol, sum);
	} else {
		struct iphdr *ip = ip_hdr(skb);

		ip->version = 4;
		ip->ihl = 5;
		ip->tot_len = htons(skb->len);
		ip->ttl = 64;
		ip->protocol = protocol;
		ip->saddr = source->s6_addr32[3];
		ip->daddr = destination->s6_addr32[3];
		ip_send_check(ip);
		if (field && protocol == IPPROTO_ICMP)
			*field = csum_fold(sum);
		else if (field)
			*field = csum_tcpudp_magic(ip->saddr, ip->daddr, length,
						   protocol, sum);
	}
	if (field && protocol == IPPROTO_UDP && !*field)
		*field = CSUM_MANGLED_0;
	hostnet_to_guest(skb);
}

static bool hostnet_key_of(struct sk_buff *skb, bool v6, u8 *protocol,
			   unsigned int *offset, struct hostnet_key *k)
{
	memset(k, 0, sizeof(*k));
	k->v6 = v6;
	if (v6) {
		const struct ipv6hdr *ip6 = ipv6_hdr(skb);
		int thoff = 0;
		int found = ipv6_find_hdr(skb, &thoff, -1, NULL, NULL);

		if (found < 0)
			return false;
		*protocol = found;
		*offset = thoff;
		k->guest = ip6->saddr;
		k->remote = ip6->daddr;
	} else {
		const struct iphdr *ip = ip_hdr(skb);

		*protocol = ip->protocol;
		*offset = ip_hdrlen(skb);
		k->guest.s6_addr32[3] = ip->saddr;
		k->remote.s6_addr32[3] = ip->daddr;
	}
	k->protocol = *protocol == IPPROTO_ICMPV6 ? IPPROTO_ICMP : *protocol;
	return true;
}

/* Resets the guest's side of a TCP segment that has no connection. */
static void hostnet_reset(struct sk_buff *in, const struct hostnet_key *k,
			  unsigned int offset)
{
	struct tcphdr _th, *th = skb_header_pointer(in, offset, sizeof(_th),
						    &_th);
	struct tcphdr *reset;
	struct sk_buff *skb;
	unsigned int ip_length;

	if (!th || th->rst)
		return;
	skb = hostnet_packet(k->v6, sizeof(*reset));
	if (!skb)
		return;
	reset = skb_put_zero(skb, sizeof(*reset));
	reset->source = th->dest;
	reset->dest = th->source;
	reset->doff = sizeof(*reset) / 4;
	reset->rst = 1;
	if (th->ack) {
		reset->seq = th->ack_seq;
	} else {
		ip_length = k->v6 ? ntohs(ipv6_hdr(in)->payload_len) +
			sizeof(struct ipv6hdr) : ntohs(ip_hdr(in)->tot_len);
		reset->ack = 1;
		reset->ack_seq = htonl(ntohl(th->seq) + th->syn + th->fin +
				       ip_length - offset - th->doff * 4);
	}
	hostnet_finish(skb, k, true, IPPROTO_TCP,
		       offsetof(struct tcphdr, check));
}

/* Tells the guest that the remote end is unreachable, quoting `in`. */
static void hostnet_unreachable(struct sk_buff *in, const struct hostnet_key *k,
				int error)
{
	unsigned int quote = min_t(unsigned int, in->len,
				   k->v6 ? 1232 : 548);
	struct icmphdr *icmp;
	struct sk_buff *skb;

	skb = hostnet_packet(k->v6, sizeof(*icmp) + quote);
	if (!skb)
		return;
	icmp = skb_put_zero(skb, sizeof(*icmp));
	if (skb_copy_bits(in, 0, skb_put(skb, quote), quote)) {
		kfree_skb(skb);
		return;
	}
	if (k->v6) {
		icmp->type = ICMPV6_DEST_UNREACH;
		icmp->code = error == -ENETUNREACH ? ICMPV6_NOROUTE :
			ICMPV6_ADDR_UNREACH;
	} else {
		icmp->type = ICMP_DEST_UNREACH;
		icmp->code = error == -ENETUNREACH ? ICMP_NET_UNREACH :
			ICMP_HOST_UNREACH;
	}
	hostnet_finish(skb, k, true, k->v6 ? IPPROTO_ICMPV6 : IPPROTO_ICMP,
		       offsetof(struct icmphdr, checksum));
}

/* --- Flows ------------------------------------------------------------- */

static u32 hostnet_hash(const struct hostnet_key *k)
{
	return jhash2((const u32 *)k, sizeof(*k) / sizeof(u32), 0);
}

static void hostnet_flow_release(struct kref *ref)
{
	struct hostnet_flow *f = container_of(ref, struct hostnet_flow, ref);

	queue_work(system_wq, &f->free_work);
}

static void hostnet_flow_put(struct hostnet_flow *f)
{
	kref_put(&f->ref, hostnet_flow_release);
}

static void hostnet_flow_kick(struct hostnet_flow *f)
{
	if (!kref_get_unless_zero(&f->ref))
		return;
	if (!queue_work(world->wq, &f->work))
		hostnet_flow_put(f);
}

static void hostnet_flow_event(struct darwin_hostsock_client *client,
			       unsigned int ready)
{
	hostnet_flow_kick(container_of(client, struct hostnet_flow, client));
}

/* A new flow, its reference the caller's; NULL when there is no room. */
static struct hostnet_flow *hostnet_flow_new(const struct hostnet_key *k)
{
	struct hostnet_flow *f;

	if (READ_ONCE(world->count) >= HOSTNET_FLOWS)
		return NULL;
	f = kzalloc(sizeof(*f), GFP_ATOMIC);
	if (!f)
		return NULL;
	f->key = *k;
	f->id = -1;
	f->last = jiffies;
	f->client.event = hostnet_flow_event;
	kref_init(&f->ref);
	INIT_WORK(&f->work, hostnet_flow_work);
	INIT_WORK(&f->free_work, hostnet_flow_free);
	return f;
}

/* Adds the flow to the table, which then holds a reference of its own;
 * false when another holds the key. */
static bool hostnet_flow_insert(struct hostnet_flow *f)
{
	struct hostnet_flow *other;
	u32 hash = hostnet_hash(&f->key);

	spin_lock_bh(&world->lock);
	hash_for_each_possible(world->flows, other, node, hash)
		if (!memcmp(&other->key, &f->key, sizeof(f->key))) {
			spin_unlock_bh(&world->lock);
			return false;
		}
	kref_get(&f->ref);
	hash_add(world->flows, &f->node, hash);
	f->hashed = true;
	world->count++;
	spin_unlock_bh(&world->lock);
	return true;
}

static struct hostnet_flow *hostnet_flow_find(const struct hostnet_key *k)
{
	struct hostnet_flow *f;

	spin_lock_bh(&world->lock);
	hash_for_each_possible(world->flows, f, node, hostnet_hash(k))
		if (!memcmp(&f->key, k, sizeof(*k)) &&
		    kref_get_unless_zero(&f->ref)) {
			spin_unlock_bh(&world->lock);
			return f;
		}
	spin_unlock_bh(&world->lock);
	return NULL;
}

/* Takes the flow out of the table and stops its host socket's events. */
static void hostnet_flow_unhash(struct hostnet_flow *f)
{
	bool hashed;

	spin_lock_bh(&world->lock);
	hashed = f->hashed;
	if (hashed) {
		hash_del(&f->node);
		f->hashed = false;
		world->count--;
	}
	spin_unlock_bh(&world->lock);
	if (f->id >= 0)
		darwin_hostsock_unregister(f->id);
	if (hashed)
		hostnet_flow_put(f);
}

static void hostnet_restore_callbacks(struct sock *sk);

static void hostnet_flow_free(struct work_struct *work)
{
	struct hostnet_flow *f = container_of(work, struct hostnet_flow,
					      free_work);

	if (f->id >= 0) {
		darwin_hostsock_unregister(f->id);
		darwin_uml_hsock_close(f->id);
	}
	if (f->sock) {
		hostnet_restore_callbacks(f->sock->sk);
		sock_release(f->sock);
	}
	kfree_skb(f->syn);
	kvfree(f->up);
	kvfree(f->down);
	kfree_rcu(f, rcu);
}

/* Ends the flow: `reset` aborts both connections instead of closing. */
static void hostnet_flow_close(struct hostnet_flow *f, bool reset)
{
	if (f->state == HOSTNET_CLOSED)
		return;
	f->state = HOSTNET_CLOSED;
	if (reset) {
		struct darwin_uml_hsock_linger linger = { .enabled = 1 };

		if (f->id >= 0)
			darwin_uml_hsock_set_option(f->id,
						    DARWIN_UML_HSOCK_OPT_LINGER,
						    &linger, sizeof(linger));
		if (f->sock)
			sock_no_linger(f->sock->sk);
	}
	hostnet_flow_unhash(f);
}

/* --- The outside's TCP sockets ----------------------------------------- */

static void hostnet_sock_kick(struct sock *sk)
{
	struct hostnet_flow *f;

	read_lock_bh(&sk->sk_callback_lock);
	f = sk->sk_user_data;
	if (f)
		hostnet_flow_kick(f);
	read_unlock_bh(&sk->sk_callback_lock);
}

static void hostnet_sock_state_change(struct sock *sk)
{
	hostnet_sock_kick(sk);
}

static void hostnet_sock_data_ready(struct sock *sk)
{
	hostnet_sock_kick(sk);
}

static void hostnet_sock_write_space(struct sock *sk)
{
	if (sk_stream_is_writeable(sk))
		clear_bit(SOCK_NOSPACE, &sk->sk_socket->flags);
	hostnet_sock_kick(sk);
}

static void hostnet_attach(struct hostnet_flow *f, struct socket *sock)
{
	struct sock *sk = sock->sk;

	f->sock = sock;
	write_lock_bh(&sk->sk_callback_lock);
	sk->sk_user_data = f;
	sk->sk_state_change = hostnet_sock_state_change;
	sk->sk_data_ready = hostnet_sock_data_ready;
	sk->sk_write_space = hostnet_sock_write_space;
	write_unlock_bh(&sk->sk_callback_lock);
}

/* The callbacks stay, finding no flow, until the socket is released. */
static void hostnet_restore_callbacks(struct sock *sk)
{
	write_lock_bh(&sk->sk_callback_lock);
	sk->sk_user_data = NULL;
	write_unlock_bh(&sk->sk_callback_lock);
}

static int hostnet_start_relay(struct hostnet_flow *f)
{
	f->up = kvmalloc(HOSTNET_TCP_BUFFER, GFP_KERNEL);
	f->down = kvmalloc(HOSTNET_TCP_BUFFER, GFP_KERNEL);
	if (!f->up || !f->down)
		return -ENOMEM;
	tcp_sock_set_nodelay(f->sock->sk);
	f->state = HOSTNET_RELAYING;
	return 0;
}

/* Moves bytes both ways until neither side can take or give more. */
static void hostnet_relay(struct hostnet_flow *f)
{
	unsigned int rounds = HOSTNET_RELAY_ROUNDS;
	bool progress;

	do {
		struct msghdr msg = { .msg_flags = MSG_DONTWAIT };
		struct kvec vec;
		long result;

		progress = false;
		/* The guest's bytes to the host. */
		if (!f->up_length && !f->guest_eof) {
			vec.iov_base = f->up;
			vec.iov_len = HOSTNET_TCP_BUFFER;
			result = kernel_recvmsg(f->sock, &msg, &vec, 1,
						vec.iov_len, MSG_DONTWAIT);
			if (result > 0) {
				f->up_offset = 0;
				f->up_length = result;
				progress = true;
			} else if (result == 0) {
				f->guest_eof = true;
				progress = true;
			} else if (result != -EAGAIN) {
				hostnet_flow_close(f, true);
				return;
			}
		}
		if (f->up_length) {
			result = darwin_uml_hsock_send(f->id,
						       f->up + f->up_offset,
						       f->up_length, 0, NULL);
			if (result > 0) {
				f->up_offset += result;
				f->up_length -= result;
				progress = true;
			} else if (result == -EAGAIN) {
				darwin_uml_hsock_arm(f->id,
						     DARWIN_UML_HSOCK_WRITABLE);
			} else {
				hostnet_flow_close(f, true);
				return;
			}
		}
		if (!f->up_length && f->guest_eof && !f->host_shut) {
			darwin_uml_hsock_shutdown(f->id, 1);
			f->host_shut = true;
		}
		/* The host's bytes to the guest. */
		if (!f->down_length && !f->host_eof) {
			unsigned int flags = 0;
			unsigned long whole = 0;

			result = darwin_uml_hsock_receive(f->id, f->down,
							  HOSTNET_TCP_BUFFER, 0,
							  NULL, &flags, &whole);
			if (result > 0) {
				f->down_offset = 0;
				f->down_length = result;
				progress = true;
			} else if (result == 0) {
				f->host_eof = true;
				progress = true;
			} else if (result == -EAGAIN) {
				darwin_uml_hsock_arm(f->id,
						     DARWIN_UML_HSOCK_READABLE |
						     DARWIN_UML_HSOCK_READ_HANGUP);
			} else {
				hostnet_flow_close(f, true);
				return;
			}
		}
		if (f->down_length) {
			struct msghdr out = { .msg_flags = MSG_DONTWAIT |
						MSG_NOSIGNAL };

			vec.iov_base = f->down + f->down_offset;
			vec.iov_len = f->down_length;
			result = kernel_sendmsg(f->sock, &out, &vec, 1,
						vec.iov_len);
			if (result > 0) {
				f->down_offset += result;
				f->down_length -= result;
				progress = true;
			} else if (result != -EAGAIN) {
				hostnet_flow_close(f, true);
				return;
			}
		}
		if (!f->down_length && f->host_eof && !f->guest_shut) {
			kernel_sock_shutdown(f->sock, SHUT_WR);
			f->guest_shut = true;
		}
		if (f->guest_eof && f->host_eof && !f->up_length &&
		    !f->down_length) {
			hostnet_flow_close(f, false);
			return;
		}
	} while (progress && --rounds);
	if (progress)
		hostnet_flow_kick(f);
}

/* Lets a held SYN on, now that the host is connected or refused. */
static void hostnet_release_syn(struct hostnet_flow *f)
{
	struct sk_buff *syn = f->syn;

	f->syn = NULL;
	if (syn)
		netif_rx(syn);
}

static void hostnet_tcp_work(struct hostnet_flow *f)
{
	struct sock *sk;

	switch (f->state) {
	case HOSTNET_CONNECTING: {
		s32 error = 0;
		unsigned int length = sizeof(error);
		int ready = darwin_uml_hsock_poll(f->id);

		if (ready < 0)
			error = -ready;
		else if (!(ready & (DARWIN_UML_HSOCK_WRITABLE |
				    DARWIN_UML_HSOCK_ERROR |
				    DARWIN_UML_HSOCK_HANGUP))) {
			darwin_uml_hsock_arm(f->id, DARWIN_UML_HSOCK_WRITABLE);
			return;
		} else if (darwin_uml_hsock_get_option(f->id,
				DARWIN_UML_HSOCK_OPT_ERROR, &error, &length))
			error = EIO;
		if (error == 0) {
			WRITE_ONCE(f->last, jiffies);
			WRITE_ONCE(f->state, HOSTNET_ACCEPTING);
			hostnet_release_syn(f);
			return;
		}
		if (f->syn) {
			unsigned int offset = f->key.v6 ?
				sizeof(struct ipv6hdr) : ip_hdrlen(f->syn);

			if (f->key.v6)
				ipv6_find_hdr(f->syn, &offset, -1, NULL, NULL);
			if (error == ECONNREFUSED || error == ECONNRESET)
				hostnet_reset(f->syn, &f->key, offset);
			else if (error == ENETUNREACH || error == EHOSTUNREACH ||
				 error == EHOSTDOWN || error == ENETDOWN)
				hostnet_unreachable(f->syn, &f->key, -error);
		}
		hostnet_flow_close(f, false);
		return;
	}
	case HOSTNET_OPENING:
		sk = f->sock->sk;
		if (sk->sk_state == TCP_ESTABLISHED) {
			if (hostnet_start_relay(f)) {
				hostnet_flow_close(f, true);
				return;
			}
			break;
		}
		if (sk->sk_state == TCP_CLOSE)
			hostnet_flow_close(f, true);
		return;
	case HOSTNET_RELAYING:
		break;
	default:
		return;
	}
	hostnet_relay(f);
}

static void hostnet_datagram_work(struct hostnet_flow *f);

static void hostnet_flow_work(struct work_struct *work)
{
	struct hostnet_flow *f = container_of(work, struct hostnet_flow, work);

	if (f->key.protocol == IPPROTO_TCP)
		hostnet_tcp_work(f);
	else if (f->state != HOSTNET_CLOSED)
		hostnet_datagram_work(f);
	hostnet_flow_put(f);
}

/* Takes connections the outside's listeners completed. */
static void hostnet_accept_work(struct work_struct *work)
{
	unsigned int family;

	for (family = 0; family < 2; family++) {
		struct socket *listener = world->listener[family];

		while (listener) {
			struct sockaddr_storage local, peer;
			struct hostnet_flow *f;
			struct hostnet_key k = {};
			struct socket *child;

			if (kernel_accept(listener, &child, O_NONBLOCK))
				break;
			if (kernel_getsockname(child, (struct sockaddr *)&local) < 0 ||
			    kernel_getpeername(child, (struct sockaddr *)&peer) < 0) {
				sock_release(child);
				continue;
			}
			k.protocol = IPPROTO_TCP;
			k.v6 = family;
			if (family) {
				const struct sockaddr_in6 *l = (void *)&local;
				const struct sockaddr_in6 *p = (void *)&peer;

				k.guest = p->sin6_addr;
				k.guest_port = p->sin6_port;
				k.remote = l->sin6_addr;
				k.remote_port = l->sin6_port;
			} else {
				const struct sockaddr_in *l = (void *)&local;
				const struct sockaddr_in *p = (void *)&peer;

				k.guest.s6_addr32[3] = p->sin_addr.s_addr;
				k.guest_port = p->sin_port;
				k.remote.s6_addr32[3] = l->sin_addr.s_addr;
				k.remote_port = l->sin_port;
			}
			f = hostnet_flow_find(&k);
			if (!f || f->state != HOSTNET_ACCEPTING || f->sock) {
				if (f)
					hostnet_flow_put(f);
				sock_no_linger(child->sk);
				sock_release(child);
				continue;
			}
			hostnet_attach(f, child);
			if (hostnet_start_relay(f))
				hostnet_flow_close(f, true);
			hostnet_flow_kick(f);
			hostnet_flow_put(f);
		}
	}
}

static void hostnet_listener_data_ready(struct sock *sk)
{
	queue_work(world->wq, &world->accept_work);
}

/* Starts an outgoing TCP flow at the guest's SYN, which it keeps. */
static unsigned int hostnet_tcp_open(struct sk_buff *skb,
				     const struct hostnet_key *k)
{
	struct darwin_uml_hsock_address to = {
		.family = k->v6 ? DARWIN_UML_HSOCK_INET6 : DARWIN_UML_HSOCK_INET,
		.port = k->remote_port,
	};
	struct hostnet_flow *f = hostnet_flow_new(k);
	int error;

	if (!f)
		return NF_DROP;
	memcpy(to.address, k->v6 ? (const void *)k->remote.s6_addr :
	       (const void *)&k->remote.s6_addr32[3], k->v6 ? 16 : 4);
	f->outgoing = true;
	f->state = HOSTNET_CONNECTING;
	f->id = darwin_uml_hsock_open(to.family, DARWIN_UML_HSOCK_STREAM);
	if (f->id < 0 || darwin_hostsock_register(f->id, &f->client) ||
	    !hostnet_flow_insert(f)) {
		hostnet_flow_put(f);
		return NF_DROP;
	}
	f->syn = skb;
	error = darwin_uml_hsock_connect(f->id, &to);
	if (error && error != -EINPROGRESS) {
		f->syn = NULL;
		if (error == -ECONNREFUSED)
			hostnet_reset(skb, k, skb_transport_offset(skb));
		else
			hostnet_unreachable(skb, k, error);
		hostnet_flow_close(f, false);
		hostnet_flow_put(f);
		return NF_DROP;
	}
	/* The work finds the connect's end, now or at its event. */
	hostnet_flow_kick(f);
	hostnet_flow_put(f);
	return NF_STOLEN;
}

static unsigned int hostnet_tcp(struct sk_buff *skb, const struct hostnet_key *k,
				unsigned int offset,
				const struct nf_hook_state *state)
{
	struct tcphdr _th, *th = skb_header_pointer(skb, offset, sizeof(_th),
						    &_th);
	struct hostnet_flow *f;
	struct sock *sk;
	struct sock *listener;

	if (!th)
		return NF_DROP;
	skb_set_transport_header(skb, offset);
	if (k->v6)
		sk = nf_tproxy_get_sock_v6(state->net, skb, offset, IPPROTO_TCP,
					   &k->guest, &k->remote, th->source,
					   th->dest, state->in,
					   NF_TPROXY_LOOKUP_ESTABLISHED);
	else
		sk = nf_tproxy_get_sock_v4(state->net, skb, IPPROTO_TCP,
					   k->guest.s6_addr32[3],
					   k->remote.s6_addr32[3], th->source,
					   th->dest, state->in,
					   NF_TPROXY_LOOKUP_ESTABLISHED);
	if (sk && sk->sk_state == TCP_TIME_WAIT && th->syn && !th->ack) {
		/* A new connection on an old one's addresses. */
		inet_twsk_deschedule_put(inet_twsk(sk));
		sk = NULL;
	}
	if (sk) {
		nf_tproxy_assign_sock(skb, sk);
		return NF_ACCEPT;
	}
	if (!th->syn || th->ack) {
		hostnet_reset(skb, k, offset);
		return NF_DROP;
	}
	f = hostnet_flow_find(k);
	if (!f)
		return hostnet_tcp_open(skb, k);
	if (READ_ONCE(f->state) == HOSTNET_ACCEPTING && !f->sock &&
	    world->listener[k->v6]) {
		listener = world->listener[k->v6]->sk;
		hostnet_flow_put(f);
		sock_hold(listener);
		nf_tproxy_assign_sock(skb, listener);
		return NF_ACCEPT;
	}
	if (READ_ONCE(f->state) != HOSTNET_CONNECTING) {
		/* A connection that ended while its addresses come back. */
		hostnet_flow_close(f, false);
		hostnet_flow_put(f);
		return hostnet_tcp_open(skb, k);
	}
	hostnet_flow_put(f);
	return NF_DROP;
}

/* --- Datagrams --------------------------------------------------------- */

static unsigned long hostnet_idle(const struct hostnet_key *k)
{
	if (k->protocol == IPPROTO_ICMP)
		return HOSTNET_PING_IDLE;
	if (k->remote_port == htons(53))
		return HOSTNET_DNS_IDLE;
	return HOSTNET_UDP_IDLE;
}

/* Sends one received datagram's payload, `message`, to the guest. */
static void hostnet_datagram_in(struct hostnet_flow *f, const u8 *message,
				unsigned int length)
{
	const struct hostnet_key *k = &f->key;
	struct sk_buff *skb;

	if (k->protocol == IPPROTO_UDP) {
		struct udphdr *udp;

		skb = hostnet_packet(k->v6, sizeof(*udp) + length);
		if (!skb)
			return;
		udp = skb_put_zero(skb, sizeof(*udp));
		udp->source = k->remote_port;
		udp->dest = k->guest_port;
		udp->len = htons(sizeof(*udp) + length);
		skb_put_data(skb, message, length);
		hostnet_finish(skb, k, true, IPPROTO_UDP,
			       offsetof(struct udphdr, check));
		return;
	}
	/* An echo reply, which the host numbered as its own. */
	if (length < sizeof(struct icmphdr))
		return;
	skb = hostnet_packet(k->v6, length);
	if (!skb)
		return;
	{
		struct icmphdr *icmp = skb_put_data(skb, message, length);

		if (icmp->type != (k->v6 ? ICMPV6_ECHO_REPLY : ICMP_ECHOREPLY)) {
			kfree_skb(skb);
			return;
		}
		icmp->un.echo.id = k->guest_port;
	}
	hostnet_finish(skb, k, true, k->v6 ? IPPROTO_ICMPV6 : IPPROTO_ICMP,
		       offsetof(struct icmphdr, checksum));
}

static void hostnet_datagram_work(struct hostnet_flow *f)
{
	unsigned int rounds = 64;

	mutex_lock(&world->datagram_lock);
	while (rounds--) {
		unsigned int flags = 0;
		unsigned long whole = 0;
		long length = darwin_uml_hsock_receive(f->id, world->datagram,
						       HOSTNET_DATAGRAM, 0, NULL,
						       &flags, &whole);

		if (length == -EAGAIN) {
			darwin_uml_hsock_arm(f->id, DARWIN_UML_HSOCK_READABLE);
			break;
		}
		if (length < 0) {
			/* An ICMP error the host's socket kept; nothing
			 * more comes for this flow's datagram. */
			if (length != -ECONNREFUSED)
				break;
			continue;
		}
		WRITE_ONCE(f->last, jiffies);
		hostnet_datagram_in(f, world->datagram, length);
	}
	mutex_unlock(&world->datagram_lock);
	if (rounds == UINT_MAX)
		hostnet_flow_kick(f);
}

/* Carries a UDP datagram or an echo request on the flow's host socket. */
static unsigned int hostnet_datagram(struct sk_buff *skb,
				     struct hostnet_key *k,
				     unsigned int offset, u8 protocol,
				     const struct nf_hook_state *state)
{
	struct darwin_uml_hsock_address to = {
		.family = k->v6 ? DARWIN_UML_HSOCK_INET6 : DARWIN_UML_HSOCK_INET,
	};
	unsigned int payload_offset = offset;
	struct hostnet_flow *f;
	unsigned int length;
	struct sock *sk;
	void *buffer;

	if (k->protocol == IPPROTO_UDP) {
		struct udphdr _udp, *udp = skb_header_pointer(skb, offset,
							      sizeof(_udp),
							      &_udp);

		if (!udp)
			return NF_DROP;
		k->guest_port = udp->source;
		k->remote_port = udp->dest;
		to.port = udp->dest;
		payload_offset += sizeof(*udp);
		/* An answer to a peer of the host that entered through an
		 * inbound socket (darwin_hostnet_inbound_socket()) is that
		 * socket's. */
		sk = k->v6 ?
			nf_tproxy_get_sock_v6(state->net, skb, offset,
					      IPPROTO_UDP, &k->guest,
					      &k->remote, udp->source,
					      udp->dest, state->in,
					      NF_TPROXY_LOOKUP_ESTABLISHED) :
			nf_tproxy_get_sock_v4(state->net, skb, IPPROTO_UDP,
					      k->guest.s6_addr32[3],
					      k->remote.s6_addr32[3],
					      udp->source, udp->dest,
					      state->in,
					      NF_TPROXY_LOOKUP_ESTABLISHED);
		if (sk) {
			nf_tproxy_assign_sock(skb, sk);
			return NF_ACCEPT;
		}
	} else {
		struct icmphdr _icmp, *icmp = skb_header_pointer(skb, offset,
								 sizeof(_icmp),
								 &_icmp);

		if (!icmp || icmp->type != (k->v6 ? ICMPV6_ECHO_REQUEST :
					    ICMP_ECHO))
			return NF_DROP;
		k->guest_port = icmp->un.echo.id;
	}
	if (skb->len < payload_offset)
		return NF_DROP;
	length = skb->len - payload_offset;
	memcpy(to.address, k->v6 ? (const void *)k->remote.s6_addr :
	       (const void *)&k->remote.s6_addr32[3], k->v6 ? 16 : 4);

	f = hostnet_flow_find(k);
	if (!f) {
		f = hostnet_flow_new(k);
		if (!f)
			return NF_DROP;
		f->state = HOSTNET_RELAYING;
		f->id = darwin_uml_hsock_open(to.family,
					      k->protocol == IPPROTO_UDP ?
					      DARWIN_UML_HSOCK_DGRAM :
					      DARWIN_UML_HSOCK_ICMP);
		if (f->id < 0 || darwin_hostsock_register(f->id, &f->client) ||
		    darwin_uml_hsock_connect(f->id, &to) ||
		    !hostnet_flow_insert(f)) {
			hostnet_flow_put(f);
			return NF_DROP;
		}
		darwin_uml_hsock_arm(f->id, DARWIN_UML_HSOCK_READABLE);
	}
	buffer = kmalloc(max_t(unsigned int, length, 1), GFP_ATOMIC);
	if (buffer && !skb_copy_bits(skb, payload_offset, buffer, length)) {
		WRITE_ONCE(f->last, jiffies);
		darwin_uml_hsock_send(f->id, buffer, length, 0, NULL);
	}
	kfree(buffer);
	hostnet_flow_put(f);
	consume_skb(skb);
	return NF_STOLEN;
}

/* Closes datagram flows that have been idle too long. */
static void hostnet_collect(struct work_struct *work)
{
	struct hostnet_flow *f, *idle[32];
	unsigned int count = 0;
	unsigned int bucket;
	unsigned int i;

	spin_lock_bh(&world->lock);
	hash_for_each(world->flows, bucket, f, node) {
		unsigned long limit = f->key.protocol != IPPROTO_TCP ?
			hostnet_idle(&f->key) : HOSTNET_HANDSHAKE;

		/* A connection the guest never completed is given up. */
		if ((f->key.protocol == IPPROTO_TCP &&
		     (READ_ONCE(f->state) != HOSTNET_ACCEPTING || f->sock)) ||
		    time_before(jiffies, READ_ONCE(f->last) + limit))
			continue;
		if (count == ARRAY_SIZE(idle) || !kref_get_unless_zero(&f->ref))
			continue;
		idle[count++] = f;
	}
	spin_unlock_bh(&world->lock);
	for (i = 0; i < count; i++) {
		WRITE_ONCE(idle[i]->state, HOSTNET_CLOSED);
		hostnet_flow_unhash(idle[i]);
		hostnet_flow_put(idle[i]);
	}
	queue_delayed_work(world->wq, &world->collect,
			   count == ARRAY_SIZE(idle) ? 1 :
			   HOSTNET_COLLECT_INTERVAL);
}

/* --- The outside's hook ------------------------------------------------ */

static unsigned int hostnet_hook(void *priv, struct sk_buff *skb,
				 const struct nf_hook_state *state)
{
	struct hostnet_key k;
	unsigned int offset;
	u8 protocol;
	bool v6 = state->pf == NFPROTO_IPV6;

	if (state->in != world->peer)
		return NF_ACCEPT;
	if (!hostnet_key_of(skb, v6, &protocol, &offset, &k))
		return NF_DROP;
	if (v6 ? ipv6_addr_is_multicast(&k.remote) :
	    ipv4_is_multicast(k.remote.s6_addr32[3]) ||
	    ipv4_is_lbcast(k.remote.s6_addr32[3]))
		return NF_DROP;
	switch (protocol) {
	case IPPROTO_TCP: {
		struct tcphdr _th, *th = skb_header_pointer(skb, offset,
							    sizeof(_th), &_th);

		if (!th)
			return NF_DROP;
		k.guest_port = th->source;
		k.remote_port = th->dest;
		return hostnet_tcp(skb, &k, offset, state);
	}
	case IPPROTO_UDP:
	case IPPROTO_ICMP:
	case IPPROTO_ICMPV6:
		if ((protocol == IPPROTO_ICMP) == v6 &&
		    protocol != IPPROTO_UDP)
			return NF_DROP;
		return hostnet_datagram(skb, &k, offset, protocol, state);
	default:
		return NF_DROP;
	}
}

static const struct nf_hook_ops hostnet_hooks[] = {
	{
		.hook = hostnet_hook,
		.pf = NFPROTO_IPV4,
		.hooknum = NF_INET_PRE_ROUTING,
		.priority = NF_IP_PRI_MANGLE,
	},
	{
		.hook = hostnet_hook,
		.pf = NFPROTO_IPV6,
		.hooknum = NF_INET_PRE_ROUTING,
		.priority = NF_IP6_PRI_MANGLE,
	},
};

/* --- Incoming connections ---------------------------------------------- */

/* Whether a guest socket listens where hostnet0 is reached. */
static bool hostnet_guest_reached(const struct sock *sk,
				  const struct net_device *dev)
{
	struct net *net = sock_net(sk);
	bool reached;

	if (sk->sk_family == AF_INET) {
		__be32 address = inet_sk(sk)->inet_rcv_saddr;

		if (!address)
			return true;
		rcu_read_lock();
		reached = __ip_dev_find(net, address, false) == dev;
		rcu_read_unlock();
		return reached;
	}
#if IS_ENABLED(CONFIG_IPV6)
	if (ipv6_addr_any(&sk->sk_v6_rcv_saddr))
		return true;
	if (ipv6_addr_v4mapped(&sk->sk_v6_rcv_saddr)) {
		__be32 address = sk->sk_v6_rcv_saddr.s6_addr32[3];

		rcu_read_lock();
		reached = !address || __ip_dev_find(net, address, false) == dev;
		rcu_read_unlock();
		return reached;
	}
	return ipv6_chk_addr(net, &sk->sk_v6_rcv_saddr, dev, 0);
#else
	return false;
#endif
}

void darwin_hostnet_listening(struct sock *sk, bool listening)
{
	struct hostnet_guest_listener *request;
	struct net_device *dev;
	bool reached;

	if (!world || !hostnet_proxy_listeners ||
	    sk->sk_protocol != IPPROTO_TCP ||
	    (sk->sk_family != AF_INET && sk->sk_family != AF_INET6))
		return;
	if (listening) {
		rcu_read_lock();
		dev = rcu_dereference(world->guest);
		reached = dev && net_eq(sock_net(sk), dev_net(dev)) &&
			  hostnet_guest_reached(sk, dev);
		rcu_read_unlock();
		if (!reached)
			return;
	}
	request = kzalloc(sizeof(*request), GFP_ATOMIC);
	if (!request)
		return;
	request->sk = sk;
	request->family = sk->sk_family;
	request->port = inet_sk(sk)->inet_num;
	request->v6only = sk->sk_family == AF_INET6 && sk->sk_ipv6only;
	request->listening = listening;
	spin_lock_bh(&world->requests_lock);
	list_add_tail(&request->node, &world->requests);
	spin_unlock_bh(&world->requests_lock);
	queue_work(world->wq, &world->listen_work);
}

static void hostnet_listener_event(struct darwin_hostsock_client *client,
				   unsigned int ready)
{
	struct hostnet_listener *l = container_of(client,
						  struct hostnet_listener,
						  client);

	queue_work(world->wq, &l->work);
}

/*
 * Where a peer of the host enters the guest: fills the guest's and the
 * remote's addresses of `k` and the outside's `source` and `destination`
 * for a peer at `peer` reaching the guest's `k->guest_port`.  A peer on the
 * host's loopback, or at the guest's own address, is the router; an IPv6
 * one the router's link-local address.  `family` and `v6only` are the
 * guest listener's, or AF_UNSPEC for any.  Returns the addresses' length or
 * a negated errno.
 */
static int hostnet_inbound_route(const struct darwin_uml_hsock_address *peer,
				 int family, bool v6only, struct hostnet_key *k,
				 struct sockaddr_storage *source,
				 struct sockaddr_storage *destination)
{
	static const u8 mapped[12] = { [10] = 0xff, [11] = 0xff };
	struct hostnet_guest *g;
	struct net_device *dev;
	bool v4 = peer->family == DARWIN_UML_HSOCK_INET ||
		  !memcmp(peer->address, mapped, sizeof(mapped));
	__be32 router;
	int length = -ENETUNREACH;

	if (peer->family != DARWIN_UML_HSOCK_INET &&
	    peer->family != DARWIN_UML_HSOCK_INET6)
		return -EAFNOSUPPORT;
	rtnl_lock();
	dev = rtnl_dereference(world->guest);
	if (dev)
		dev_hold(dev);
	rtnl_unlock();
	if (!dev)
		return -ENETUNREACH;
	g = netdev_priv(dev);
	spin_lock_bh(&g->dhcp.lock);
	router = g->dhcp.lease.router;
	spin_unlock_bh(&g->dhcp.lock);
	if (!v4 && ipv6_addr_loopback((const struct in6_addr *)peer->address) &&
	    !(family == AF_INET6 && v6only))
		v4 = true;
	if (v4) {
		__be32 remote;
		__be32 guest = inet_select_addr(dev, 0, RT_SCOPE_UNIVERSE);
		struct sockaddr_in *s = (void *)source;
		struct sockaddr_in *d = (void *)destination;

		if (family == AF_INET6 && v6only)
			goto out;
		memcpy(&remote, peer->family == DARWIN_UML_HSOCK_INET ?
		       peer->address : peer->address + 12, 4);
		if (peer->family == DARWIN_UML_HSOCK_INET6 &&
		    ipv6_addr_loopback((const struct in6_addr *)peer->address))
			remote = htonl(INADDR_LOOPBACK);
		/* The host itself is the router to the guest. */
		if (ipv4_is_loopback(remote) || remote == guest)
			remote = router;
		if (!guest || !remote)
			goto out;
		k->guest.s6_addr32[3] = guest;
		k->remote.s6_addr32[3] = remote;
		s->sin_family = d->sin_family = AF_INET;
		s->sin_addr.s_addr = remote;
		s->sin_port = k->remote_port;
		d->sin_addr.s_addr = guest;
		d->sin_port = k->guest_port;
		length = sizeof(*s);
	} else {
		struct sockaddr_in6 *s = (void *)source;
		struct sockaddr_in6 *d = (void *)destination;

		if (family == AF_INET)
			goto out;
		memcpy(&k->remote, peer->address, 16);
		if (ipv6_addr_loopback(&k->remote)) {
			/* The router's link-local address, which the guest
			 * reaches through hostnet0. */
			k->remote.s6_addr[0] = 0xfe;
			k->remote.s6_addr[1] = 0x80;
			k->remote.s6_addr[15] = 1;
		}
		if (ipv6_dev_get_saddr(dev_net(dev), dev, &k->remote, 0,
				       &k->guest))
			goto out;
		s->sin6_family = d->sin6_family = AF_INET6;
		s->sin6_addr = k->remote;
		s->sin6_port = k->remote_port;
		d->sin6_addr = k->guest;
		d->sin6_port = k->guest_port;
		k->v6 = 1;
		length = sizeof(*s);
	}
out:
	dev_put(dev);
	return length;
}

/* The outside's transparent socket for `k`, a peer of the host's stand-in,
 * to be bound to the peer's address. */
static int hostnet_outside_socket(const struct hostnet_key *k,
				  struct socket **sockp)
{
	bool stream = k->protocol == IPPROTO_TCP;
	struct socket *sock;
	int error;

	error = sock_create_kern(world->net, k->v6 ? AF_INET6 : AF_INET,
				 stream ? SOCK_STREAM : SOCK_DGRAM,
				 stream ? IPPROTO_TCP : IPPROTO_UDP, &sock);
	if (error)
		return error;
	inet_set_bit(TRANSPARENT, sock->sk);
	sock->sk->sk_reuse = SK_CAN_REUSE;
	if (k->v6 && ipv6_addr_type(&k->remote) & IPV6_ADDR_LINKLOCAL)
		sock->sk->sk_bound_dev_if = world->peer->ifindex;
	*sockp = sock;
	return 0;
}

/* Opens the outside's connection to the guest for a host connection. */
static void hostnet_inbound(struct hostnet_listener *l, int id,
			    const struct darwin_uml_hsock_address *peer)
{
	struct sockaddr_storage source = {}, destination = {};
	struct hostnet_flow *f;
	struct hostnet_key k = {
		.protocol = IPPROTO_TCP,
		.guest_port = htons(l->port),
		.remote_port = peer->port,
	};
	struct socket *sock;
	int length;
	int error;

	length = hostnet_inbound_route(peer, l->family, l->v6only, &k, &source,
				       &destination);
	if (length < 0) {
		darwin_uml_hsock_close(id);
		return;
	}
	f = hostnet_flow_new(&k);
	if (!f) {
		darwin_uml_hsock_close(id);
		return;
	}
	f->id = id;
	f->state = HOSTNET_OPENING;
	if (darwin_hostsock_register(id, &f->client) ||
	    !hostnet_flow_insert(f)) {
		hostnet_flow_put(f);
		return;
	}
	error = hostnet_outside_socket(&k, &sock);
	if (error) {
		hostnet_flow_close(f, true);
		hostnet_flow_put(f);
		return;
	}
	hostnet_attach(f, sock);
	error = kernel_bind(sock, (struct sockaddr *)&source, length);
	if (!error)
		error = kernel_connect(sock, (struct sockaddr *)&destination,
				       length, O_NONBLOCK);
	if (error && error != -EINPROGRESS)
		hostnet_flow_close(f, true);
	else
		hostnet_flow_kick(f);
	hostnet_flow_put(f);
}

int darwin_hostnet_inbound_socket(bool stream,
				  const struct darwin_uml_hsock_address *peer,
				  __be16 port, struct socket **sockp,
				  struct sockaddr_storage *destination)
{
	struct sockaddr_storage source = {};
	struct hostnet_key k = {
		.protocol = stream ? IPPROTO_TCP : IPPROTO_UDP,
		.guest_port = port,
		.remote_port = peer->port,
	};
	struct socket *sock;
	int length;
	int error;

	if (!world)
		return -ENETUNREACH;
	if (!port || !peer->port)
		return -EINVAL;
	memset(destination, 0, sizeof(*destination));
	length = hostnet_inbound_route(peer, AF_UNSPEC, false, &k, &source,
				       destination);
	if (length < 0)
		return length;
	error = hostnet_outside_socket(&k, &sock);
	if (error)
		return error;
	error = kernel_bind(sock, (struct sockaddr *)&source, length);
	if (error) {
		sock_release(sock);
		return error;
	}
	*sockp = sock;
	return length;
}

static void hostnet_listener_work(struct work_struct *work)
{
	struct hostnet_listener *l = container_of(work, struct hostnet_listener,
						  work);

	for (;;) {
		struct darwin_uml_hsock_address peer;
		int id = darwin_uml_hsock_accept(l->id, &peer);

		if (id == -EAGAIN) {
			darwin_uml_hsock_arm(l->id, DARWIN_UML_HSOCK_READABLE);
			return;
		}
		if (id < 0)
			return;
		hostnet_inbound(l, id, &peer);
	}
}

static struct hostnet_listener *hostnet_listener_open(int family, u16 port,
						      bool v6only)
{
	struct darwin_uml_hsock_address any = {
		.family = family == AF_INET6 ? DARWIN_UML_HSOCK_INET6 :
			DARWIN_UML_HSOCK_INET,
		.port = htons(port),
	};
	struct hostnet_listener *l = kzalloc(sizeof(*l), GFP_KERNEL);
	s32 on = 1;
	s32 only = v6only;
	int error;

	if (!l)
		return NULL;
	l->family = family;
	l->port = port;
	l->v6only = v6only;
	l->client.event = hostnet_listener_event;
	INIT_WORK(&l->work, hostnet_listener_work);
	l->id = darwin_uml_hsock_open(any.family, DARWIN_UML_HSOCK_STREAM);
	if (l->id < 0) {
		kfree(l);
		return NULL;
	}
	darwin_uml_hsock_set_option(l->id, DARWIN_UML_HSOCK_OPT_REUSEADDR, &on,
				    sizeof(on));
	if (family == AF_INET6)
		darwin_uml_hsock_set_option(l->id,
					    DARWIN_UML_HSOCK_OPT_IPV6_V6ONLY,
					    &only, sizeof(only));
	error = darwin_uml_hsock_bind(l->id, &any);
	if (!error)
		error = darwin_uml_hsock_listen(l->id, 128);
	if (!error)
		error = darwin_hostsock_register(l->id, &l->client);
	if (error) {
		pr_notice_ratelimited("Darwin host network: cannot listen on "
				      "the host's port %u (%d)\n", port, error);
		darwin_uml_hsock_close(l->id);
		kfree(l);
		return NULL;
	}
	darwin_uml_hsock_arm(l->id, DARWIN_UML_HSOCK_READABLE);
	return l;
}

static void hostnet_listener_close(struct hostnet_listener *l)
{
	darwin_hostsock_unregister(l->id);
	synchronize_rcu();
	cancel_work_sync(&l->work);
	darwin_uml_hsock_close(l->id);
	kfree(l);
}

static void hostnet_listen_work(struct work_struct *work)
{
	LIST_HEAD(requests);
	struct hostnet_guest_listener *request, *next;

	spin_lock_bh(&world->requests_lock);
	list_splice_init(&world->requests, &requests);
	spin_unlock_bh(&world->requests_lock);

	mutex_lock(&world->listen_lock);
	list_for_each_entry_safe(request, next, &requests, node) {
		struct hostnet_guest_listener *known = NULL, *g;
		struct hostnet_listener *l, *found = NULL;

		list_del(&request->node);
		list_for_each_entry(g, &world->guest_listeners, node)
			if (g->sk == request->sk)
				known = g;
		if (!request->listening) {
			kfree(request);
			if (!known)
				continue;
			request = known;
			list_del(&known->node);
		}
		list_for_each_entry(l, &world->listeners, node)
			if (l->family == request->family &&
			    l->port == request->port &&
			    l->v6only == request->v6only)
				found = l;
		if (request->listening) {
			if (known) {
				kfree(request);
				continue;
			}
			if (!found) {
				found = hostnet_listener_open(request->family,
							      request->port,
							      request->v6only);
				if (found)
					list_add(&found->node, &world->listeners);
			}
			if (found)
				found->users++;
			list_add(&request->node, &world->guest_listeners);
			continue;
		}
		if (found && !--found->users) {
			list_del(&found->node);
			hostnet_listener_close(found);
		}
		kfree(request);
	}
	mutex_unlock(&world->listen_lock);
}

/* --- hostnet0 ---------------------------------------------------------- */

static void hostnet_carrier_work(struct work_struct *work)
{
	struct hostnet_guest *g = container_of(work, struct hostnet_guest,
					       carrier.work);

	WRITE_ONCE(g->holding, false);
	netif_carrier_on(g->dev);
}

static void hostnet_advertise_work(struct work_struct *work)
{
	struct hostnet_guest *g = container_of(work, struct hostnet_guest,
					       advertise.work);

	if (netif_running(g->dev) && READ_ONCE(g->fakedhcp))
		hostnet_fakedhcp_advertise(&g->dhcp, g->dev);
	queue_delayed_work(world->wq, &g->advertise,
			   HOSTNET_ADVERTISE_INTERVAL);
}

static netdev_tx_t hostnet_guest_transmit(struct sk_buff *skb,
					  struct net_device *dev)
{
	struct hostnet_guest *g = netdev_priv(dev);
	struct net_device *peer = world->peer;
	const struct ethhdr *eth;
	__be16 protocol;

	DEV_STATS_INC(dev, tx_packets);
	DEV_STATS_ADD(dev, tx_bytes, skb->len);
	if (READ_ONCE(g->fakedhcp) &&
	    hostnet_fakedhcp_answer(&g->dhcp, dev, skb))
		goto consume;
	if (skb->len < ETH_HLEN)
		goto drop;
	eth = (const struct ethhdr *)skb->data;
	protocol = eth->h_proto;
	/* Multicast and broadcast do not leave the guest. */
	if (is_multicast_ether_addr(eth->h_dest) ||
	    (protocol != htons(ETH_P_IP) && protocol != htons(ETH_P_IPV6)))
		goto drop;
	skb_orphan(skb);
	skb_pull(skb, ETH_HLEN);
	skb_reset_network_header(skb);
	skb_reset_mac_header(skb);
	skb->protocol = protocol;
	skb_scrub_packet(skb, true);
	skb->dev = peer;
	DEV_STATS_INC(peer, rx_packets);
	DEV_STATS_ADD(peer, rx_bytes, skb->len);
	netif_rx(skb);
	return NETDEV_TX_OK;
drop:
	DEV_STATS_INC(dev, tx_dropped);
consume:
	dev_kfree_skb(skb);
	return NETDEV_TX_OK;
}

static void hostnet_guest_uninit(struct net_device *dev)
{
	struct hostnet_guest *g = netdev_priv(dev);

	cancel_delayed_work_sync(&g->carrier);
	cancel_delayed_work_sync(&g->advertise);
	if (world && rtnl_dereference(world->guest) == dev)
		RCU_INIT_POINTER(world->guest, NULL);
}

static int hostnet_guest_open(struct net_device *dev)
{
	struct hostnet_guest *g = netdev_priv(dev);

	mod_delayed_work(world->wq, &g->advertise, HZ);
	return 0;
}

static const struct net_device_ops hostnet_guest_ops = {
	.ndo_uninit = hostnet_guest_uninit,
	.ndo_open = hostnet_guest_open,
	.ndo_start_xmit = hostnet_guest_transmit,
	.ndo_set_mac_address = eth_mac_addr,
	.ndo_validate_addr = eth_validate_addr,
};

static void hostnet_guest_setup(struct net_device *dev)
{
	struct hostnet_guest *g = netdev_priv(dev);

	ether_setup(dev);
	dev->netdev_ops = &hostnet_guest_ops;
	dev->rtnl_link_ops = &hostnet_link_ops;
	dev->priv_flags |= IFF_NO_QUEUE | IFF_LIVE_ADDR_CHANGE;
	dev->lltx = true;
	dev->netns_immutable = true;
	dev->features = NETIF_F_SG | NETIF_F_HW_CSUM | NETIF_F_HIGHDMA |
			NETIF_F_ALL_TSO;
	dev->hw_features = dev->features;
	dev->min_mtu = 68;
	dev->max_mtu = 65535;
	dev->needs_free_netdev = true;
	eth_hw_addr_random(dev);
	g->dev = dev;
	g->fakedhcp = true;
	hostnet_fakedhcp_init(&g->dhcp, true);
	INIT_DELAYED_WORK(&g->carrier, hostnet_carrier_work);
	INIT_DELAYED_WORK(&g->advertise, hostnet_advertise_work);
}

/* Gives the device the lease of the host's primary interface. */
static void hostnet_guest_lease(struct net_device *dev,
				const struct hostnet_snapshot *snapshot)
{
	struct hostnet_guest *g = netdev_priv(dev);
	struct hostnet_lease lease;
	struct hostnet_lease old;

	if (!snapshot || (g->dhcp.leased &&
			  !(snapshot->state.path &
			    DARWIN_UML_HNET_PATH_SATISFIED)))
		return;
	hostnet_compute_lease(snapshot, 0, &lease);
	spin_lock_bh(&g->dhcp.lock);
	old = g->dhcp.lease;
	spin_unlock_bh(&g->dhcp.lock);
	if (hostnet_fakedhcp_set(&g->dhcp, &lease) && READ_ONCE(g->fakedhcp)) {
		netdev_info(dev, "the host's lease is now %pI4/%pI4\n",
			    &lease.address, &lease.netmask);
		WRITE_ONCE(g->holding, true);
		netif_carrier_off(dev);
		mod_delayed_work(world->wq, &g->carrier, HOSTNET_CARRIER_HOLD);
	}
	if (netif_running(dev) && READ_ONCE(g->fakedhcp) &&
	    (old.prefixes != lease.prefixes ||
	     old.ipv6_router != lease.ipv6_router ||
	     memcmp(old.prefix, lease.prefix, sizeof(old.prefix))))
		hostnet_fakedhcp_readvertise(&g->dhcp, dev, &old);
}

static const struct nla_policy hostnet_policy[IFLA_HOSTNET_MAX + 1] = {
	[IFLA_HOSTNET_FAKEDHCP] = { .type = NLA_U8 },
};

static int hostnet_newlink(struct net_device *dev,
			   struct rtnl_newlink_params *params,
			   struct netlink_ext_ack *extack)
{
	struct hostnet_guest *g = netdev_priv(dev);
	struct nlattr **data = params->data;
	int error;

	if (!world) {
		NL_SET_ERR_MSG(extack, "hostnet needs the tproxy network mode");
		return -EOPNOTSUPP;
	}
	if (rtnl_dereference(world->guest)) {
		NL_SET_ERR_MSG(extack, "the guest has a hostnet device already");
		return -EBUSY;
	}
	if (data && data[IFLA_HOSTNET_FAKEDHCP])
		g->fakedhcp = nla_get_u8(data[IFLA_HOSTNET_FAKEDHCP]);
	error = register_netdevice(dev);
	if (error)
		return error;
	rcu_assign_pointer(world->guest, dev);
	mutex_lock(&hostnet_snapshot_lock);
	hostnet_guest_lease(dev, hostnet_latest);
	mutex_unlock(&hostnet_snapshot_lock);
	return 0;
}

static int hostnet_changelink(struct net_device *dev, struct nlattr *tb[],
			      struct nlattr *data[],
			      struct netlink_ext_ack *extack)
{
	struct hostnet_guest *g = netdev_priv(dev);

	if (data && data[IFLA_HOSTNET_FAKEDHCP])
		WRITE_ONCE(g->fakedhcp,
			   nla_get_u8(data[IFLA_HOSTNET_FAKEDHCP]));
	return 0;
}

static size_t hostnet_get_size(const struct net_device *dev)
{
	return nla_total_size(1);
}

static int hostnet_fill_info(struct sk_buff *skb, const struct net_device *dev)
{
	const struct hostnet_guest *g = netdev_priv(dev);

	return nla_put_u8(skb, IFLA_HOSTNET_FAKEDHCP, READ_ONCE(g->fakedhcp)) ?
		-EMSGSIZE : 0;
}

static struct rtnl_link_ops hostnet_link_ops = {
	.kind = "hostnet",
	.priv_size = sizeof(struct hostnet_guest),
	.setup = hostnet_guest_setup,
	.maxtype = IFLA_HOSTNET_MAX,
	.policy = hostnet_policy,
	.newlink = hostnet_newlink,
	.changelink = hostnet_changelink,
	.get_size = hostnet_get_size,
	.fill_info = hostnet_fill_info,
};

void hostnet_proxy_refresh(const struct hostnet_snapshot *snapshot)
{
	struct net_device *dev;

	rtnl_lock();
	dev = rtnl_dereference(world->guest);
	if (dev)
		hostnet_guest_lease(dev, snapshot);
	rtnl_unlock();
}

/* --- The outside ------------------------------------------------------- */

static netdev_tx_t hostnet_peer_transmit(struct sk_buff *skb,
					 struct net_device *dev)
{
	DEV_STATS_INC(dev, tx_packets);
	DEV_STATS_ADD(dev, tx_bytes, skb->len);
	skb_reset_network_header(skb);
	hostnet_to_guest(skb);
	return NETDEV_TX_OK;
}

static const struct net_device_ops hostnet_peer_ops = {
	.ndo_start_xmit = hostnet_peer_transmit,
};

static void hostnet_peer_setup(struct net_device *dev)
{
	dev->netdev_ops = &hostnet_peer_ops;
	dev->type = ARPHRD_NONE;
	dev->hard_header_len = 0;
	dev->needed_headroom = ETH_HLEN;
	dev->addr_len = 0;
	dev->mtu = 65535;
	dev->min_mtu = 68;
	dev->max_mtu = 65535;
	dev->flags = IFF_NOARP | IFF_POINTOPOINT;
	dev->priv_flags |= IFF_NO_QUEUE;
	dev->lltx = true;
	dev->netns_immutable = true;
	dev->features = NETIF_F_SG | NETIF_F_HW_CSUM | NETIF_F_HIGHDMA |
			NETIF_F_ALL_TSO;
	dev->hw_features = dev->features;
}

/* Sends one rtnetlink request in the outside and returns its answer. */
static int hostnet_request(struct socket *sock, struct nlmsghdr *message)
{
	struct sockaddr_nl kernel = { .nl_family = AF_NETLINK };
	struct msghdr msg = {
		.msg_name = &kernel,
		.msg_namelen = sizeof(kernel),
	};
	struct kvec vec = { message, message->nlmsg_len };
	u8 reply[256];
	struct nlmsghdr *answer = (struct nlmsghdr *)reply;
	int length;

	length = kernel_sendmsg(sock, &msg, &vec, 1, vec.iov_len);
	if (length < 0)
		return length;
	vec.iov_base = reply;
	vec.iov_len = sizeof(reply);
	memset(&msg, 0, sizeof(msg));
	length = kernel_recvmsg(sock, &msg, &vec, 1, sizeof(reply), 0);
	if (length < (int)NLMSG_LENGTH(sizeof(struct nlmsgerr)) ||
	    answer->nlmsg_type != NLMSG_ERROR)
		return -EIO;
	return ((struct nlmsgerr *)NLMSG_DATA(answer))->error;
}

struct hostnet_message {
	struct nlmsghdr header;
	union {
		struct rtmsg route;
		struct fib_rule_hdr rule;
	};
	u8 attributes[64];
};

static void hostnet_attribute(struct hostnet_message *m, u16 type,
			      const void *data, u16 length)
{
	struct nlattr *a = (void *)((u8 *)m + NLMSG_ALIGN(m->header.nlmsg_len));

	a->nla_type = type;
	a->nla_len = nla_attr_size(length);
	memcpy(nla_data(a), data, length);
	m->header.nlmsg_len = NLMSG_ALIGN(m->header.nlmsg_len) +
		nla_total_size(length);
}

static void hostnet_message(struct hostnet_message *m, u16 type, size_t head)
{
	memset(m, 0, sizeof(*m));
	m->header.nlmsg_len = NLMSG_LENGTH(head);
	m->header.nlmsg_type = type;
	m->header.nlmsg_flags = NLM_F_REQUEST | NLM_F_ACK | NLM_F_CREATE |
				NLM_F_EXCL;
}

/* The outside's routing: everything from hostnet is local (table 100),
 * everything else leaves through hostnet. */
static int hostnet_route_outside(void)
{
	struct hostnet_message m;
	struct socket *sock;
	u32 index;
	u32 priority = HOSTNET_RULE_PRIORITY;
	int family;
	int error;

	error = sock_create_kern(world->net, AF_NETLINK, SOCK_RAW,
				 NETLINK_ROUTE, &sock);
	if (error)
		return error;
	for (family = AF_INET; family <= AF_INET6 && !error;
	     family += AF_INET6 - AF_INET) {
		if (family == AF_INET6 && !IS_ENABLED(CONFIG_IPV6))
			break;
		hostnet_message(&m, RTM_NEWROUTE, sizeof(m.route));
		m.route.rtm_family = family;
		m.route.rtm_table = RT_TABLE_MAIN;
		m.route.rtm_protocol = RTPROT_KERNEL;
		m.route.rtm_scope = RT_SCOPE_LINK;
		m.route.rtm_type = RTN_UNICAST;
		index = world->peer->ifindex;
		hostnet_attribute(&m, RTA_OIF, &index, sizeof(index));
		error = hostnet_request(sock, &m.header);
		if (error)
			break;
		hostnet_message(&m, RTM_NEWROUTE, sizeof(m.route));
		m.route.rtm_family = family;
		m.route.rtm_table = HOSTNET_TABLE;
		m.route.rtm_protocol = RTPROT_KERNEL;
		m.route.rtm_scope = RT_SCOPE_HOST;
		m.route.rtm_type = RTN_LOCAL;
		index = world->net->loopback_dev->ifindex;
		hostnet_attribute(&m, RTA_OIF, &index, sizeof(index));
		error = hostnet_request(sock, &m.header);
		if (error)
			break;
		hostnet_message(&m, RTM_NEWRULE, sizeof(m.rule));
		m.rule.family = family;
		m.rule.table = HOSTNET_TABLE;
		m.rule.action = FR_ACT_TO_TBL;
		hostnet_attribute(&m, FRA_IIFNAME, HOSTNET_PEER_NAME,
				  sizeof(HOSTNET_PEER_NAME));
		hostnet_attribute(&m, FRA_PRIORITY, &priority,
				  sizeof(priority));
		error = hostnet_request(sock, &m.header);
	}
	sock_release(sock);
	return error;
}

static int hostnet_listen_outside(int family)
{
	struct sockaddr_storage any = { .ss_family = family };
	struct socket *sock;
	int error;

	error = sock_create_kern(world->net, family, SOCK_STREAM, IPPROTO_TCP,
				 &sock);
	if (error)
		return error;
	inet_set_bit(TRANSPARENT, sock->sk);
	if (family == AF_INET6)
		sock->sk->sk_ipv6only = true;
	error = kernel_bind(sock, (struct sockaddr *)&any,
			    family == AF_INET6 ? sizeof(struct sockaddr_in6) :
			    sizeof(struct sockaddr_in));
	if (!error)
		error = kernel_listen(sock, 1024);
	if (error) {
		sock_release(sock);
		return error;
	}
	write_lock_bh(&sock->sk->sk_callback_lock);
	sock->sk->sk_data_ready = hostnet_listener_data_ready;
	write_unlock_bh(&sock->sk->sk_callback_lock);
	world->listener[family == AF_INET6] = sock;
	return 0;
}

int hostnet_proxy_init(const struct hostnet_snapshot *snapshot)
{
	struct hostnet_world *w;
	struct net_device *dev;
	int error;

	if (!darwin_hostsock_running())
		return -ENODEV;
	w = kzalloc(sizeof(*w), GFP_KERNEL);
	if (!w)
		return -ENOMEM;
	spin_lock_init(&w->lock);
	hash_init(w->flows);
	mutex_init(&w->listen_lock);
	INIT_LIST_HEAD(&w->listeners);
	INIT_LIST_HEAD(&w->guest_listeners);
	spin_lock_init(&w->requests_lock);
	INIT_LIST_HEAD(&w->requests);
	INIT_WORK(&w->listen_work, hostnet_listen_work);
	INIT_WORK(&w->accept_work, hostnet_accept_work);
	INIT_DELAYED_WORK(&w->collect, hostnet_collect);
	mutex_init(&w->datagram_lock);
	w->datagram = kvmalloc(HOSTNET_DATAGRAM, GFP_KERNEL);
	w->wq = alloc_workqueue("darwin-hostnet", WQ_UNBOUND, 0);
	w->net = copy_net_ns(CLONE_NEWNET, &init_user_ns, &init_net);
	if (!w->datagram || !w->wq || IS_ERR(w->net)) {
		error = IS_ERR(w->net) ? PTR_ERR(w->net) : -ENOMEM;
		goto fail;
	}
	world = w;

	rtnl_lock();
	w->peer = alloc_netdev(0, HOSTNET_PEER_NAME, NET_NAME_PREDICTABLE,
			       hostnet_peer_setup);
	error = w->peer ? 0 : -ENOMEM;
	if (!error) {
		dev_net_set(w->peer, w->net);
		error = register_netdevice(w->peer);
		if (error) {
			free_netdev(w->peer);
			w->peer = NULL;
		}
	}
	if (!error)
		error = dev_change_flags(w->net->loopback_dev,
					 w->net->loopback_dev->flags | IFF_UP,
					 NULL);
	if (!error)
		error = dev_change_flags(w->peer, w->peer->flags | IFF_UP,
					 NULL);
	rtnl_unlock();
	if (!error)
		error = hostnet_route_outside();
	if (!error)
		error = nf_defrag_ipv4_enable(w->net);
#if IS_ENABLED(CONFIG_IPV6)
	if (!error)
		error = nf_defrag_ipv6_enable(w->net);
#endif
	if (!error)
		error = nf_register_net_hooks(w->net, hostnet_hooks,
					      IS_ENABLED(CONFIG_IPV6) ? 2 : 1);
	if (!error)
		error = hostnet_listen_outside(AF_INET);
	if (!error && IS_ENABLED(CONFIG_IPV6))
		error = hostnet_listen_outside(AF_INET6);
	if (error) {
		/* What was made stays: the device answers nothing. */
		pr_warn("Darwin host network: the proxy's outside failed (%d)\n",
			error);
		return error;
	}
	queue_delayed_work(w->wq, &w->collect, HOSTNET_COLLECT_INTERVAL);

	error = rtnl_link_register(&hostnet_link_ops);
	if (error)
		return error;
	rtnl_lock();
	dev = alloc_netdev(sizeof(struct hostnet_guest), "hostnet0",
			   NET_NAME_PREDICTABLE, hostnet_guest_setup);
	error = dev ? register_netdevice(dev) : -ENOMEM;
	if (!error) {
		rcu_assign_pointer(w->guest, dev);
		mutex_lock(&hostnet_snapshot_lock);
		hostnet_guest_lease(dev, snapshot);
		mutex_unlock(&hostnet_snapshot_lock);
	} else if (dev) {
		free_netdev(dev);
	}
	rtnl_unlock();
	return error;

fail:
	if (w->wq)
		destroy_workqueue(w->wq);
	if (!IS_ERR_OR_NULL(w->net))
		put_net(w->net);
	kvfree(w->datagram);
	kfree(w);
	return error;
}
