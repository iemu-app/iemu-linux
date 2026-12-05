/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef UML_DARWIN_NETWORK_ABI_H
#define UML_DARWIN_NETWORK_ABI_H

#include <stdint.h>

/* The largest Ethernet frame the bridge carries.  It sizes the kernel's
 * receive buffer and each slot of the SLiRP provider's receive and transmit
 * rings, so the provider never holds a frame the kernel cannot take. */
#define DARWIN_UML_NET_FRAME_SIZE 2048

/*
 * Host sockets: a guest TCP or UDP socket whose data path is a Darwin socket.
 *
 * Every value crossing this bridge is neutral: neither Linux's nor Darwin's
 * constants, so each side translates its own. A function returns a
 * non-negative result or a negated Linux errno value. Host sockets never
 * block: an operation that would wait returns -EAGAIN (or -EINPROGRESS for a
 * connect), and the kernel arms a one-shot notification for the direction it
 * waits on. The notification descriptor is readable while events are pending;
 * darwin_uml_hsock_events() drains them.
 */
#define DARWIN_UML_HSOCK_INET 4
#define DARWIN_UML_HSOCK_INET6 6

#define DARWIN_UML_HSOCK_STREAM 1
#define DARWIN_UML_HSOCK_DGRAM 2
/* Echo datagrams, as Linux's ping sockets: ICMP for INET, ICMPv6 for INET6.
 * The socket's port is its echo identifier, which the host writes into
 * every request and matches every reply and error against. */
#define DARWIN_UML_HSOCK_ICMP 3

/* Readiness, for darwin_uml_hsock_poll(), _arm() and events. */
#define DARWIN_UML_HSOCK_READABLE 0x01u
#define DARWIN_UML_HSOCK_WRITABLE 0x02u
#define DARWIN_UML_HSOCK_ERROR 0x04u
/* Both directions are closed. */
#define DARWIN_UML_HSOCK_HANGUP 0x08u
/* The peer shut down its sending side. */
#define DARWIN_UML_HSOCK_READ_HANGUP 0x10u
/* An ICMP error waits for darwin_uml_hsock_receive_error(). */
#define DARWIN_UML_HSOCK_ERROR_QUEUED 0x20u

/* Message flags passed to send and receive. */
#define DARWIN_UML_HSOCK_MSG_PEEK 0x01u
#define DARWIN_UML_HSOCK_MSG_OOB 0x02u
#define DARWIN_UML_HSOCK_MSG_DONTROUTE 0x04u
/* Returned by receive: the datagram was longer than the buffer. */
#define DARWIN_UML_HSOCK_MSG_TRUNCATED 0x08u

/* Socket options. Every value is an int32_t except LINGER, which is
 * struct darwin_uml_hsock_linger. ERROR is read-only. */
#define DARWIN_UML_HSOCK_OPT_REUSEADDR 1
#define DARWIN_UML_HSOCK_OPT_REUSEPORT 2
#define DARWIN_UML_HSOCK_OPT_KEEPALIVE 3
#define DARWIN_UML_HSOCK_OPT_LINGER 4
#define DARWIN_UML_HSOCK_OPT_BROADCAST 5
#define DARWIN_UML_HSOCK_OPT_RCVBUF 6
#define DARWIN_UML_HSOCK_OPT_SNDBUF 7
#define DARWIN_UML_HSOCK_OPT_OOBINLINE 8
#define DARWIN_UML_HSOCK_OPT_ERROR 9
/* Queue the ICMP errors the socket's datagrams provoke (IP_RECVERR). */
#define DARWIN_UML_HSOCK_OPT_RECVERR 10
#define DARWIN_UML_HSOCK_OPT_TCP_NODELAY 20
#define DARWIN_UML_HSOCK_OPT_TCP_KEEPIDLE 21
#define DARWIN_UML_HSOCK_OPT_TCP_KEEPINTVL 22
#define DARWIN_UML_HSOCK_OPT_TCP_KEEPCNT 23
#define DARWIN_UML_HSOCK_OPT_TCP_MAXSEG 24
#define DARWIN_UML_HSOCK_OPT_TCP_CORK 25
#define DARWIN_UML_HSOCK_OPT_IP_TOS 40
#define DARWIN_UML_HSOCK_OPT_IP_TTL 41
#define DARWIN_UML_HSOCK_OPT_IP_MULTICAST_TTL 42
#define DARWIN_UML_HSOCK_OPT_IP_MULTICAST_LOOP 43
#define DARWIN_UML_HSOCK_OPT_IPV6_V6ONLY 60
#define DARWIN_UML_HSOCK_OPT_IPV6_TCLASS 61
#define DARWIN_UML_HSOCK_OPT_IPV6_UNICAST_HOPS 62
#define DARWIN_UML_HSOCK_OPT_IPV6_MULTICAST_HOPS 63
#define DARWIN_UML_HSOCK_OPT_IPV6_MULTICAST_LOOP 64

