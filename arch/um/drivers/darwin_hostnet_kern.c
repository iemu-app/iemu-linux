// SPDX-License-Identifier: GPL-2.0
/*
 * Darwin host network: the guest's view of the host's interfaces.
 *
 * The bridge reports the host's interfaces, their addresses, its routes and
 * the interface its primary path uses (darwin_uml_hnet_*).  This file reads
 * each snapshot and hands it on: to the host's mirrors in host mode, and to
 * the proxy's hostnet0 in tproxy mode (darwin_hostnet_proxy.c).
 *
 * In host mode the guest's TCP, UDP and ping sockets are the host's
 * (darwin_hostsock_kern.c), so no frame needs to leave the guest; what it
 * needs are network devices that show the host's interfaces.  A hostmirror
 * device shows one: the host interface it was created for, found by its
 * host index so that the guest may rename the device, or whichever
 * interface the host's primary path uses ("primary"), which on an iPhone
 * moves between Wi-Fi and cellular.  When the shown interface changes, the
 * mirror's carrier drops for a while and its addresses switch.
 *
 * A mirror's addresses and routes are the host's: the driver sets them, and
 * a request that would change them succeeds and changes nothing
 * (darwin_hostnet_mirror(), asked by devinet, addrconf and the FIB).  A
 * mirror with fakedhcp on is an ordinary device instead, whose DHCP client
 * leases the shown interface's IPv4 address from the mirror itself
 * (darwin_hostnet_dhcp.c).  A mirror sends nothing.
 *
 * At boot, and whenever one appears, every host interface that is up, is
 * not loopback and has an address beyond link-local (which the host's own
 * service tunnels lack) gets an automatic mirror under its host name, unless
 * the guest already uses the name.  While a primary mirror exists, the
 * interface that is primary has no automatic mirror of its own, so the
 * guest sees each host address once.  A name that begins "ipsec" is never
 * mirrored: Linux's XFRM interfaces use the prefix, which Android's netd
 * deletes at its start, and an iPhone's carrier IPsec tunnels carry it.  An
 * automatic mirror goes away with its interface, unless the guest renamed
 * it or turned fakedhcp on; a mirror the guest deleted is not made again
 * until the guest adds one for that interface.  The rtnetlink kind is
 * "hostmirror" (include/uapi/linux/if_link.h); /sys/class/net/NAME/host and
 * fakedhcp read and set the same values.
 *
 * In host mode nothing can leave the guest, so a tun or WireGuard device,
 * whose packets would have nowhere to go, cannot be created.
 */

#include <linux/etherdevice.h>
#include <linux/if_arp.h>
#include <linux/inetdevice.h>
#include <linux/init.h>
#include <linux/interrupt.h>
#include <linux/netdevice.h>
#include <linux/rtnetlink.h>
#include <linux/skbuff.h>
#include <linux/slab.h>
#include <linux/workqueue.h>
#include <net/addrconf.h>
#include <net/darwin_hostnet.h>
#include <net/if_inet6.h>
#include <net/ip_fib.h>
#include <net/ip6_fib.h>
#include <net/ip6_route.h>
#include <net/rtnetlink.h>
#include <irq_kern.h>
#include "darwin_hostnet_internal.h"

static_assert(sizeof(struct darwin_uml_hnet_interface) == 32);
static_assert(sizeof(struct darwin_uml_hnet_address) == 24);
static_assert(sizeof(struct darwin_uml_hnet_state) == 48);
static_assert(sizeof(struct darwin_uml_hnet_route) == 40);

/* How long the carrier stays off when what a mirror shows changes: longer
 * than linkwatch takes to report it, so a DHCP client sees the loss. */
#define HOSTMIRROR_CARRIER_HOLD (2 * HZ)

/* The most addresses of each family one mirror carries. */
#define HOSTMIRROR_ADDRESSES 16

/* The host interfaces the guest deleted the mirror of. */
#define HOSTMIRROR_UNMIRRORED 32

DEFINE_MUTEX(hostnet_snapshot_lock);
struct hostnet_snapshot *hostnet_latest;

static struct work_struct hostnet_refresh_work;
static struct work_struct hostnet_reapply_work;
/* The driver itself is changing mirrors; RTNL. */
static bool hostmirror_applying;
static bool hostnet_mirrors_enabled __ro_after_init;
static bool hostnet_proxy_enabled __ro_after_init;

struct hostmirror {
	struct net_device *dev;
	/* hostmirror_list; RTNL. */
	struct list_head node;
	/* The host interface it was made for, or 0 when it follows the
	 * primary. */
	u32 host_index;
	char host_name[DARWIN_UML_HNET_NAME_SIZE];
	bool primary;
	bool automatic;
	bool fakedhcp;
	/* The guest deleted it. */
	bool deleted;
	/* What it shows now, and whether that interface is present. */
	u32 shown;
	bool shows_something;
	/* Whether the shown interface runs, and whether the carrier is held
	 * off; the carrier work reads both. */
	bool running;
	bool holding;
	struct delayed_work carrier;
	struct hostnet_fakedhcp dhcp;
	/* Its routes are to be installed again. */
	bool reinstall;
	/* The host routes installed on it. */
	unsigned int routes;
	struct darwin_uml_hnet_route *route;
};

