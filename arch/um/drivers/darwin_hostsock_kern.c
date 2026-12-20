// SPDX-License-Identifier: GPL-2.0
/*
 * Darwin host sockets: a userspace TCP, UDP or ping socket whose data path is
 * a socket of the Darwin host, as WSL1 carries a Linux socket on a Windows
 * one.  A ping socket's ICMP errors reach its error queue as Linux's do, so
 * ping and an ICMP traceroute work.
 *
 * The protocol still creates its own socket, the shadow: the LSMs label it,
 * the cgroup programs that decide whether the task may use the network run
 * on it, and it holds the credentials, the mark, the cookie and every
 * SOL_SOCKET option.  Only the socket's operations change: each one in this
 * file forwards the data path to the host socket and keeps the shadow's
 * state in step.  The table of operations is per socket, so container_of()
 * finds the socket's state from sock->ops.
 *
 * A socket that turns out to belong to the guest's own network (it
 * addresses the user network, a link-local or multicast address, binds a
 * privileged port or a device, or joins a group) before it has used its
 * host socket is demoted: the host socket closes and every operation goes to
 * the shadow, which then is an ordinary guest socket.
 *
 * Host sockets never block.  An operation that would wait arms a one-shot
 * readiness event on the host and sleeps on the socket's wait queue until
 * the event's interrupt bumps the socket's generation.
 *
 * The guest's firewall still sees the traffic, through packets that stand
 * for it (darwin_hostsock_filter.c).
 *
 * Userspace sockets become host sockets in host network mode
 * (darwin_net.mode=host), or with darwin_hostsock_kern.enable=1 when the
 * host states no mode.  In tproxy mode only the proxy uses host sockets,
 * through darwin_hostsock_register().
 */

#include <linux/errqueue.h>
#include <linux/file.h>
#include <linux/init.h>
#include <linux/interrupt.h>
#include <linux/in.h>
#include <linux/in6.h>
#include <linux/moduleparam.h>
#include <linux/net.h>
#include <linux/poll.h>
#include <linux/sched/signal.h>
#include <linux/security.h>
#include <linux/slab.h>
#include <linux/sockios.h>
#include <asm/ioctls.h>
#include <linux/sockptr.h>
#include <linux/tcp.h>
#include <linux/uio.h>
#include <linux/xarray.h>
#include <net/darwin_hostnet.h>
#include <net/darwin_hostsock.h>
#include <net/inet_common.h>
#include <net/ipv6.h>
#include <net/sock.h>
#include <net/tcp.h>
#include <darwin_hostsock.h>
#include <darwin_hostnet.h>
#include <irq_kern.h>
#include "darwin_hostsock_internal.h"

static bool darwin_hostsock_enable;
module_param_named(enable, darwin_hostsock_enable, bool, 0444);
MODULE_PARM_DESC(enable, "Carry userspace TCP and UDP on Darwin host sockets");

/* The largest piece of a stream one host call carries, and the largest
 * datagram. */
#define HOSTSOCK_CHUNK (64 * 1024)
#define HOSTSOCK_EVENT_BATCH 64
/* The most of a quoted datagram an ICMP error returns. */
#define HOSTSOCK_ERROR_QUOTE 2048

enum {
	/* The host socket has been connected, listened on, read or written:
	 * the socket can no longer move to the guest stack. */
	HOSTSOCK_USED,
	/* The host socket is bound and nothing more; a demotion binds the
	 * shadow to the same address (a DNS client binds a random port before
	 * it connects to the user network's name server). */
	HOSTSOCK_BOUND,
	/* Every operation goes to the shadow. */
	HOSTSOCK_DEMOTED,
	HOSTSOCK_CONNECTING,
	HOSTSOCK_LISTENING,
};

/* The peers a datagram socket has met lately, whose traffic passes no more
 * netfilter hooks. */
#define HOSTSOCK_PEERS 4

struct hostsock_peers {
	struct darwin_uml_hsock_address peer[HOSTSOCK_PEERS];
	unsigned int next;
};

struct darwin_hostsock {
	struct darwin_hostsock_client client;
	struct proto_ops ops;
	const struct proto_ops *guest_ops;
	struct socket *sock;
	int id;
	bool icmp;
	unsigned long flags;
	atomic_t generation;
	/* Serializes demotion against the first use of the host socket. */
	struct mutex lock;
	struct sockaddr_storage bound;
	int bound_length;
	/* The connection's addresses, once known; family 0 before. */
	struct darwin_uml_hsock_address local;
	struct darwin_uml_hsock_address remote;
	/* Guarded by the socket's own serialization of its users: a race
	 * costs one more pass through the hooks at most. */
	struct hostsock_peers sent;
	struct hostsock_peers received;
	struct rcu_head rcu;
};

/* Userspace sockets become host sockets. */
static bool darwin_hostsock_ready;
/* The run's host sockets are running, for userspace or the proxy. */
static bool darwin_hostsock_started;
static DEFINE_XARRAY(darwin_hostsock_ids);

static_assert(sizeof(struct darwin_uml_hsock_address) == 28);
static_assert(sizeof(struct darwin_uml_hsock_linger) == 8);
static_assert(sizeof(struct darwin_uml_hsock_event) == 8);
static_assert(sizeof(struct darwin_uml_hsock_error) == 68);
static_assert(sizeof(struct darwin_uml_hsock_inbound) == 40);

static struct darwin_hostsock *hostsock_of(struct socket *sock)
{
	return container_of(READ_ONCE(sock->ops), struct darwin_hostsock, ops);
}

static bool hostsock_demoted(const struct darwin_hostsock *hs)
{
	return test_bit(HOSTSOCK_DEMOTED, &hs->flags);
}

/* Whether the host socket carries the socket's state: bound or used. */
static bool hostsock_on_host(const struct darwin_hostsock *hs)
{
	return test_bit(HOSTSOCK_USED, &hs->flags) ||
	       test_bit(HOSTSOCK_BOUND, &hs->flags);
}

static int hostsock_family(const struct socket *sock)
{
	return sock->sk->sk_family == AF_INET6 ? DARWIN_UML_HSOCK_INET6 :
						 DARWIN_UML_HSOCK_INET;
}

/* Linux's socket address to the bridge's; -EAFNOSUPPORT for another family,
 * as the protocols answer. */