/* An IPv4 or IPv6 socket address. `family` is DARWIN_UML_HSOCK_INET or
 * _INET6, or 0 for none. `port` and `flowinfo` are in network byte order;
 * an IPv4 address fills the first four bytes of `address`. */
struct darwin_uml_hsock_address {
	uint16_t family;
	uint16_t port;
	uint32_t flowinfo;
	uint32_t scope_id;
	uint8_t address[16];
};

struct darwin_uml_hsock_linger {
	int32_t enabled;
	int32_t seconds;
};

struct darwin_uml_hsock_event {
	int32_t socket;
	uint32_t ready;
};

/* An ICMP error a datagram of the socket provoked. `error` is the Linux
 * errno it converts to; `info` is the next-hop MTU of a "fragmentation
 * needed" or "packet too big"; `offender` sent the error and `destination`
 * is the datagram's own. */
struct darwin_uml_hsock_error {
	int32_t error;
	uint8_t icmp6;
	uint8_t type;
	uint8_t code;
	uint8_t reserved;
	uint32_t info;
	struct darwin_uml_hsock_address offender;
	struct darwin_uml_hsock_address destination;
};

/*
 * The host's network, which a guest mirrors or reaches through a proxy
 * instead of joining a user network: a run offers one or the other, never
 * both, and its host sockets then carry the guest's traffic to every
 * address.
 *
 * A snapshot lists the host's interfaces, their addresses and its routes.
 * `primary` is the interface the system's path uses, its first physical one
 * (Wi-Fi, Ethernet or cellular) when a tunnel leads; 0 for none. The
 * notification descriptor is readable while a snapshot newer than the last
 * read exists.
 */
#define DARWIN_UML_HNET_NAME_SIZE 16

#define DARWIN_UML_HNET_KIND_OTHER 0
#define DARWIN_UML_HNET_KIND_WIFI 1
#define DARWIN_UML_HNET_KIND_ETHERNET 2
#define DARWIN_UML_HNET_KIND_CELLULAR 3
#define DARWIN_UML_HNET_KIND_LOOPBACK 4
#define DARWIN_UML_HNET_KIND_TUNNEL 5

/* Interface flags. */
#define DARWIN_UML_HNET_UP 0x01u
#define DARWIN_UML_HNET_RUNNING 0x02u
#define DARWIN_UML_HNET_POINTOPOINT 0x04u
#define DARWIN_UML_HNET_MULTICAST 0x08u
#define DARWIN_UML_HNET_BROADCAST 0x10u

/* Path flags. */
#define DARWIN_UML_HNET_PATH_SATISFIED 0x01u
/* Cellular or a personal hotspot, as the system judges it. */
#define DARWIN_UML_HNET_PATH_EXPENSIVE 0x02u
/* Low Data Mode. */
#define DARWIN_UML_HNET_PATH_CONSTRAINED 0x04u

/* Address flags. */
#define DARWIN_UML_HNET_ADDRESS_TEMPORARY 0x01u
#define DARWIN_UML_HNET_ADDRESS_DEPRECATED 0x02u

/* Route flags: `gateway` holds the next hop; without, the destination is on
 * the interface's link. */
#define DARWIN_UML_HNET_ROUTE_GATEWAY 0x01u

struct darwin_uml_hnet_interface {
	uint32_t index;
	uint32_t flags;
	uint32_t kind;
	uint32_t mtu;
	char name[DARWIN_UML_HNET_NAME_SIZE];
};

/* `family` is DARWIN_UML_HSOCK_INET or _INET6; an IPv4 address fills the
 * first four bytes. */
struct darwin_uml_hnet_address {
	uint32_t interface;
	uint16_t family;
	uint8_t prefix;
	uint8_t flags;
	uint8_t address[16];
};

struct darwin_uml_hnet_state {
	/* Rises with every snapshot that differs from the one before. */
	uint32_t generation;
	uint32_t primary;
	uint32_t path;
	/* The snapshot's sizes, which may exceed what the read returned. */
	uint32_t interfaces;
	uint32_t addresses;
	/* The primary's IPv4 router, or zero when the host does not say. */
	uint8_t gateway[4];
	/* The address the host's sockets answer DNS on, over UDP and TCP;
	 * zero for none. */
	uint8_t name_server[4];
	uint8_t name_server6[16];
	uint32_t routes;
};