/* Every mirror; RTNL. */
static LIST_HEAD(hostmirror_list);
static u32 hostmirror_unmirrored[HOSTMIRROR_UNMIRRORED];
static unsigned int hostmirror_unmirrored_count;

/* One mirror's addresses, gathered from the snapshot. */
struct hostmirror_addresses {
	__be32 inet[HOSTMIRROR_ADDRESSES];
	u8 inet_prefix[HOSTMIRROR_ADDRESSES];
	unsigned int inets;
	struct in6_addr inet6[HOSTMIRROR_ADDRESSES];
	u8 inet6_prefix[HOSTMIRROR_ADDRESSES];
	bool inet6_deprecated[HOSTMIRROR_ADDRESSES];
	unsigned int inet6s;
};

static const struct net_device_ops hostmirror_ops;
static struct rtnl_link_ops hostmirror_link_ops;

static struct hostmirror *hostmirror_of(const struct net_device *dev)
{
	return netdev_priv(dev);
}

bool darwin_hostnet_mirror(const struct net_device *dev)
{
	return dev->netdev_ops == &hostmirror_ops &&
	       !READ_ONCE(hostmirror_of(dev)->fakedhcp);
}

static bool hostnet_link_local6(const u8 *address)
{
	return address[0] == 0xfe && (address[1] & 0xc0) == 0x80;
}

/* Whether a host interface gets an automatic mirror. */
static bool hostmirror_eligible(const struct hostnet_snapshot *snapshot,
				const struct darwin_uml_hnet_interface *i)
{
	return (i->flags & DARWIN_UML_HNET_UP) &&
	       i->kind != DARWIN_UML_HNET_KIND_LOOPBACK && i->index != 0 &&
	       strnlen(i->name, sizeof(i->name)) < sizeof(i->name) &&
	       dev_valid_name(i->name) && strncmp(i->name, "ipsec", 5) &&
	       hostnet_routable(snapshot, i->index);
}

static bool hostmirror_unmirrored_has(u32 index)
{
	unsigned int i;

	for (i = 0; i < hostmirror_unmirrored_count; i++)
		if (hostmirror_unmirrored[i] == index)
			return true;
	return false;
}

static void hostmirror_unmirrored_drop(u32 index)
{
	unsigned int i;

	for (i = 0; i < hostmirror_unmirrored_count; i++)
		if (hostmirror_unmirrored[i] == index) {
			hostmirror_unmirrored[i] =
				hostmirror_unmirrored[--hostmirror_unmirrored_count];
			return;
		}
}

static bool hostmirror_maps(u32 index)
{
	struct hostmirror *m;

	list_for_each_entry(m, &hostmirror_list, node)
		if (!m->primary && m->host_index == index)
			return true;
	return false;
}

static void hostmirror_carrier_work(struct work_struct *work)
{
	struct hostmirror *m = container_of(work, struct hostmirror,
					    carrier.work);

	WRITE_ONCE(m->holding, false);
	if (READ_ONCE(m->running))
		netif_carrier_on(m->dev);
}

static void hostmirror_hold_carrier(struct hostmirror *m)
{
	WRITE_ONCE(m->holding, true);
	netif_carrier_off(m->dev);
	mod_delayed_work(system_wq, &m->carrier, HOSTMIRROR_CARRIER_HOLD);
}

static bool hostmirror_route_usable(const struct darwin_uml_hnet_route *r)
{
	if (r->family == DARWIN_UML_HNET_INET)
		return r->prefix <= 32 && r->destination[0] < 224 &&
		       !(r->destination[0] == 169 && r->destination[1] == 254 &&
			 r->prefix >= 16) &&
		       r->destination[0] != 127;
	return r->family == DARWIN_UML_HNET_INET6 && r->prefix <= 128 &&
	       r->destination[0] != 0xff &&
	       !(hostnet_link_local6(r->destination) && r->prefix >= 10) &&
	       !(r->prefix == 128 &&
		 ipv6_addr_loopback((const struct in6_addr *)r->destination));
}