static int hostsock_from_linux(const struct socket *sock,
			       const struct sockaddr *address, int length,
			       struct darwin_uml_hsock_address *out)
{
	memset(out, 0, sizeof(*out));
	if (length < (int)sizeof(sa_family_t))
		return -EINVAL;
	if (sock->sk->sk_family == AF_INET) {
		const struct sockaddr_in *inet = (const void *)address;

		/* inet_bind() accepts AF_UNSPEC with INADDR_ANY. */
		if (address->sa_family != AF_INET &&
		    !(address->sa_family == AF_UNSPEC &&
		      length >= (int)sizeof(*inet) &&
		      inet->sin_addr.s_addr == htonl(INADDR_ANY)))
			return -EAFNOSUPPORT;
		if (length < (int)sizeof(*inet))
			return -EINVAL;
		out->family = DARWIN_UML_HSOCK_INET;
		out->port = inet->sin_port;
		memcpy(out->address, &inet->sin_addr, 4);
		return 0;
	}
	if (address->sa_family != AF_INET6)
		return -EAFNOSUPPORT;
	if (length < SIN6_LEN_RFC2133)
		return -EINVAL;
	{
		const struct sockaddr_in6 *inet6 = (const void *)address;

		out->family = DARWIN_UML_HSOCK_INET6;
		out->port = inet6->sin6_port;
		out->flowinfo = inet6->sin6_flowinfo;
		memcpy(out->address, &inet6->sin6_addr, 16);
		if (length >= (int)sizeof(*inet6))
			out->scope_id = inet6->sin6_scope_id;
	}
	return 0;
}

/* The bridge's address as Linux's; returns its length. */
static int hostsock_to_linux(const struct darwin_uml_hsock_address *address,
			     struct sockaddr *out)
{
	if (address->family == DARWIN_UML_HSOCK_INET6) {
		struct sockaddr_in6 *inet6 = (void *)out;

		memset(inet6, 0, sizeof(*inet6));
		inet6->sin6_family = AF_INET6;
		inet6->sin6_port = address->port;
		inet6->sin6_flowinfo = address->flowinfo;
		inet6->sin6_scope_id = address->scope_id;
		memcpy(&inet6->sin6_addr, address->address, 16);
		return sizeof(*inet6);
	}
	{
		struct sockaddr_in *inet = (void *)out;

		memset(inet, 0, sizeof(*inet));
		inet->sin_family = AF_INET;
		inet->sin_port = address->port;
		memcpy(&inet->sin_addr, address->address, 4);
		return sizeof(*inet);
	}
}

/* Whether the guest's interface is on a user network.  A run that mirrors
 * the host's network has none, and every unicast address is the host's. */
static bool darwin_hostsock_user_network __ro_after_init = true;

/*
 * Whether an address belongs to the guest's own network: the user network
 * the guest's interface is on (10.0.2.0/24, with the host's name server at
 * 10.0.2.3), link-local, multicast and broadcast.  Loopback is the host's.
 */
static bool hostsock_guest_address(const struct darwin_uml_hsock_address *a)
{
	const u8 *b = a->address;

	if (a->family == DARWIN_UML_HSOCK_INET6) {
		static const u8 mapped[12] = { [10] = 0xff, [11] = 0xff };

		if (memcmp(b, mapped, sizeof(mapped)) == 0)
			b += 12;
		else
			return b[0] == 0xff ||
			       (b[0] == 0xfe && (b[1] & 0x80) == 0x80);
	}
	return (darwin_hostsock_user_network &&
		b[0] == 10 && b[1] == 0 && b[2] == 2) || b[0] >= 224 ||
	       (b[0] == 169 && b[1] == 254);
}

static int hostsock_wake_mask(unsigned int ready)
{
	__poll_t mask = 0;

	if (ready & DARWIN_UML_HSOCK_READABLE)
		mask |= EPOLLIN | EPOLLRDNORM;
	if (ready & DARWIN_UML_HSOCK_READ_HANGUP)
		mask |= EPOLLIN | EPOLLRDNORM | EPOLLRDHUP;
	if (ready & DARWIN_UML_HSOCK_WRITABLE)
		mask |= EPOLLOUT | EPOLLWRNORM;
	if (ready & (DARWIN_UML_HSOCK_ERROR | DARWIN_UML_HSOCK_ERROR_QUEUED))
		mask |= EPOLLERR;
	if (ready & DARWIN_UML_HSOCK_HANGUP)
		mask |= EPOLLHUP;
	return (__force int)mask;
}

static irqreturn_t darwin_hostsock_interrupt(int irq, void *data)
{
	struct darwin_uml_hsock_event events[HOSTSOCK_EVENT_BATCH];
	int count;
	int index;

	count = darwin_uml_hsock_events(events, ARRAY_SIZE(events));
	if (count <= 0)
		return IRQ_NONE;
	rcu_read_lock();
	for (index = 0; index < count; ++index) {
		struct darwin_hostsock_client *client =
			xa_load(&darwin_hostsock_ids, events[index].socket);

		if (client)
			client->event(client, events[index].ready);
	}
	rcu_read_unlock();
	return IRQ_HANDLED;
}

static void hostsock_event(struct darwin_hostsock_client *client,
			   unsigned int ready)
{
	struct darwin_hostsock *hs = container_of(client,
						  struct darwin_hostsock,
						  client);

	atomic_inc(&hs->generation);
	wake_up_interruptible_poll(&hs->sock->wq.wait,
				   (__force __poll_t)hostsock_wake_mask(ready));
}

bool darwin_hostsock_running(void)
{
	return READ_ONCE(darwin_hostsock_started);
}

int darwin_hostsock_register(int id, struct darwin_hostsock_client *client)
{
	/* The proxy registers from its packet hook. */
	return xa_err(xa_store(&darwin_hostsock_ids, id, client, GFP_ATOMIC));
}

void darwin_hostsock_unregister(int id)
{
	xa_erase(&darwin_hostsock_ids, id);
}

static bool hostsock_same_peer(const struct darwin_uml_hsock_address *a,
			       const struct darwin_uml_hsock_address *b)
{
	return a->family == b->family && a->port == b->port &&
	       !memcmp(a->address, b->address, 16);
}

/* Whether the socket met `peer` lately; remembers it if not. */
static bool hostsock_met(struct hostsock_peers *peers,
			 const struct darwin_uml_hsock_address *peer)
{
	unsigned int i;

	for (i = 0; i < HOSTSOCK_PEERS; i++)
		if (hostsock_same_peer(&peers->peer[i], peer))
			return true;
	peers->peer[peers->next] = *peer;
	peers->next = (peers->next + 1) % HOSTSOCK_PEERS;
	return false;
}

