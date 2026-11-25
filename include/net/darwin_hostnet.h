/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _NET_DARWIN_HOSTNET_H
#define _NET_DARWIN_HOSTNET_H

#include <linux/netdevice.h>
#include <linux/in6.h>

/*
 * A device that mirrors an interface of the Darwin host
 * (arch/um/drivers/darwin_hostnet_kern.c): its addresses are the host's,
 * which only the driver sets, and a request that would change them
 * succeeds and changes nothing.
 */
#if IS_ENABLED(CONFIG_UML_DARWIN_HOST_NETWORK)
bool darwin_hostnet_mirror(const struct net_device *dev);
/* Make the device's IPv4 or IPv6 addresses exactly these. RTNL held. */
int devinet_mirror_set(struct net_device *dev, const __be32 *addresses,
		       const u8 *prefixes, unsigned int count);
int addrconf_mirror_set(struct net_device *dev,
			const struct in6_addr *addresses, const u8 *prefixes,
			const bool *deprecated, unsigned int count);
#else
static inline bool darwin_hostnet_mirror(const struct net_device *dev)
{
	return false;
}
#endif

#endif