static int hostmirror_route4(struct net_device *dev,
			     const struct darwin_uml_hnet_route *r, bool add)
{
	struct net *net = dev_net(dev);
	struct fib_config cfg = {
		.fc_dst_len = r->prefix,
		.fc_protocol = RTPROT_KERNEL,
		.fc_type = RTN_UNICAST,
		.fc_table = RT_TABLE_MAIN,
		.fc_oif = dev->ifindex,
		.fc_nlinfo.nl_net = net,
	};
	struct fib_table *table;

	memcpy(&cfg.fc_dst, r->destination, 4);
	cfg.fc_dst &= inet_make_mask(r->prefix);
	if (r->flags & DARWIN_UML_HNET_ROUTE_GATEWAY) {
		memcpy(&cfg.fc_gw4, r->gateway, 4);
		cfg.fc_gw_family = AF_INET;
		cfg.fc_flags = RTNH_F_ONLINK;
		cfg.fc_scope = RT_SCOPE_UNIVERSE;
	} else {
		cfg.fc_scope = RT_SCOPE_LINK;
	}
	if (add) {
		cfg.fc_nlflags = NLM_F_CREATE | NLM_F_APPEND;
		table = fib_new_table(net, RT_TABLE_MAIN);
		return table ? fib_table_insert(net, table, &cfg, NULL) :
			-ENOBUFS;
	}
	cfg.fc_scope = RT_SCOPE_NOWHERE;
	table = fib_get_table(net, RT_TABLE_MAIN);
	return table ? fib_table_delete(net, table, &cfg, NULL) : -ESRCH;
}

static int hostmirror_route6(struct net_device *dev,
			     const struct darwin_uml_hnet_route *r, bool add)
{
#if IS_ENABLED(CONFIG_IPV6)
	struct fib6_config cfg = {
		.fc_table = RT6_TABLE_MAIN,
		.fc_metric = IP6_RT_PRIO_USER,
		.fc_ifindex = dev->ifindex,
		.fc_dst_len = r->prefix,
		.fc_flags = RTF_UP,
		.fc_protocol = RTPROT_KERNEL,
		.fc_type = RTN_UNICAST,
		.fc_nlinfo.nl_net = dev_net(dev),
	};

	memcpy(&cfg.fc_dst, r->destination, 16);
	ipv6_addr_prefix(&cfg.fc_dst, &cfg.fc_dst, r->prefix);
	if (r->flags & DARWIN_UML_HNET_ROUTE_GATEWAY) {
		memcpy(&cfg.fc_gateway, r->gateway, 16);
		cfg.fc_flags |= RTF_GATEWAY | RTNH_F_ONLINK;
	}
	return add ? ip6_route_add(&cfg, GFP_KERNEL, NULL) :
		darwin_hostnet_route6_del(&cfg);
#else
	return -EAFNOSUPPORT;
#endif
}

static int hostmirror_route(struct net_device *dev,
			    const struct darwin_uml_hnet_route *r, bool add)
{
	return r->family == DARWIN_UML_HNET_INET ?
		hostmirror_route4(dev, r, add) : hostmirror_route6(dev, r, add);
}

static bool hostmirror_same_route(const struct darwin_uml_hnet_route *a,
				  const struct darwin_uml_hnet_route *b)
{
	return a->family == b->family && a->prefix == b->prefix &&
	       a->flags == b->flags &&
	       !memcmp(a->destination, b->destination, 16) &&
	       !memcmp(a->gateway, b->gateway, 16);
}

/* Makes the mirror's routes those of the host interface it shows; none
 * with `index` 0.  `again` installs every one again. */
static void hostmirror_set_routes(struct hostmirror *m,
				  const struct hostnet_snapshot *snapshot,
				  u32 index, bool again)
{
	struct darwin_uml_hnet_route *wanted;
	unsigned int count = 0;
	unsigned int installed = 0;
	unsigned int i, k;

	wanted = kcalloc(HOSTNET_ROUTES, sizeof(*wanted), GFP_KERNEL);
	if (!wanted)
		return;
	for (i = 0; index && snapshot && i < snapshot->routes; i++) {
		const struct darwin_uml_hnet_route *r = &snapshot->route[i];
		bool known = false;

		if (r->interface != index || !hostmirror_route_usable(r))
			continue;
		for (k = 0; k < count; k++)
			known |= hostmirror_same_route(&wanted[k], r);
		if (!known)
			wanted[count++] = *r;
	}
	for (i = 0; i < m->routes; i++) {
		bool kept = false;

		for (k = 0; k < count; k++)
			kept |= hostmirror_same_route(&m->route[i], &wanted[k]);
		if (!kept)
			hostmirror_route(m->dev, &m->route[i], false);
	}
	/* `wanted` becomes the list of routes in place. */
	for (k = 0; k < count; k++) {
		bool present = false;
		int error = 0;

		for (i = 0; !again && i < m->routes; i++)
			present |= hostmirror_same_route(&m->route[i], &wanted[k]);
		if (!present)
			error = hostmirror_route(m->dev, &wanted[k], true);
		if (error && error != -EEXIST) {
			netdev_dbg(m->dev, "cannot mirror a host route (%d)\n",
				   error);
			continue;
		}
		wanted[installed++] = wanted[k];
	}
	kfree(m->route);
	m->route = installed ? kmemdup(wanted, installed * sizeof(*wanted),
				       GFP_KERNEL) : NULL;
	m->routes = m->route ? installed : 0;
	kfree(wanted);
}