static u8 hostsock_protocol(const struct darwin_hostsock *hs)
{
	if (hs->icmp)
		return IPPROTO_ICMP;
	return hs->sock->type == SOCK_STREAM ? IPPROTO_TCP : IPPROTO_UDP;
}

/* The firewall over a send of `length` bytes to `to` (the connection's
 * peer when NULL). */
static int hostsock_filter_send(struct darwin_hostsock *hs,
				const struct darwin_uml_hsock_address *to,
				size_t length)
{
	const struct darwin_uml_hsock_address *peer = to ? to : &hs->remote;
	bool first = to && !hostsock_met(&hs->sent, to);

	return darwin_hostsock_filter(hs->sock->sk, true, first,
				      hostsock_protocol(hs),
				      TCPHDR_ACK | TCPHDR_PSH, &hs->local,
				      peer, length);
}

static int hostsock_filter_receive(struct darwin_hostsock *hs,
				   const struct darwin_uml_hsock_address *from,
				   size_t length)
{
	const struct darwin_uml_hsock_address *peer = from ? from : &hs->remote;
	bool first = from && !hostsock_met(&hs->received, from);

	return darwin_hostsock_filter(hs->sock->sk, false, first,
				      hostsock_protocol(hs),
				      hs->icmp ? 1 : TCPHDR_ACK | TCPHDR_PSH,
				      &hs->local, peer, length);
}

/*
 * Waits until an event arrives for the socket after `generation` was read,
 * arming `ready` first.  Returns 0 to try again, -EAGAIN when the timeout
 * ran out, or the error a signal makes.
 */
static int hostsock_wait(struct darwin_hostsock *hs, unsigned int ready,
			 long *timeout, int generation)
{
	long left;
	int error;

	if (*timeout == 0)
		return -EAGAIN;
	error = darwin_uml_hsock_arm(hs->id, ready);
	if (error < 0)
		return error;
	left = wait_event_interruptible_timeout(hs->sock->wq.wait,
		atomic_read(&hs->generation) != generation, *timeout);
	if (left < 0)
		return sock_intr_errno(*timeout);
	if (left == 0 && atomic_read(&hs->generation) == generation) {
		*timeout = 0;
		return -EAGAIN;
	}
	if (*timeout != MAX_SCHEDULE_TIMEOUT)
		*timeout = left;
	return 0;
}

static void hostsock_close_host(struct darwin_hostsock *hs)
{
	if (hs->id < 0)
		return;
	darwin_hostsock_unregister(hs->id);
	darwin_uml_hsock_close(hs->id);
	hs->id = -1;
}

/* Moves the socket to the guest stack unless its host socket is in use;
 * returns whether it did.  The caller holds hs->lock. */
static bool hostsock_demote_locked(struct darwin_hostsock *hs)
{
	if (hostsock_demoted(hs))
		return true;
	if (test_bit(HOSTSOCK_USED, &hs->flags))
		return false;
	hostsock_close_host(hs);
	set_bit(HOSTSOCK_DEMOTED, &hs->flags);
	if (test_and_clear_bit(HOSTSOCK_BOUND, &hs->flags)) {
		int error = hs->guest_ops->bind(hs->sock,
			(struct sockaddr *)&hs->bound, hs->bound_length);

		if (error)
			pr_debug("Darwin host sockets: the guest could not take "
				 "the bound address (%d)\n", error);
	}
	return true;
}

static bool hostsock_demote(struct darwin_hostsock *hs)
{
	bool demoted;

	mutex_lock(&hs->lock);
	demoted = hostsock_demote_locked(hs);
	mutex_unlock(&hs->lock);
	return demoted;
}

/*
 * Marks the host socket used, unless the socket was demoted meanwhile.
 * Returns whether the host socket is still the data path.
 */
static bool hostsock_use(struct darwin_hostsock *hs)
{
	bool host;

	if (test_bit(HOSTSOCK_USED, &hs->flags))
		return true;
	mutex_lock(&hs->lock);
	host = !hostsock_demoted(hs);
	if (host)
		set_bit(HOSTSOCK_USED, &hs->flags);
	mutex_unlock(&hs->lock);
	return host;
}

static int hostsock_release(struct socket *sock)
{
	struct darwin_hostsock *hs = hostsock_of(sock);
	int error;

	/*
	 * do_accept() gives the new socket its listener's operations, and the
	 * socket has a host socket of its own only once hostsock_accept() made
	 * one.  Released before then (an accept that failed or was interrupted,
	 * as a system suspend's freezer does), it is the guest's alone and
	 * takes nothing of the listener's with it.
	 */
	if (hs->sock != sock)
		return hs->guest_ops->release(sock);
	hostsock_close_host(hs);
	error = hs->guest_ops->release(sock);
	kfree_rcu(hs, rcu);
	return error;
}

static int hostsock_bind(struct socket *sock, struct sockaddr *uaddr,
			 int length)
{
	struct darwin_hostsock *hs = hostsock_of(sock);
	struct darwin_uml_hsock_address address;
	bool privileged;
	int error;

	if (hostsock_demoted(hs))
		return hs->guest_ops->bind(sock, uaddr, length);
	error = hostsock_from_linux(sock, (const struct sockaddr *)uaddr,
				    length, &address);
	if (error)
		return error;
	privileged = ntohs(address.port) != 0 && ntohs(address.port) < PROT_SOCK;
	/* An address of the guest's own, or a privileged UDP port: a service
	 * of the guest's network, such as the DHCP client on port 68. */
	if (hostsock_guest_address(&address) ||
	    (privileged && sock->type == SOCK_DGRAM && !hs->icmp)) {
		if (hostsock_demote(hs))
			return hs->guest_ops->bind(sock, uaddr, length);
	}
	mutex_lock(&hs->lock);
	if (hostsock_demoted(hs)) {
		mutex_unlock(&hs->lock);
		return hs->guest_ops->bind(sock, uaddr, length);
	}
	error = darwin_uml_hsock_bind(hs->id, &address);
	if (!error) {
		length = min_t(int, length, sizeof(hs->bound));
		memcpy(&hs->bound, uaddr, length);
		hs->bound_length = length;
		set_bit(HOSTSOCK_BOUND, &hs->flags);
	} else if (privileged && !hs->icmp && error == -EACCES &&
		   !test_bit(HOSTSOCK_USED, &hs->flags)) {
		/* The host keeps the port for itself: serve it in the guest. */
		hostsock_demote_locked(hs);
		mutex_unlock(&hs->lock);
		return hs->guest_ops->bind(sock, uaddr, length);
	}
	mutex_unlock(&hs->lock);
	return error;
}

