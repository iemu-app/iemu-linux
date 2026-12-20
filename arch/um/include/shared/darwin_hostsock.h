/* SPDX-License-Identifier: GPL-2.0 */
#ifndef __UML_DARWIN_HOSTSOCK_H
#define __UML_DARWIN_HOSTSOCK_H

/*
 * The host-socket entries of the Darwin bridge, as kernel code declares
 * them.  kernel/common/abi/darwin_uml_network.h is the canonical form; the
 * layouts below must match it, which darwin_hostsock_kern.c checks.
 */
#define DARWIN_UML_HSOCK_INET 4
#define DARWIN_UML_HSOCK_INET6 6

#define DARWIN_UML_HSOCK_STREAM 1
#define DARWIN_UML_HSOCK_DGRAM 2
#define DARWIN_UML_HSOCK_ICMP 3

#define DARWIN_UML_HSOCK_READABLE 0x01u
#define DARWIN_UML_HSOCK_WRITABLE 0x02u
#define DARWIN_UML_HSOCK_ERROR 0x04u
#define DARWIN_UML_HSOCK_HANGUP 0x08u
#define DARWIN_UML_HSOCK_READ_HANGUP 0x10u
#define DARWIN_UML_HSOCK_ERROR_QUEUED 0x20u

#define DARWIN_UML_HSOCK_MSG_PEEK 0x01u
#define DARWIN_UML_HSOCK_MSG_OOB 0x02u
#define DARWIN_UML_HSOCK_MSG_DONTROUTE 0x04u
#define DARWIN_UML_HSOCK_MSG_TRUNCATED 0x08u

#define DARWIN_UML_HSOCK_OPT_REUSEADDR 1
#define DARWIN_UML_HSOCK_OPT_REUSEPORT 2
#define DARWIN_UML_HSOCK_OPT_KEEPALIVE 3
#define DARWIN_UML_HSOCK_OPT_LINGER 4
#define DARWIN_UML_HSOCK_OPT_BROADCAST 5
#define DARWIN_UML_HSOCK_OPT_RCVBUF 6
#define DARWIN_UML_HSOCK_OPT_SNDBUF 7
#define DARWIN_UML_HSOCK_OPT_OOBINLINE 8
#define DARWIN_UML_HSOCK_OPT_ERROR 9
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

struct darwin_uml_hsock_address {
	u16 family;
	u16 port;
	u32 flowinfo;
	u32 scope_id;
	u8 address[16];
};

struct darwin_uml_hsock_linger {
	s32 enabled;
	s32 seconds;
};

struct darwin_uml_hsock_event {
	s32 socket;
	u32 ready;
};

/* The identifier no host socket has, whose event says the host queued
 * inbound sockets (darwin_uml_hsock_inbound()). */
#define DARWIN_UML_HSOCK_INBOUND_QUEUE 0

struct darwin_uml_hsock_inbound {
	s32 socket;
	u32 type;
	struct darwin_uml_hsock_address peer;
	u16 port;
	u16 reserved;
};

struct darwin_uml_hsock_error {
	s32 error;
	u8 icmp6;
	u8 type;
	u8 code;
	u8 reserved;
	u32 info;
	struct darwin_uml_hsock_address offender;
	struct darwin_uml_hsock_address destination;
};

int darwin_uml_hsock_irq_fd(void);
int darwin_uml_hsock_events(struct darwin_uml_hsock_event *events,
			    unsigned int capacity);
int darwin_uml_hsock_open(int family, int type);
int darwin_uml_hsock_close(int socket);
int darwin_uml_hsock_bind(int socket,
			  const struct darwin_uml_hsock_address *address);
int darwin_uml_hsock_connect(int socket,
			     const struct darwin_uml_hsock_address *address);
int darwin_uml_hsock_listen(int socket, int backlog);
int darwin_uml_hsock_accept(int socket, struct darwin_uml_hsock_address *peer);
long darwin_uml_hsock_send(int socket, const void *buffer,
			   unsigned long length, unsigned int flags,
			   const struct darwin_uml_hsock_address *to);
long darwin_uml_hsock_receive(int socket, void *buffer, unsigned long capacity,
			      unsigned int flags,
			      struct darwin_uml_hsock_address *from,
			      unsigned int *flags_out,
			      unsigned long *length_out);
int darwin_uml_hsock_shutdown(int socket, int how);
int darwin_uml_hsock_name(int socket, int peer,
			  struct darwin_uml_hsock_address *address);
int darwin_uml_hsock_set_option(int socket, int option, const void *value,
				unsigned int length);
int darwin_uml_hsock_get_option(int socket, int option, void *value,
				unsigned int *length);
long darwin_uml_hsock_receive_error(int socket,
				    struct darwin_uml_hsock_error *error,
				    void *buffer, unsigned long capacity);
int darwin_uml_hsock_pending(int socket);
int darwin_uml_hsock_poll(int socket);
int darwin_uml_hsock_arm(int socket, unsigned int ready);
int darwin_uml_hsock_inbound(struct darwin_uml_hsock_inbound *inbound,
			     unsigned int capacity);

#endif