/* Makes the mirror's addresses those of the host interface it shows. */
static void hostmirror_set_addresses(struct hostmirror *m,
				     const struct hostnet_snapshot *snapshot,
				     u32 index)
{
	struct hostmirror_addresses *wanted;
	unsigned int i;

	wanted = kzalloc(sizeof(*wanted), GFP_KERNEL);
	if (!wanted)
		return;
	for (i = 0; index && snapshot && i < snapshot->addresses; i++) {
		const struct darwin_uml_hnet_address *a = &snapshot->address[i];

		if (a->interface != index)
			continue;
		if (a->family == DARWIN_UML_HNET_INET &&
		    wanted->inets < HOSTMIRROR_ADDRESSES) {
			memcpy(&wanted->inet[wanted->inets], a->address, 4);
			wanted->inet_prefix[wanted->inets++] = a->prefix;
		} else if (a->family == DARWIN_UML_HNET_INET6 &&
			   wanted->inet6s < HOSTMIRROR_ADDRESSES) {
			memcpy(&wanted->inet6[wanted->inet6s], a->address, 16);
			wanted->inet6_prefix[wanted->inet6s] = a->prefix;
			wanted->inet6_deprecated[wanted->inet6s++] =
				a->flags & DARWIN_UML_HNET_ADDRESS_DEPRECATED;
		}
	}
	devinet_mirror_set(m->dev, wanted->inet, wanted->inet_prefix,
			   wanted->inets);
#if IS_ENABLED(CONFIG_IPV6)
	addrconf_mirror_set(m->dev, wanted->inet6, wanted->inet6_prefix,
			    wanted->inet6_deprecated, wanted->inet6s);
#endif
	kfree(wanted);
}

/* Lets the guest's own stack own the device's IPv6, or gives it back to
 * the host. */
static void hostmirror_set_ipv6(struct hostmirror *m)
{
#if IS_ENABLED(CONFIG_IPV6)
	struct inet6_dev *idev = __in6_dev_get(m->dev);

	if (m->fakedhcp) {
		m->dev->priv_flags &= ~IFF_NO_ADDRCONF;
		return;
	}
	m->dev->priv_flags |= IFF_NO_ADDRCONF;
	/* The host decides a read-only mirror's IPv6, not the guest's
	 * default. */
	if (idev)
		WRITE_ONCE(idev->cnf.disable_ipv6, 0);
#endif
}

/* Shows the snapshot on one mirror; `again` reinstalls its routes. RTNL. */
static void hostmirror_apply(struct hostmirror *m,
			     const struct hostnet_snapshot *snapshot,
			     bool again)
{
	const struct darwin_uml_hnet_interface *i = NULL;
	u32 shown = 0;
	bool hold = false;
	unsigned int mtu;

	hostmirror_applying = true;
	again |= m->reinstall;
	m->reinstall = false;
	if (snapshot) {
		shown = m->primary ? snapshot->state.primary : m->host_index;
		i = shown ? hostnet_interface(snapshot, shown) : NULL;
	}
	/* The primary moved to another interface; a host without one keeps
	 * what it showed. */
	if (m->primary && m->shows_something && shown && shown != m->shown)
		hold = true;
	m->shown = shown;
	m->shows_something = i != NULL;

	mtu = i ? clamp_t(unsigned int, i->mtu, 68, 65535) : 0;
	if (i && i->mtu && !m->fakedhcp && m->dev->mtu != mtu)
		dev_set_mtu(m->dev, mtu);
	if (m->automatic && !(m->dev->flags & IFF_UP))
		dev_change_flags(m->dev, m->dev->flags | IFF_UP, NULL);

	if (!m->fakedhcp) {
		hostmirror_set_addresses(m, snapshot, i ? shown : 0);
		hostmirror_set_routes(m, snapshot, i ? shown : 0, again);
	} else if (snapshot && (!m->dhcp.leased ||
				(snapshot->state.path &
				 DARWIN_UML_HNET_PATH_SATISFIED))) {
		struct hostnet_lease lease;

		/* While the host has no network the lease stays, so a path
		 * that drops and comes back as it was costs no reconnect. */
		hostnet_compute_lease(snapshot, shown, &lease);
		if (hostnet_fakedhcp_set(&m->dhcp, &lease)) {
			netdev_info(m->dev, "the host's lease is now %pI4/%pI4\n",
				    &lease.address, &lease.netmask);
			hold = true;
		}
	}
	/* A leased primary keeps its carrier while the host has no network,
	 * so a path that drops and comes back costs the guest no reconnect. */
	if (m->fakedhcp && m->primary)
		WRITE_ONCE(m->running, m->dhcp.leased);
	else
		WRITE_ONCE(m->running, i && (i->flags & DARWIN_UML_HNET_UP) &&
			   ((i->flags & DARWIN_UML_HNET_RUNNING) || m->fakedhcp));
	if (hold)
		hostmirror_hold_carrier(m);
	else if (READ_ONCE(m->running) && !READ_ONCE(m->holding))
		netif_carrier_on(m->dev);
	else if (!READ_ONCE(m->running))
		netif_carrier_off(m->dev);
	hostmirror_applying = false;
}