/* Completes a connect the host has finished: the shadow reports the host's
 * result through SO_ERROR.  Returns that result. */
static int hostsock_finish_connect(struct darwin_hostsock *hs)
{
	struct socket *sock = hs->sock;
	s32 error = 0;
	unsigned int length = sizeof(error);
	int result;

	if (!test_and_clear_bit(HOSTSOCK_CONNECTING, &hs->flags))
		return 0;
	result = darwin_uml_hsock_get_option(hs->id, DARWIN_UML_HSOCK_OPT_ERROR,
					     &error, &length);
	if (result < 0)
		error = -result;
	if (error == 0) {
		sock->state = SS_CONNECTED;
		darwin_uml_hsock_name(hs->id, 0, &hs->local);
		return 0;
	}
	sock->state = SS_UNCONNECTED;
	WRITE_ONCE(sock->sk->sk_err, error);
	return -error;
}

static int hostsock_connect(struct socket *sock, struct sockaddr *uaddr,
			    int length, int flags)
{
	struct darwin_hostsock *hs = hostsock_of(sock);
	struct darwin_uml_hsock_address address;
	long timeout;
	int error;

	if (hostsock_demoted(hs))
		return hs->guest_ops->connect(sock, uaddr, length, flags);
	if (length >= (int)sizeof(sa_family_t) && uaddr->sa_family == AF_UNSPEC)
		return sock->type == SOCK_DGRAM ? 0 : -EINVAL;
	error = hostsock_from_linux(sock, uaddr, length, &address);
	if (error)
		return error;
	if (hostsock_guest_address(&address) && hostsock_demote(hs))
		return hs->guest_ops->connect(sock, uaddr, length, flags);
	if (!hostsock_use(hs))
		return hs->guest_ops->connect(sock, uaddr, length, flags);

	if (test_bit(HOSTSOCK_CONNECTING, &hs->flags)) {
		if (flags & O_NONBLOCK)
			return -EALREADY;
	} else {
		/* The guest's firewall decides on the connection's first
		 * packet; a datagram socket's peer is met by it. */
		error = darwin_hostsock_filter(sock->sk, true, true,
					       hostsock_protocol(hs),
					       TCPHDR_SYN, &hs->local,
					       &address, 0);
		if (error)
			return error;
		if (sock->type == SOCK_DGRAM)
			hostsock_met(&hs->sent, &address);
		hs->remote = address;
		error = darwin_uml_hsock_connect(hs->id, &address);
		if (error == 0) {
			sock->state = SS_CONNECTED;
			darwin_uml_hsock_name(hs->id, 0, &hs->local);
			return 0;
		}
		if (error != -EINPROGRESS)
			return error;
		set_bit(HOSTSOCK_CONNECTING, &hs->flags);
		sock->state = SS_CONNECTING;
		if (flags & O_NONBLOCK)
			return -EINPROGRESS;
	}
	timeout = sock_sndtimeo(sock->sk, flags & O_NONBLOCK);
	for (;;) {
		int generation = atomic_read(&hs->generation);
		int ready = darwin_uml_hsock_poll(hs->id);

		if (ready < 0)
			return ready;
		if (ready & (DARWIN_UML_HSOCK_WRITABLE | DARWIN_UML_HSOCK_ERROR |
			     DARWIN_UML_HSOCK_HANGUP)) {
			error = hostsock_finish_connect(hs);
			/* The error was reported here, not through SO_ERROR. */
			if (error)
				WRITE_ONCE(sock->sk->sk_err, 0);
			return error;
		}
		error = hostsock_wait(hs, DARWIN_UML_HSOCK_WRITABLE, &timeout,
				      generation);
		if (error == -EAGAIN)
			return -EINPROGRESS;
		if (error)
			return error;
	}
}

static struct darwin_hostsock *hostsock_create(struct socket *sock, int id);

static int hostsock_accept(struct socket *sock, struct socket *newsock,
			   struct proto_accept_arg *arg)
{
	struct darwin_hostsock *hs = hostsock_of(sock);
	struct darwin_uml_hsock_address peer;
	struct darwin_hostsock *accepted;
	struct socket *shadow;
	struct sock *newsk;
	long timeout;
	int id;
	int error;

	if (hostsock_demoted(hs)) {
		error = hs->guest_ops->accept(sock, newsock, arg);
		/* The connection is the guest stack's: it keeps none of this
		 * listener's operations, which do_accept() gave it. */
		if (!error)
			WRITE_ONCE(newsock->ops, hs->guest_ops);
		return error;
	}
	timeout = sock_rcvtimeo(sock->sk, arg->flags & O_NONBLOCK);
	for (;;) {
		int generation = atomic_read(&hs->generation);
		struct darwin_uml_hsock_address local;

		id = darwin_uml_hsock_accept(hs->id, &peer);
		if (id >= 0) {
			/* A connection the guest's firewall refuses is closed
			 * and the listener waits for the next. */
			if (darwin_uml_hsock_name(id, 0, &local))
				memset(&local, 0, sizeof(local));
			if (!darwin_hostsock_filter(sock->sk, false, true,
						    IPPROTO_TCP, TCPHDR_SYN,
						    &local, &peer, 0))
				break;
			darwin_uml_hsock_close(id);
			continue;
		}
		if (id != -EAGAIN)
			break;
		error = hostsock_wait(hs, DARWIN_UML_HSOCK_READABLE, &timeout,
				      generation);
		if (error)
			return error;
	}
	if (id < 0)
		return id;

	/* The connection's shadow is a kernel socket of the listener's
	 * protocol, given the listener's labels and mark and grafted onto the
	 * accepted socket, which takes the accepting task's credentials. */
	error = sock_create_kern(sock_net(sock->sk), sock->sk->sk_family,
				 SOCK_STREAM, IPPROTO_TCP, &shadow);
	if (error) {
		darwin_uml_hsock_close(id);
		return error;
	}
	newsk = shadow->sk;
	security_sk_clone(sock->sk, newsk);
	WRITE_ONCE(newsk->sk_mark, READ_ONCE(sock->sk->sk_mark));
	lock_sock(newsk);
	sock_graft(newsk, newsock);
	release_sock(newsk);
	shadow->sk = NULL;
	newsock->ops = shadow->ops;
	sock_release(shadow);

