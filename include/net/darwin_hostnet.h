/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _NET_DARWIN_HOSTNET_H
#define _NET_DARWIN_HOSTNET_H

#include <linux/netdevice.h>
#include <linux/in6.h>

struct sock;
struct fib6_config;

/*
 * How a guest of a Darwin host reaches the network, as the host states it
 * with darwin_net.mode= (arch/um/drivers/darwin_net_kern.c):
 *
 *  - null: the guest has loopback alone;
 *  - host: the guest's TCP, UDP and ping sockets are the host's
 *    (darwin_hostsock_kern.c) and its interfaces mirror the host's
 *    (darwin_hostnet_kern.c); no frame leaves the guest;
 *  - tproxy: the guest's own stack sends through hostnet0, behind which an
 *    in-kernel transparent proxy carries each TCP, UDP and ping flow on a
 *    host socket (darwin_hostnet_proxy.c).
 *
 * Unstated, the guest takes what the host offers: a mirrored network as in
 * host mode, or a user network (eth0).
 */
enum darwin_net_mode {
	DARWIN_NET_MODE_UNSET,
	DARWIN_NET_MODE_NULL,
	DARWIN_NET_MODE_HOST,
	DARWIN_NET_MODE_TPROXY,
};

enum darwin_net_mode darwin_net_mode(void);

#if IS_ENABLED(CONFIG_UML_DARWIN_HOST_NETWORK)
/*
 * A mirror of a host interface whose addresses and routes are the host's,
 * which only the driver sets: a request that would change them succeeds and
 * changes nothing.  A mirror that answers DHCP (fakedhcp) is not one: its
 * addresses and routes are the guest's own.
 */
bool darwin_hostnet_mirror(const struct net_device *dev);
/* Make the device's IPv4 or IPv6 addresses exactly these. RTNL held. */
int devinet_mirror_set(struct net_device *dev, const __be32 *addresses,
		       const u8 *prefixes, unsigned int count);
int addrconf_mirror_set(struct net_device *dev,
			const struct in6_addr *addresses, const u8 *prefixes,
			const bool *deprecated, unsigned int count);
/* Deletes the IPv6 route `cfg` names, as RTM_DELROUTE would. RTNL held. */
int darwin_hostnet_route6_del(struct fib6_config *cfg);
#else
static inline bool darwin_hostnet_mirror(const struct net_device *dev)
{
	return false;
}
#endif

struct darwin_uml_hsock_address;
struct sockaddr_storage;
struct socket;

#if IS_ENABLED(CONFIG_UML_DARWIN_HOST_PROXY)
/* A TCP socket of the guest starts or stops listening: the proxy listens on
 * the host for it, unless darwin_net.proxy_listeners=0.  Called with the
 * socket locked. */
void darwin_hostnet_listening(struct sock *sk, bool listening);
/* An unconnected TCP (`stream`) or UDP socket of the proxy's namespace that
 * stands for `peer`, a peer of the host, bound to its address (the router's
 * for one on the host's loopback); connecting it to `destination` reaches
 * `port` of the guest's address through hostnet0.  Returns the address
 * length, or -ENETUNREACH outside tproxy mode or another negated errno. */
int darwin_hostnet_inbound_socket(bool stream,
				  const struct darwin_uml_hsock_address *peer,
				  __be16 port, struct socket **sockp,
				  struct sockaddr_storage *destination);
#else
static inline void darwin_hostnet_listening(struct sock *sk, bool listening)
{
}

static inline int
darwin_hostnet_inbound_socket(bool stream,
			      const struct darwin_uml_hsock_address *peer,
			      __be16 port, struct socket **sockp,
			      struct sockaddr_storage *destination)
{
	return -ENETUNREACH;
}
#endif

#endif