static void hostmirror_set_fakedhcp(struct hostmirror *m, bool on)
{
	unsigned int flags = m->dev->flags;

	if (m->fakedhcp == on)
		return;
	if (on) {
		/* The guest's own addresses replace the host's. */
		hostmirror_set_addresses(m, NULL, 0);
		hostmirror_set_routes(m, NULL, 0, false);
		WRITE_ONCE(m->fakedhcp, true);
		flags &= ~IFF_NOARP;
	} else {
		WRITE_ONCE(m->fakedhcp, false);
		m->dhcp.leased = false;
		flags |= IFF_NOARP;
	}
	hostmirror_set_ipv6(m);
	if (flags != m->dev->flags)
		dev_change_flags(m->dev, flags, NULL);
	mutex_lock(&hostnet_snapshot_lock);
	hostmirror_apply(m, hostnet_latest, false);
	mutex_unlock(&hostnet_snapshot_lock);
	/* A DHCP client starts again. */
	if (on)
		hostmirror_hold_carrier(m);
}

static netdev_tx_t hostmirror_transmit(struct sk_buff *skb,
				       struct net_device *dev)
{
	struct hostmirror *m = hostmirror_of(dev);

	DEV_STATS_INC(dev, tx_packets);
	DEV_STATS_ADD(dev, tx_bytes, skb->len);
	if (!READ_ONCE(m->fakedhcp) ||
	    !hostnet_fakedhcp_answer(&m->dhcp, dev, skb))
		DEV_STATS_INC(dev, tx_dropped);
	dev_kfree_skb(skb);
	return NETDEV_TX_OK;
}

static void hostmirror_uninit(struct net_device *dev)
{
	struct hostmirror *m = hostmirror_of(dev);

	cancel_delayed_work_sync(&m->carrier);
	if (!list_empty(&m->node)) {
		list_del_init(&m->node);
		/* The interface stays unmirrored until the guest adds a
		 * mirror for it again. */
		if (m->deleted && !m->primary &&
		    !hostmirror_maps(m->host_index) &&
		    !hostmirror_unmirrored_has(m->host_index) &&
		    hostmirror_unmirrored_count < HOSTMIRROR_UNMIRRORED)
			hostmirror_unmirrored[hostmirror_unmirrored_count++] =
				m->host_index;
		/* The primary gets its automatic mirror back. */
		if (m->primary)
			schedule_work(&hostnet_refresh_work);
	}
	kfree(m->route);
	m->route = NULL;
	m->routes = 0;
}

static const struct net_device_ops hostmirror_ops = {
	.ndo_uninit = hostmirror_uninit,
	.ndo_start_xmit = hostmirror_transmit,
	.ndo_set_mac_address = eth_mac_addr,
	.ndo_validate_addr = eth_validate_addr,
};

/* Finds the host interface a name means; "primary" is index 0. */
static int hostmirror_resolve(const char *name, u32 *index, char *host_name,
			      struct netlink_ext_ack *extack)
{
	unsigned int i;
	int error = -ENODEV;

	memset(host_name, 0, DARWIN_UML_HNET_NAME_SIZE);
	if (!strcmp(name, "primary")) {
		*index = 0;
		return 0;
	}
	mutex_lock(&hostnet_snapshot_lock);
	for (i = 0; hostnet_latest && i < hostnet_latest->interfaces; i++) {
		const struct darwin_uml_hnet_interface *f =
			&hostnet_latest->interface[i];

		if (!strncmp(f->name, name, sizeof(f->name)) && f->index) {
			*index = f->index;
			strscpy(host_name, f->name, DARWIN_UML_HNET_NAME_SIZE);
			error = 0;
			break;
		}
	}
	mutex_unlock(&hostnet_snapshot_lock);
	if (error)
		NL_SET_ERR_MSG(extack, "the host has no interface of that name");
	return error;
}

static void hostmirror_point(struct hostmirror *m, u32 index,
			     const char *host_name)
{
	if (m->primary != (index == 0))
		schedule_work(&hostnet_refresh_work);
	m->primary = index == 0;
	m->host_index = index;
	m->automatic = false;
	memcpy(m->host_name, host_name, DARWIN_UML_HNET_NAME_SIZE);
	if (index)
		hostmirror_unmirrored_drop(index);
	mutex_lock(&hostnet_snapshot_lock);
	hostmirror_apply(m, hostnet_latest, true);
	mutex_unlock(&hostnet_snapshot_lock);
}

static ssize_t host_show(struct device *d, struct device_attribute *attr,
			 char *buffer)
{
	struct hostmirror *m = hostmirror_of(to_net_dev(d));

	return sysfs_emit(buffer, "%s\n",
			  m->primary ? "primary" : m->host_name);
}