	accepted = hostsock_create(newsock, id);
	if (!accepted) {
		darwin_uml_hsock_close(id);
		/* newsock now carries the shadow's operations and is released
		 * by the caller as an ordinary socket. */
		return -ENOMEM;
	}
	set_bit(HOSTSOCK_USED, &accepted->flags);
	accepted->remote = peer;
	darwin_uml_hsock_name(id, 0, &accepted->local);
	newsock->state = SS_CONNECTED;
	return 0;
}

static int hostsock_getname(struct socket *sock, struct sockaddr *uaddr,
			    int peer)
{
	struct darwin_hostsock *hs = hostsock_of(sock);
	struct darwin_uml_hsock_address address;
	int error;

	if (hostsock_demoted(hs))
		return hs->guest_ops->getname(sock, uaddr, peer);
	error = darwin_uml_hsock_name(hs->id, peer, &address);
	if (error)
		return error;
	if (address.family == 0)
		address.family = hostsock_family(sock);
	return hostsock_to_linux(&address, uaddr);
}

static __poll_t hostsock_poll(struct file *file, struct socket *sock,
			      poll_table *wait)
{
	struct darwin_hostsock *hs = hostsock_of(sock);
	__poll_t requested;
	__poll_t mask;
	unsigned int arm = 0;
	int ready;

	if (hostsock_demoted(hs))
		return hs->guest_ops->poll(file, sock, wait);
	sock_poll_wait(file, sock, wait);
	ready = darwin_uml_hsock_poll(hs->id);
	if (ready < 0)
		return EPOLLERR;
	if (test_bit(HOSTSOCK_CONNECTING, &hs->flags)) {
		if (ready & (DARWIN_UML_HSOCK_WRITABLE | DARWIN_UML_HSOCK_ERROR |
			     DARWIN_UML_HSOCK_HANGUP))
			hostsock_finish_connect(hs);
		else
			ready &= ~DARWIN_UML_HSOCK_READABLE;
	}
	mask = (__force __poll_t)hostsock_wake_mask(ready);
	if (READ_ONCE(sock->sk->sk_err))
		mask |= EPOLLERR;
	/* A socket with nothing on the host is idle as a new guest socket
	 * is: writable for UDP, nothing for TCP. */
	if (!hostsock_on_host(hs))
		mask = sock->type == SOCK_DGRAM ? EPOLLOUT | EPOLLWRNORM : 0;

	requested = poll_requested_events(wait);
	if ((requested & (EPOLLIN | EPOLLRDNORM | EPOLLRDHUP | EPOLLPRI)) &&
	    !(mask & EPOLLIN))
		arm |= DARWIN_UML_HSOCK_READABLE;
	if (wait && (requested & (EPOLLOUT | EPOLLWRNORM)) &&
	    !(mask & EPOLLOUT))
		arm |= DARWIN_UML_HSOCK_WRITABLE;
	if (arm && hostsock_on_host(hs))
		darwin_uml_hsock_arm(hs->id, arm);
	return mask;
}

static int hostsock_ioctl(struct socket *sock, unsigned int command,
			  unsigned long argument)
{
	struct darwin_hostsock *hs = hostsock_of(sock);
	int count;

	if (hostsock_demoted(hs))
		return hs->guest_ops->ioctl(sock, command, argument);
	switch (command) {
	case SIOCINQ:
		count = darwin_uml_hsock_pending(hs->id);
		if (count < 0)
			return count;
		return put_user(count, (int __user *)argument);
	case SIOCOUTQ:
		return put_user(0, (int __user *)argument);
	default:
		return hs->guest_ops->ioctl(sock, command, argument);
	}
}

static int hostsock_listen(struct socket *sock, int backlog)
{
	struct darwin_hostsock *hs = hostsock_of(sock);
	int error;

	if (hostsock_demoted(hs))
		return hs->guest_ops->listen(sock, backlog);
	if (sock->type != SOCK_STREAM)
		return -EOPNOTSUPP;
	if (!hostsock_use(hs))
		return hs->guest_ops->listen(sock, backlog);
	error = darwin_uml_hsock_listen(hs->id, backlog);
	if (!error)
		set_bit(HOSTSOCK_LISTENING, &hs->flags);
	return error;
}

static int hostsock_shutdown(struct socket *sock, int how)
{
	struct darwin_hostsock *hs = hostsock_of(sock);
	int error;

	if (hostsock_demoted(hs))
		return hs->guest_ops->shutdown(sock, how);
	how++;
	if ((how & ~SHUTDOWN_MASK) || !how)
		return -EINVAL;
	error = darwin_uml_hsock_shutdown(hs->id, how - 1);
	wake_up_interruptible_poll(&sock->wq.wait, EPOLLIN | EPOLLOUT | EPOLLHUP);
	return error;
}

