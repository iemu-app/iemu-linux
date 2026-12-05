/* SPDX-License-Identifier: GPL-2.0 */
#ifndef __DARWIN_HOSTSOCK_INTERNAL_H
#define __DARWIN_HOSTSOCK_INTERNAL_H

#include <linux/types.h>

struct sock;
struct darwin_uml_hsock_address;

/*
 * Runs the guest's firewall over a packet that stands for traffic of `sk`'s
 * host socket (darwin_hostsock_filter.c): outgoing from `local` to
 * `remote`, or incoming the other way.  `first` (a connection, or a peer
 * the socket has not met) runs the netfilter hooks too; every call runs the
 * socket's cgroup skb programs over `payload` bytes.  `protocol` is
 * IPPROTO_TCP, _UDP or _ICMP; `tcp_flags` the TCP flags, or for ICMP
 * nonzero for a reply.  A family-0 `local` is the one routing picks.
 * Returns 0 to let the traffic pass or -EPERM.
 */
int darwin_hostsock_filter(struct sock *sk, bool out, bool first, u8 protocol,
			   u8 tcp_flags,
			   const struct darwin_uml_hsock_address *local,
			   const struct darwin_uml_hsock_address *remote,
			   unsigned int payload);

#endif
