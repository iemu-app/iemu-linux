/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _NET_DARWIN_HOSTSOCK_H
#define _NET_DARWIN_HOSTSOCK_H

struct socket;

#ifdef CONFIG_UML_DARWIN_HOST_SOCKETS
/*
 * Gives a new userspace TCP or UDP socket a Darwin host socket as its data
 * path when the run has host sockets.  Called once the protocol and the LSMs
 * have set the socket up; it leaves the socket as it is when it cannot.
 */
void darwin_hostsock_attach(struct socket *sock, int family, int type,
			    int protocol, int kern);

/*
 * A kernel user of host sockets (the proxy of darwin_hostnet_proxy.c) opens
 * them through the bridge itself and registers each one here: the host's
 * readiness events for the socket then call `event`, in interrupt context.
 * The client stays valid until an RCU grace period after unregistering.
 */
struct darwin_hostsock_client {
	void (*event)(struct darwin_hostsock_client *client, unsigned int ready);
};

/* Whether the run has host sockets at all. */
bool darwin_hostsock_running(void);
int darwin_hostsock_register(int id, struct darwin_hostsock_client *client);
void darwin_hostsock_unregister(int id);
#else
static inline void darwin_hostsock_attach(struct socket *sock, int family,
					  int type, int protocol, int kern)
{
}
#endif

#endif