/* The host option a Linux option mirrors to, or 0. */
static int hostsock_option(int level, int name)
{
	switch (level) {
	case SOL_SOCKET:
		switch (name) {
		case SO_REUSEADDR: return DARWIN_UML_HSOCK_OPT_REUSEADDR;
		case SO_REUSEPORT: return DARWIN_UML_HSOCK_OPT_REUSEPORT;
		case SO_KEEPALIVE: return DARWIN_UML_HSOCK_OPT_KEEPALIVE;
		case SO_LINGER: return DARWIN_UML_HSOCK_OPT_LINGER;
		case SO_BROADCAST: return DARWIN_UML_HSOCK_OPT_BROADCAST;
		case SO_RCVBUF: return DARWIN_UML_HSOCK_OPT_RCVBUF;
		case SO_SNDBUF: return DARWIN_UML_HSOCK_OPT_SNDBUF;
		case SO_OOBINLINE: return DARWIN_UML_HSOCK_OPT_OOBINLINE;
		}
		break;
	case SOL_TCP:
		switch (name) {
		case TCP_NODELAY: return DARWIN_UML_HSOCK_OPT_TCP_NODELAY;
		case TCP_KEEPIDLE: return DARWIN_UML_HSOCK_OPT_TCP_KEEPIDLE;
		case TCP_KEEPINTVL: return DARWIN_UML_HSOCK_OPT_TCP_KEEPINTVL;
		case TCP_KEEPCNT: return DARWIN_UML_HSOCK_OPT_TCP_KEEPCNT;
		case TCP_MAXSEG: return DARWIN_UML_HSOCK_OPT_TCP_MAXSEG;
		case TCP_CORK: return DARWIN_UML_HSOCK_OPT_TCP_CORK;
		}
		break;
	case SOL_IP:
		switch (name) {
		case IP_RECVERR: return DARWIN_UML_HSOCK_OPT_RECVERR;
		case IP_TOS: return DARWIN_UML_HSOCK_OPT_IP_TOS;
		case IP_TTL: return DARWIN_UML_HSOCK_OPT_IP_TTL;
		case IP_MULTICAST_TTL: return DARWIN_UML_HSOCK_OPT_IP_MULTICAST_TTL;
		case IP_MULTICAST_LOOP: return DARWIN_UML_HSOCK_OPT_IP_MULTICAST_LOOP;
		}
		break;
	case SOL_IPV6:
		switch (name) {
		case IPV6_RECVERR: return DARWIN_UML_HSOCK_OPT_RECVERR;
		case IPV6_V6ONLY: return DARWIN_UML_HSOCK_OPT_IPV6_V6ONLY;
		case IPV6_TCLASS: return DARWIN_UML_HSOCK_OPT_IPV6_TCLASS;
		case IPV6_UNICAST_HOPS: return DARWIN_UML_HSOCK_OPT_IPV6_UNICAST_HOPS;
		case IPV6_MULTICAST_HOPS: return DARWIN_UML_HSOCK_OPT_IPV6_MULTICAST_HOPS;
		case IPV6_MULTICAST_LOOP: return DARWIN_UML_HSOCK_OPT_IPV6_MULTICAST_LOOP;
		}
		break;
	}
	return 0;
}

/* Options that tie a socket to the guest's own network. */
static bool hostsock_guest_option(int level, int name)
{
	if (level == SOL_SOCKET)
		return name == SO_BINDTODEVICE || name == SO_BINDTOIFINDEX;
	if (level == SOL_IP)
		return name == IP_ADD_MEMBERSHIP ||
		       name == IP_ADD_SOURCE_MEMBERSHIP ||
		       name == MCAST_JOIN_GROUP ||
		       name == MCAST_JOIN_SOURCE_GROUP;
	if (level == SOL_IPV6)
		return name == IPV6_ADD_MEMBERSHIP || name == MCAST_JOIN_GROUP ||
		       name == MCAST_JOIN_SOURCE_GROUP;
	return false;
}

static int hostsock_shadow_setsockopt(struct darwin_hostsock *hs, int level,
				      int name, sockptr_t value,
				      unsigned int length)
{
	if (level == SOL_SOCKET)
		return sock_setsockopt(hs->sock, level, name, value, length);
	return hs->guest_ops->setsockopt(hs->sock, level, name, value, length);
}

static int hostsock_setsockopt(struct socket *sock, int level, int name,
			       sockptr_t value, unsigned int length)
{
	struct darwin_hostsock *hs = hostsock_of(sock);
	int option;
	int error;

	if (!hostsock_demoted(hs) && hostsock_guest_option(level, name))
		hostsock_demote(hs);
	error = hostsock_shadow_setsockopt(hs, level, name, value, length);
	if (error || hostsock_demoted(hs))
		return error;
	option = hostsock_option(level, name);
	if (!option)
		return 0;
	if (option == DARWIN_UML_HSOCK_OPT_LINGER) {
		struct linger setting;
		struct darwin_uml_hsock_linger host;

		if (length < sizeof(setting) ||
		    copy_from_sockptr(&setting, value, sizeof(setting)))
			return 0;
		host.enabled = setting.l_onoff;
		host.seconds = setting.l_linger;
		darwin_uml_hsock_set_option(hs->id, option, &host, sizeof(host));
	} else {
		int integer = 0;

		if (length < sizeof(u8))
			return 0;
		if (length >= sizeof(int)) {
			if (copy_from_sockptr(&integer, value, sizeof(integer)))
				return 0;
		} else {
			u8 byte;

			if (copy_from_sockptr(&byte, value, sizeof(byte)))
				return 0;
			integer = byte;
		}
		darwin_uml_hsock_set_option(hs->id, option, &integer,
					    sizeof(integer));
	}
	/* The shadow accepted the value, which is what the guest is told;
	 * a host that refuses it keeps its own. */
	return 0;
}

static int hostsock_getsockopt(struct socket *sock, int level, int name,
			       char __user *value, int __user *length)
{
	struct darwin_hostsock *hs = hostsock_of(sock);

	return hs->guest_ops->getsockopt(sock, level, name, value, length);
}

static unsigned int hostsock_message_flags(int flags)
{
	unsigned int host = 0;

	if (flags & MSG_PEEK)
		host |= DARWIN_UML_HSOCK_MSG_PEEK;
	if (flags & MSG_OOB)
		host |= DARWIN_UML_HSOCK_MSG_OOB;
	if (flags & MSG_DONTROUTE)
		host |= DARWIN_UML_HSOCK_MSG_DONTROUTE;
	return host;
}