static ssize_t host_store(struct device *d, struct device_attribute *attr,
			  const char *buffer, size_t length)
{
	struct hostmirror *m = hostmirror_of(to_net_dev(d));
	char name[DARWIN_UML_HNET_NAME_SIZE];
	char host_name[DARWIN_UML_HNET_NAME_SIZE];
	u32 index;
	int error;

	if (!capable(CAP_NET_ADMIN))
		return -EPERM;
	if (strscpy(name, buffer, sizeof(name)) < 0)
		return -EINVAL;
	strim(name);
	if (!rtnl_trylock())
		return restart_syscall();
	error = hostmirror_resolve(strim(name), &index, host_name, NULL);
	if (!error)
		hostmirror_point(m, index, host_name);
	rtnl_unlock();
	return error ? error : length;
}

static ssize_t fakedhcp_show(struct device *d, struct device_attribute *attr,
			     char *buffer)
{
	return sysfs_emit(buffer, "%d\n",
			  READ_ONCE(hostmirror_of(to_net_dev(d))->fakedhcp));
}

static ssize_t fakedhcp_store(struct device *d, struct device_attribute *attr,
			      const char *buffer, size_t length)
{
	struct hostmirror *m = hostmirror_of(to_net_dev(d));
	bool on;
	int error;

	if (!capable(CAP_NET_ADMIN))
		return -EPERM;
	error = kstrtobool(buffer, &on);
	if (error)
		return error;
	if (!rtnl_trylock())
		return restart_syscall();
	hostmirror_set_fakedhcp(m, on);
	rtnl_unlock();
	return length;
}

static DEVICE_ATTR_RW(host);
static DEVICE_ATTR_RW(fakedhcp);

static struct attribute *hostmirror_attributes[] = {
	&dev_attr_host.attr,
	&dev_attr_fakedhcp.attr,
	NULL,
};

static const struct attribute_group hostmirror_group = {
	.attrs = hostmirror_attributes,
};

static void hostmirror_setup(struct net_device *dev)
{
	struct hostmirror *m = netdev_priv(dev);

	ether_setup(dev);
	dev->netdev_ops = &hostmirror_ops;
	dev->rtnl_link_ops = &hostmirror_link_ops;
	dev->flags |= IFF_NOARP;
	dev->priv_flags |= IFF_NO_QUEUE | IFF_NO_ADDRCONF |
			   IFF_LIVE_ADDR_CHANGE;
	dev->min_mtu = 68;
	dev->max_mtu = 65535;
	dev->needs_free_netdev = true;
	dev->sysfs_groups[0] = &hostmirror_group;
	eth_hw_addr_random(dev);
	m->dev = dev;
	INIT_LIST_HEAD(&m->node);
	INIT_DELAYED_WORK(&m->carrier, hostmirror_carrier_work);
	hostnet_fakedhcp_init(&m->dhcp, false);
}

static const struct nla_policy hostmirror_policy[IFLA_HOSTMIRROR_MAX + 1] = {
	[IFLA_HOSTMIRROR_HOST] = { .type = NLA_NUL_STRING,
				   .len = DARWIN_UML_HNET_NAME_SIZE - 1 },
	[IFLA_HOSTMIRROR_FAKEDHCP] = { .type = NLA_U8 },
};

static int hostmirror_newlink(struct net_device *dev,
			      struct rtnl_newlink_params *params,
			      struct netlink_ext_ack *extack)
{
	struct hostmirror *m = hostmirror_of(dev);
	struct nlattr **data = params->data;
	char host_name[DARWIN_UML_HNET_NAME_SIZE];
	const char *name = "primary";
	u32 index;
	int error;

	if (!hostnet_mirrors_enabled) {
		NL_SET_ERR_MSG(extack, "host mirrors need the host network mode");
		return -EOPNOTSUPP;
	}
	if (data && data[IFLA_HOSTMIRROR_HOST])
		name = nla_data(data[IFLA_HOSTMIRROR_HOST]);
	error = hostmirror_resolve(name, &index, host_name, extack);
	if (error)
		return error;
	m->fakedhcp = data && data[IFLA_HOSTMIRROR_FAKEDHCP] &&
		      nla_get_u8(data[IFLA_HOSTMIRROR_FAKEDHCP]);
	if (m->fakedhcp) {
		dev->flags &= ~IFF_NOARP;
		dev->priv_flags &= ~IFF_NO_ADDRCONF;
	}
	error = register_netdevice(dev);
	if (error)
		return error;
	list_add_tail(&m->node, &hostmirror_list);
	hostmirror_set_ipv6(m);
	hostmirror_point(m, index, host_name);
	/* The automatic mirror of the primary goes. */
	if (m->primary)
		schedule_work(&hostnet_refresh_work);
	return 0;
}

static int hostmirror_changelink(struct net_device *dev, struct nlattr *tb[],
				 struct nlattr *data[],
				 struct netlink_ext_ack *extack)
{
	struct hostmirror *m = hostmirror_of(dev);

