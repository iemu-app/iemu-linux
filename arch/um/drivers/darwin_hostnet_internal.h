/* SPDX-License-Identifier: GPL-2.0 */
#ifndef __DARWIN_HOSTNET_INTERNAL_H
#define __DARWIN_HOSTNET_INTERNAL_H

/*
 * What the Darwin host-network drivers share: the host's network as the
 * bridge last reported it (darwin_hostnet_kern.c reads it), and the fake
 * DHCP server a hostmirror or hostnet device answers its guest with.
 */

#include <linux/etherdevice.h>
#include <linux/in6.h>
#include <linux/skbuff.h>
#include <linux/spinlock.h>
#include <darwin_hostnet.h>

/* Room for a snapshot; a host with more lists only these. */
#define HOSTNET_INTERFACES 64
#define HOSTNET_ADDRESSES 256
#define HOSTNET_ROUTES 256

struct hostnet_snapshot {
	struct darwin_uml_hnet_state state;
	unsigned int interfaces;
	unsigned int addresses;
	unsigned int routes;
	struct darwin_uml_hnet_interface interface[HOSTNET_INTERFACES];
	struct darwin_uml_hnet_address address[HOSTNET_ADDRESSES];
	struct darwin_uml_hnet_route route[HOSTNET_ROUTES];
};

/* The IPv6 prefixes a router advertisement carries at most. */
#define HOSTNET_PREFIXES 4

/* What a fake DHCP server leases: one host interface's IPv4 address. */
struct hostnet_lease {
	__be32 address;
	__be32 netmask;
	__be32 router;
	__be32 name_server;
	unsigned int mtu;
	/* The /64 prefixes a router advertisement offers, and whether it
	 * offers a default route; only a device that advertises uses them. */
	unsigned int prefixes;
	struct in6_addr prefix[HOSTNET_PREFIXES];
	bool ipv6_router;
};

struct hostnet_fakedhcp {
	/* Guards lease and leased. */
	spinlock_t lock;
	struct hostnet_lease lease;
	bool leased;
	/* Answer router solicitations and neighbour solicitations too. */
	bool ipv6;
	/* The server's hardware address: the router and every neighbour the
	 * guest resolves. */
	u8 server_mac[ETH_ALEN];
};

void hostnet_fakedhcp_init(struct hostnet_fakedhcp *dhcp, bool ipv6);
/* The lease of host interface `index` (the primary when 0) in `snapshot`. */
void hostnet_compute_lease(const struct hostnet_snapshot *snapshot, u32 index,
			   struct hostnet_lease *lease);
/* Replaces the lease; returns whether a lease the guest held changed. */
bool hostnet_fakedhcp_set(struct hostnet_fakedhcp *dhcp,
			  const struct hostnet_lease *lease);
/* Answers a frame the device transmitted when it is DHCP, ARP or (with
 * ipv6) a neighbour or router solicitation; returns whether it was one.
 * The caller keeps the frame. */
bool hostnet_fakedhcp_answer(struct hostnet_fakedhcp *dhcp,
			     struct net_device *dev, struct sk_buff *skb);
/* Sends an unsolicited router advertisement. */
void hostnet_fakedhcp_advertise(struct hostnet_fakedhcp *dhcp,
				struct net_device *dev);
/* Advertises the lease's prefixes, retiring those of `old` it lacks. */
void hostnet_fakedhcp_readvertise(struct hostnet_fakedhcp *dhcp,
				  struct net_device *dev,
				  const struct hostnet_lease *old);
/* Hands an Ethernet frame to the device's receive path. */
void hostnet_deliver(struct net_device *dev, struct sk_buff *skb);

/* Whether an interface of the snapshot has an address beyond link-local. */
bool hostnet_routable(const struct hostnet_snapshot *snapshot, u32 index);
const struct darwin_uml_hnet_interface *
hostnet_interface(const struct hostnet_snapshot *snapshot, u32 index);

/* The newest snapshot, which `hostnet_snapshot_lock` guards; NULL before the
 * first. */
extern struct mutex hostnet_snapshot_lock;
extern struct hostnet_snapshot *hostnet_latest;

#if IS_ENABLED(CONFIG_UML_DARWIN_HOST_PROXY)
int hostnet_proxy_init(const struct hostnet_snapshot *snapshot);
void hostnet_proxy_refresh(const struct hostnet_snapshot *snapshot);
#else
static inline int hostnet_proxy_init(const struct hostnet_snapshot *snapshot)
{
	return -EOPNOTSUPP;
}
static inline void hostnet_proxy_refresh(const struct hostnet_snapshot *s)
{
}
#endif

#endif