static int hostsock_sendmsg(struct socket *sock, struct msghdr *msg,
			    size_t length)
{
	struct darwin_hostsock *hs = hostsock_of(sock);
	struct darwin_uml_hsock_address to;
	const struct darwin_uml_hsock_address *destination = NULL;
	unsigned int flags = hostsock_message_flags(msg->msg_flags);
	long timeout;
	size_t sent = 0;
	size_t capacity;
	void *buffer;
	long result = 0;

	if (hostsock_demoted(hs))
		return hs->guest_ops->sendmsg(sock, msg, length);
	if (msg->msg_name) {
		int error = hostsock_from_linux(sock, msg->msg_name,
						msg->msg_namelen, &to);

		if (error)
			return error;
		if (hostsock_guest_address(&to) && hostsock_demote(hs))
			return hs->guest_ops->sendmsg(sock, msg, length);
		destination = &to;
	}
	if (!hostsock_use(hs))
		return hs->guest_ops->sendmsg(sock, msg, length);
	if (sock->type == SOCK_DGRAM && length > HOSTSOCK_CHUNK)
		return -EMSGSIZE;

	timeout = sock_sndtimeo(sock->sk, msg->msg_flags & MSG_DONTWAIT);
	capacity = sock->type == SOCK_DGRAM ? max_t(size_t, length, 1) :
		min_t(size_t, max_t(size_t, length, 1), HOSTSOCK_CHUNK);
	buffer = kvmalloc(capacity, GFP_KERNEL);
	if (!buffer)
		return -ENOMEM;

	do {
		size_t chunk = sock->type == SOCK_DGRAM ? length :
			min_t(size_t, length - sent, capacity);
		size_t done = 0;

		if (copy_from_iter(buffer, chunk, &msg->msg_iter) != chunk) {
			result = -EFAULT;
			break;
		}
		result = hostsock_filter_send(hs, destination, chunk);
		if (result) {
			iov_iter_revert(&msg->msg_iter, chunk);
			break;
		}
		while (done < chunk || (chunk == 0 && done == 0 && result == 0)) {
			int generation = atomic_read(&hs->generation);

			result = darwin_uml_hsock_send(hs->id, buffer + done,
						       chunk - done, flags,
						       destination);
			if (result >= 0) {
				done += result;
				if (chunk == 0)
					break;
				continue;
			}
			if (result != -EAGAIN)
				break;
			result = hostsock_wait(hs, DARWIN_UML_HSOCK_WRITABLE,
					       &timeout, generation);
			if (result)
				break;
		}
		sent += done;
		if (done < chunk) {
			iov_iter_revert(&msg->msg_iter, chunk - done);
			break;
		}
		result = 0;
	} while (sent < length);
	kvfree(buffer);

	if (sent > 0)
		return sent;
	if (result == -EPIPE && !(msg->msg_flags & MSG_NOSIGNAL))
		send_sig(SIGPIPE, current, 0);
	return result;
}

/*
 * Reads the oldest ICMP error, as ip_recv_error() and ipv6_recv_error() do:
 * the quoted datagram as data, its destination as the name, and the error
 * with its offender as IP_RECVERR or IPV6_RECVERR.
 */
static int hostsock_recv_error(struct darwin_hostsock *hs, struct msghdr *msg,
			       size_t length)
{
	struct darwin_uml_hsock_error error;
	struct sock_extended_err ee;
	size_t copied;
	long received;
	u8 *buffer;

	buffer = kmalloc(HOSTSOCK_ERROR_QUOTE, GFP_KERNEL);
	if (!buffer)
		return -ENOMEM;
	received = darwin_uml_hsock_receive_error(hs->id, &error, buffer,
						  HOSTSOCK_ERROR_QUOTE);
	if (received < 0) {
		kfree(buffer);
		return received;
	}
	copied = min_t(size_t, received, length);
	if (copy_to_iter(buffer, copied, &msg->msg_iter) != copied) {
		kfree(buffer);
		return -EFAULT;
	}
	kfree(buffer);
	if (copied < (size_t)received)
		msg->msg_flags |= MSG_TRUNC;
	if (msg->msg_name) {
		error.destination.port = 0;
		msg->msg_namelen = hostsock_to_linux(&error.destination,
						     msg->msg_name);
	}
	memset(&ee, 0, sizeof(ee));
	ee.ee_errno = error.error;
	ee.ee_origin = error.icmp6 ? SO_EE_ORIGIN_ICMP6 : SO_EE_ORIGIN_ICMP;
	ee.ee_type = error.type;
	ee.ee_code = error.code;
	ee.ee_info = error.info;
	if (hs->sock->sk->sk_family == AF_INET6) {
		struct {
			struct sock_extended_err ee;
			struct sockaddr_in6 offender;
		} header;

		memset(&header, 0, sizeof(header));
		header.ee = ee;
		hostsock_to_linux(&error.offender,
				  (struct sockaddr *)&header.offender);
		put_cmsg(msg, SOL_IPV6, IPV6_RECVERR, sizeof(header), &header);
	} else {
		struct {
			struct sock_extended_err ee;
			struct sockaddr_in offender;
		} header;

		memset(&header, 0, sizeof(header));
		header.ee = ee;
		error.offender.family = DARWIN_UML_HSOCK_INET;
		hostsock_to_linux(&error.offender,
				  (struct sockaddr *)&header.offender);
		put_cmsg(msg, SOL_IP, IP_RECVERR, sizeof(header), &header);
	}
	msg->msg_flags |= MSG_ERRQUEUE;
	return copied;
}

static int hostsock_recvmsg(struct socket *sock, struct msghdr *msg,
			    size_t length, int flags)
{
	struct darwin_hostsock *hs = hostsock_of(sock);
	struct darwin_uml_hsock_address from;
	unsigned int host_flags = hostsock_message_flags(flags);
	long timeout;
	size_t copied = 0;
	size_t capacity;
	void *buffer;
	long result = 0;

	if (hostsock_demoted(hs))
		return hs->guest_ops->recvmsg(sock, msg, length, flags);
	if (flags & MSG_ERRQUEUE)
		return hs->icmp ? hostsock_recv_error(hs, msg, length) : -EAGAIN;
	if (!test_bit(HOSTSOCK_USED, &hs->flags)) {
		/* Nothing was ever sent or bound on the host: an unconnected
		 * stream reads nothing, a datagram socket waits as Linux's. */
		if (sock->type == SOCK_STREAM)
			return -ENOTCONN;
		if (!hostsock_use(hs))
			return hs->guest_ops->recvmsg(sock, msg, length, flags);
	}

	timeout = sock_rcvtimeo(sock->sk, flags & MSG_DONTWAIT);
	capacity = sock->type == SOCK_DGRAM ? HOSTSOCK_CHUNK :
		min_t(size_t, max_t(size_t, length, 1), HOSTSOCK_CHUNK);
	buffer = kvmalloc(capacity, GFP_KERNEL);
	if (!buffer)
		return -ENOMEM;

	for (;;) {
		int generation = atomic_read(&hs->generation);
		unsigned int received_flags = 0;
		unsigned long whole = 0;
		size_t want = min_t(size_t, length - copied, capacity);

		if (sock->type == SOCK_DGRAM)
			want = capacity;
		result = darwin_uml_hsock_receive(hs->id, buffer, want,
						  host_flags,
						  sock->type == SOCK_DGRAM ||
						  msg->msg_name ? &from : NULL,
						  &received_flags, &whole);
		if (result > 0 && !(flags & MSG_PEEK) &&
		    hostsock_filter_receive(hs, sock->type == SOCK_DGRAM ?
					    &from : NULL, result)) {
			/* The guest's firewall drops a datagram; a stream it
			 * refuses is reset. */
			if (sock->type == SOCK_DGRAM)
				continue;
			darwin_uml_hsock_shutdown(hs->id, 2);
			result = -ECONNRESET;
			break;
		}
		if (result >= 0) {
			size_t take = min_t(size_t, result, length - copied);

			if (copy_to_iter(buffer, take, &msg->msg_iter) != take) {
				result = -EFAULT;
				break;
			}
			copied += take;
			if (sock->type == SOCK_DGRAM) {
				if ((size_t)result > take || whole > take ||
				    (received_flags &
				     DARWIN_UML_HSOCK_MSG_TRUNCATED))
					msg->msg_flags |= MSG_TRUNC;
				if (flags & MSG_TRUNC)
					copied = max_t(size_t, whole, result);
				if (msg->msg_name) {
					if (from.family == 0)
						from.family = hostsock_family(sock);
					msg->msg_namelen = hostsock_to_linux(
						&from, msg->msg_name);
				}
				break;
			}
			if (result == 0 || !(flags & MSG_WAITALL) ||
			    (flags & MSG_PEEK) || copied >= length)
				break;
			continue;
		}
		if (result != -EAGAIN)
			break;
		result = hostsock_wait(hs, DARWIN_UML_HSOCK_READABLE |
				       DARWIN_UML_HSOCK_READ_HANGUP, &timeout,
				       generation);
		if (result)
			break;
	}
	kvfree(buffer);
	if (copied > 0)
		return copied;
	return result < 0 ? result : 0;
}