	if (data && data[IFLA_HOSTMIRROR_HOST]) {
		char host_name[DARWIN_UML_HNET_NAME_SIZE];
		u32 index;
		int error = hostmirror_resolve(
			nla_data(data[IFLA_HOSTMIRROR_HOST]), &index,
			host_name, extack);

		if (error)
			return error;
		hostmirror_point(m, index, host_name);
	}
	if (data && data[IFLA_HOSTMIRROR_FAKEDHCP])
		hostmirror_set_fakedhcp(m,
			nla_get_u8(data[IFLA_HOSTMIRROR_FAKEDHCP]));
	return 0;
}

static void hostmirror_dellink(struct net_device *dev, struct list_head *head)
{
	hostmirror_of(dev)->deleted = true;
	unregister_netdevice_queue(dev, head);
}

static size_t hostmirror_get_size(const struct net_device *dev)
{
	return nla_total_size(DARWIN_UML_HNET_NAME_SIZE) + nla_total_size(1);
}

static int hostmirror_fill_info(struct sk_buff *skb,
				const struct net_device *dev)
{
	const struct hostmirror *m = hostmirror_of(dev);

	if (nla_put_string(skb, IFLA_HOSTMIRROR_HOST,
			   m->primary ? "primary" : m->host_name) ||
	    nla_put_u8(skb, IFLA_HOSTMIRROR_FAKEDHCP, READ_ONCE(m->fakedhcp)))
		return -EMSGSIZE;
	return 0;
}

static struct rtnl_link_ops hostmirror_link_ops = {
	.kind = "hostmirror",
	.priv_size = sizeof(struct hostmirror),
	.setup = hostmirror_setup,
	.maxtype = IFLA_HOSTMIRROR_MAX,
	.policy = hostmirror_policy,
	.newlink = hostmirror_newlink,
	.changelink = hostmirror_changelink,
	.dellink = hostmirror_dellink,
	.get_size = hostmirror_get_size,
	.fill_info = hostmirror_fill_info,
};

static void hostmirror_create(const struct darwin_uml_hnet_interface *i)
{
	struct net_device *dev;
	struct hostmirror *m;

	/* A name the guest already uses stays the guest's. */
	if (__dev_get_by_name(&init_net, i->name))
		return;
	dev = alloc_netdev(sizeof(struct hostmirror), i->name,
			   NET_NAME_PREDICTABLE, hostmirror_setup);
	if (!dev)
		return;
	m = hostmirror_of(dev);
	m->host_index = i->index;
	m->automatic = true;
	memcpy(m->host_name, i->name, sizeof(m->host_name));
	if (register_netdevice(dev)) {
		free_netdev(dev);
		return;
	}
	list_add_tail(&m->node, &hostmirror_list);
	hostmirror_set_ipv6(m);
}

/* Whether the interface `index` gets an automatic mirror: it is eligible
 * and no primary mirror shows it. */
static bool hostmirror_wanted(const struct hostnet_snapshot *snapshot,
			      const struct darwin_uml_hnet_interface *i,
			      bool primary_mirrored)
{
	return i && hostmirror_eligible(snapshot, i) &&
	       !(primary_mirrored && i->index == snapshot->state.primary);
}

/* Makes the mirrors those of the snapshot's interfaces. RTNL. */
static void hostmirror_sync(const struct hostnet_snapshot *snapshot)
{
	struct hostmirror *m, *next;
	bool primary_mirrored = false;
	unsigned int index;

	list_for_each_entry(m, &hostmirror_list, node)
		primary_mirrored |= m->primary;
	list_for_each_entry_safe(m, next, &hostmirror_list, node) {
		/* One the guest renamed or turned fakedhcp on is its own. */
		if (!m->automatic || m->fakedhcp ||
		    strcmp(m->dev->name, m->host_name))
			continue;
		if (!hostmirror_wanted(snapshot,
				       hostnet_interface(snapshot, m->host_index),
				       primary_mirrored))
			unregister_netdevice(m->dev);
	}
	for (index = 0; index < snapshot->interfaces; index++) {
		const struct darwin_uml_hnet_interface *i =
			&snapshot->interface[index];

		if (hostmirror_wanted(snapshot, i, primary_mirrored) &&
		    !hostmirror_maps(i->index) &&
		    !hostmirror_unmirrored_has(i->index))
			hostmirror_create(i);
	}
	list_for_each_entry(m, &hostmirror_list, node)
		hostmirror_apply(m, snapshot, false);
}

static int hostmirror_device_event(struct notifier_block *block,
				   unsigned long event, void *pointer)
{
	struct net_device *dev = netdev_notifier_info_to_dev(pointer);
	const char *kind;

	if (event == NETDEV_REGISTER && dev->rtnl_link_ops) {
		kind = dev->rtnl_link_ops->kind;
		if (!strcmp(kind, "tun") || !strcmp(kind, "wireguard")) {
			pr_notice_ratelimited("Darwin host network: no %s device "
					      "in host mode: nothing leaves the "
					      "guest\n", kind);
			return notifier_from_errno(-EOPNOTSUPP);
		}
	}
	/* A mirror the guest brought down lost its routes; bringing it up
	 * puts them back. */
	if (event == NETDEV_UP && darwin_hostnet_mirror(dev) &&
	    !hostmirror_applying) {
		hostmirror_of(dev)->reinstall = true;
		schedule_work(&hostnet_reapply_work);
	}
	return NOTIFY_DONE;
}

