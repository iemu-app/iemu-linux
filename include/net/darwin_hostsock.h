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
#else
static inline void darwin_hostsock_attach(struct socket *sock, int family,
					  int type, int protocol, int kern)
{
}
#endif

#endif