/* A route of the host's own table: not one scoped to an interface, cloned
 * for a single destination, or a neighbour's. `family` is
 * DARWIN_UML_HSOCK_INET or _INET6; an IPv4 address fills the first four
 * bytes, and the destination has no bits beyond `prefix`. */
struct darwin_uml_hnet_route {
	uint32_t interface;
	uint16_t family;
	uint8_t prefix;
	uint8_t flags;
	uint8_t destination[16];
	uint8_t gateway[16];
};

#ifdef __cplusplus
extern "C" {
#endif

int darwin_uml_net_open(unsigned char mac[6], unsigned int *mtu);
int darwin_uml_net_irq_fd(void);
int darwin_uml_net_read(void *buffer, unsigned long capacity);
int darwin_uml_net_write(const void *buffer, unsigned long length);

/* The notification descriptor, or -ENODEV when the run mirrors no host
 * network. */
int darwin_uml_hnet_irq_fd(void);
/* Fills `state` and up to the capacities of the newest snapshot's
 * interfaces, addresses and routes, and makes the notification descriptor
 * unreadable until a newer one exists. Returns 0 or a negated errno. */
int darwin_uml_hnet_read(struct darwin_uml_hnet_state *state,
			 struct darwin_uml_hnet_interface *interfaces,
			 unsigned int interface_capacity,
			 struct darwin_uml_hnet_address *addresses,
			 unsigned int address_capacity,
			 struct darwin_uml_hnet_route *routes,
			 unsigned int route_capacity);

/* The notification descriptor, or a negated errno when the run has no host
 * sockets. */
int darwin_uml_hsock_irq_fd(void);
/* Moves up to `capacity` pending events into `events` and returns how many.
 * Events of one socket are merged; a socket may report readiness it has
 * since lost, so an event only says that the socket is worth trying again. */
int darwin_uml_hsock_events(struct darwin_uml_hsock_event *events,
			    unsigned int capacity);
/* Returns the new socket's identifier. */
int darwin_uml_hsock_open(int family, int type);
int darwin_uml_hsock_close(int socket);
int darwin_uml_hsock_bind(int socket,
			  const struct darwin_uml_hsock_address *address);
int darwin_uml_hsock_connect(int socket,
			     const struct darwin_uml_hsock_address *address);
int darwin_uml_hsock_listen(int socket, int backlog);
/* Returns the accepted connection's identifier and fills `peer`. */
int darwin_uml_hsock_accept(int socket, struct darwin_uml_hsock_address *peer);
/* Returns the bytes sent. `to` may be NULL. */
long darwin_uml_hsock_send(int socket, const void *buffer,
			   unsigned long length, unsigned int flags,
			   const struct darwin_uml_hsock_address *to);
/* Returns the bytes received, at most `capacity`. `from` may be NULL;
 * `flags_out` receives DARWIN_UML_HSOCK_MSG_TRUNCATED, and `length_out` the
 * datagram's whole length. */
long darwin_uml_hsock_receive(int socket, void *buffer, unsigned long capacity,
			      unsigned int flags,
			      struct darwin_uml_hsock_address *from,
			      unsigned int *flags_out,
			      unsigned long *length_out);
/* `how` is 0 (receive), 1 (send) or 2 (both). */
int darwin_uml_hsock_shutdown(int socket, int how);
/* The local address, or the peer's when `peer` is nonzero. */
int darwin_uml_hsock_name(int socket, int peer,
			  struct darwin_uml_hsock_address *address);
int darwin_uml_hsock_set_option(int socket, int option, const void *value,
				unsigned int length);
int darwin_uml_hsock_get_option(int socket, int option, void *value,
				unsigned int *length);
/* Moves the oldest queued ICMP error into `error` and up to `capacity` bytes
 * of the datagram it quotes, transport header first, into `buffer`. Returns
 * the bytes copied, or -EAGAIN when none is queued. */
long darwin_uml_hsock_receive_error(int socket,
				    struct darwin_uml_hsock_error *error,
				    void *buffer, unsigned long capacity);
/* The bytes waiting to be read: one datagram's length for UDP. */
int darwin_uml_hsock_pending(int socket);
/* The socket's present readiness. */
int darwin_uml_hsock_poll(int socket);
/* Queues one event for `socket` once any of `ready` holds; an armed
 * direction fires once. */
int darwin_uml_hsock_arm(int socket, unsigned int ready);

#ifdef __cplusplus
}
#endif

#endif