static struct darwin_hostsock *hostsock_create(struct socket *sock, int id)
{
	struct darwin_hostsock *hs = kzalloc(sizeof(*hs), GFP_KERNEL);
	const struct proto_ops *guest_ops = sock->ops;

	if (!hs)
		return NULL;
	hs->client.event = hostsock_event;
	hs->ops = *guest_ops;
	hs->guest_ops = guest_ops;
	hs->sock = sock;
	hs->id = id;
	mutex_init(&hs->lock);
	hs->ops.release = hostsock_release;
	hs->ops.bind = hostsock_bind;
	hs->ops.connect = hostsock_connect;
	hs->ops.accept = hostsock_accept;
	hs->ops.getname = hostsock_getname;
	hs->ops.poll = hostsock_poll;
	hs->ops.ioctl = hostsock_ioctl;
#ifdef CONFIG_COMPAT
	hs->ops.compat_ioctl = NULL;
#endif
	hs->ops.listen = hostsock_listen;
	hs->ops.shutdown = hostsock_shutdown;
	hs->ops.setsockopt = hostsock_setsockopt;
	hs->ops.getsockopt = hostsock_getsockopt;
	hs->ops.sendmsg = hostsock_sendmsg;
	hs->ops.recvmsg = hostsock_recvmsg;
	hs->ops.mmap = sock_no_mmap;
	/* Splicing reads through recvmsg; the protocol's own fast paths read
	 * the shadow's queues, which stay empty. */
	hs->ops.splice_read = NULL;
	hs->ops.splice_eof = NULL;
	hs->ops.set_peek_off = NULL;
	hs->ops.peek_len = NULL;
	hs->ops.read_sock = NULL;
	hs->ops.read_skb = NULL;
	hs->ops.sendmsg_locked = NULL;
	hs->ops.set_rcvlowat = NULL;
	if (darwin_hostsock_register(id, &hs->client)) {
		kfree(hs);
		return NULL;
	}
	set_bit(SOCK_CUSTOM_SOCKOPT, &sock->flags);
	WRITE_ONCE(sock->ops, &hs->ops);
	return hs;
}

void darwin_hostsock_attach(struct socket *sock, int family, int type,
			    int protocol, int kern)
{
	struct darwin_hostsock *hs;
	int host_type;
	int id;

	if (!READ_ONCE(darwin_hostsock_ready) || kern || !sock->sk)
		return;
	if (family != AF_INET && family != AF_INET6)
		return;
	if (!net_eq(sock_net(sock->sk), &init_net))
		return;
	if (type == SOCK_STREAM &&
	    (protocol == 0 || protocol == IPPROTO_TCP))
		host_type = DARWIN_UML_HSOCK_STREAM;
	else if (type == SOCK_DGRAM &&
		 (protocol == 0 || protocol == IPPROTO_UDP))
		host_type = DARWIN_UML_HSOCK_DGRAM;
	/* A ping socket; the protocol has checked ping_group_range. */
	else if (type == SOCK_DGRAM &&
		 protocol == (family == AF_INET6 ? IPPROTO_ICMPV6 : IPPROTO_ICMP))
		host_type = DARWIN_UML_HSOCK_ICMP;
	else
		return;
	id = darwin_uml_hsock_open(family == AF_INET6 ?
				   DARWIN_UML_HSOCK_INET6 :
				   DARWIN_UML_HSOCK_INET, host_type);
	if (id < 0)
		return;
	hs = hostsock_create(sock, id);
	if (!hs) {
		darwin_uml_hsock_close(id);
		return;
	}
	hs->icmp = host_type == DARWIN_UML_HSOCK_ICMP;
}

static int __init darwin_hostsock_init(void)
{
	enum darwin_net_mode mode = darwin_net_mode();
	bool attach = mode == DARWIN_NET_MODE_HOST ||
		      (mode == DARWIN_NET_MODE_UNSET && darwin_hostsock_enable);
	int descriptor;
	int irq;

	if (!attach && mode != DARWIN_NET_MODE_TPROXY)
		return 0;
	descriptor = darwin_uml_hsock_irq_fd();
	if (descriptor < 0) {
		pr_warn("Darwin host sockets: the host offers none (%d)\n",
			descriptor);
		return 0;
	}
	irq = um_request_irq(UM_IRQ_ALLOC, descriptor, IRQ_READ,
			     darwin_hostsock_interrupt, 0, "darwin-hostsock",
			     NULL);
	if (irq < 0) {
		pr_warn("Darwin host sockets: no interrupt (%d)\n", irq);
		return 0;
	}
	darwin_hostsock_user_network = !IS_ENABLED(CONFIG_UML_DARWIN_HOST_NETWORK) ||
				       darwin_uml_hnet_irq_fd() < 0;
	WRITE_ONCE(darwin_hostsock_started, true);
	if (!attach)
		return 0;
	WRITE_ONCE(darwin_hostsock_ready, true);
	pr_info("Darwin host sockets: TCP, UDP and ping use the host's sockets\n");
	return 0;
}
/* Before the host network's late initcall, whose proxy needs them. */
device_initcall(darwin_hostsock_init);