static struct notifier_block hostmirror_notifier = {
	.notifier_call = hostmirror_device_event,
};

static struct hostnet_snapshot *hostnet_read(void)
{
	struct hostnet_snapshot *snapshot;
	int result;

	snapshot = kvzalloc(sizeof(*snapshot), GFP_KERNEL);
	if (!snapshot)
		return NULL;
	result = darwin_uml_hnet_read(&snapshot->state, snapshot->interface,
				      HOSTNET_INTERFACES, snapshot->address,
				      HOSTNET_ADDRESSES, snapshot->route,
				      HOSTNET_ROUTES);
	if (result < 0) {
		pr_warn("Darwin host network: cannot read the host's network "
			"(%d)\n", result);
		kvfree(snapshot);
		return NULL;
	}
	snapshot->interfaces = min_t(u32, snapshot->state.interfaces,
				     HOSTNET_INTERFACES);
	snapshot->addresses = min_t(u32, snapshot->state.addresses,
				    HOSTNET_ADDRESSES);
	snapshot->routes = min_t(u32, snapshot->state.routes, HOSTNET_ROUTES);
	return snapshot;
}

static void hostnet_refresh(struct work_struct *work)
{
	struct hostnet_snapshot *snapshot = hostnet_read();
	struct hostnet_snapshot *old;

	if (!snapshot)
		return;
	rtnl_lock();
	mutex_lock(&hostnet_snapshot_lock);
	old = hostnet_latest;
	hostnet_latest = snapshot;
	if (hostnet_mirrors_enabled)
		hostmirror_sync(snapshot);
	mutex_unlock(&hostnet_snapshot_lock);
	rtnl_unlock();
	if (hostnet_proxy_enabled)
		hostnet_proxy_refresh(snapshot);
	kvfree(old);
}

static void hostnet_reapply(struct work_struct *work)
{
	struct hostmirror *m;

	rtnl_lock();
	mutex_lock(&hostnet_snapshot_lock);
	list_for_each_entry(m, &hostmirror_list, node)
		if (m->reinstall)
			hostmirror_apply(m, hostnet_latest, true);
	mutex_unlock(&hostnet_snapshot_lock);
	rtnl_unlock();
}

static irqreturn_t hostnet_interrupt(int irq, void *data)
{
	struct darwin_uml_hnet_state state;

	/* The descriptor is level triggered: reading the state with no room
	 * for the lists quiets it, and the work reads the whole snapshot. */
	darwin_uml_hnet_read(&state, NULL, 0, NULL, 0, NULL, 0);
	schedule_work(&hostnet_refresh_work);
	return IRQ_HANDLED;
}

static int __init darwin_hostnet_init(void)
{
	enum darwin_net_mode mode = darwin_net_mode();
	int descriptor;
	int irq;
	int error;

	error = rtnl_link_register(&hostmirror_link_ops);
	if (error)
		return error;
	if (mode == DARWIN_NET_MODE_NULL)
		return 0;
	descriptor = darwin_uml_hnet_irq_fd();
	if (descriptor < 0) {
		if (mode != DARWIN_NET_MODE_UNSET)
			pr_warn("Darwin host network: the host offers none "
				"(%d)\n", descriptor);
		return 0;
	}
	INIT_WORK(&hostnet_refresh_work, hostnet_refresh);
	INIT_WORK(&hostnet_reapply_work, hostnet_reapply);
	hostnet_latest = hostnet_read();
	if (mode == DARWIN_NET_MODE_TPROXY) {
		error = hostnet_proxy_init(hostnet_latest);
		if (error) {
			pr_warn("Darwin host network: no proxy (%d)\n", error);
			return 0;
		}
		hostnet_proxy_enabled = true;
	} else {
		hostnet_mirrors_enabled = true;
		register_netdevice_notifier(&hostmirror_notifier);
		if (hostnet_latest) {
			rtnl_lock();
			mutex_lock(&hostnet_snapshot_lock);
			hostmirror_sync(hostnet_latest);
			mutex_unlock(&hostnet_snapshot_lock);
			rtnl_unlock();
		}
	}
	irq = um_request_irq(UM_IRQ_ALLOC, descriptor, IRQ_READ,
			     hostnet_interrupt, 0, "darwin-hostnet", NULL);
	if (irq < 0)
		pr_warn("Darwin host network: no interrupt (%d): the network "
			"stays as it was at boot\n", irq);
	pr_info("Darwin host network: %s\n", hostnet_proxy_enabled ?
		"hostnet0 reaches the host through a proxy" :
		"the host's interfaces are mirrored");
	return 0;
}
late_initcall(darwin_hostnet_init);
