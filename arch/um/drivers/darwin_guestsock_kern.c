// SPDX-License-Identifier: GPL-2.0
/*
 * Darwin guest sockets: TCP and UDP sockets of the guest's own network stack
 * that the host opens and carries the bytes of, as a Linux user of the
 * guest.  The host uses them to reach the network the way that user's own
 * sockets would: through the guest's routing (a VPN's user ranges among
 * it), its firewall and its per-user programs.
 *
 * The socket is created and connected under credentials of the user (its
 * user and group, no supplementary groups, no capabilities): its sk_uid is
 * the user's, the cgroup programs that decide whether the user may open
 * (run here as inet_create runs them for a user's socket) and connect a
 * socket see the user, and it has a file whose credentials are the user's,
 * which netfilter's owner matches read.  It is a kernel socket, which
 * SELinux labels with the kernel's context and checks nothing on, so the
 * guest's policy need not grant the kernel's domain sockets.  It lives in
 * the initial network namespace.
 *
 * An inbound socket (DARWIN_UML_GSOCK_INBOUND) is no user's: it carries a
 * peer of the host into the guest, as the host's port forwards do.  It is
 * the tproxy proxy's socket in its own namespace, bound to the peer's
 * address and connected to the guest's address through hostnet0
 * (darwin_hostnet_inbound_socket()), so the guest receives the connection
 * or datagrams as it receives the network's.
 *
 * The host queues an open; this driver reads the request, opens and
 * connects the socket and reports the connect's end, then moves bytes both
 * ways, passes on each side's end of stream, and closes once both ended or
 * either side failed (kernel/common/abi/darwin_uml_network.h).  Each
 * socket's work runs on one worker at a time.
 */

#include <linux/bpf-cgroup.h>
#include <linux/cred.h>
#include <linux/file.h>
#include <linux/in.h>
#include <linux/in6.h>
#include <linux/init.h>
#include <linux/interrupt.h>
#include <linux/kref.h>
#include <linux/net.h>
#include <linux/slab.h>
#include <linux/uidgid.h>
#include <linux/workqueue.h>
#include <linux/xarray.h>
#include <net/darwin_hostnet.h>
#include <net/sock.h>
#include <net/tcp.h>
#include <darwin_guestsock.h>
#include <irq_kern.h>

static_assert(sizeof(struct darwin_uml_gsock_request) == 68);

#define GSOCK_EVENTS 64
#define GSOCK_BUFFER (64 * 1024)
/* Rounds of one socket's work before it lets another run. */
#define GSOCK_ROUNDS 16

enum gsock_state {
	GSOCK_CONNECTING,
	GSOCK_OPEN,
	GSOCK_CLOSED,
};

struct gsock {
	struct kref ref;
	int id;
	bool stream;
	enum gsock_state state;
	/* Set from the interrupt; the work acts on it. */
	bool hangup;
	bool host_eof;
	bool peer_eof;
	/* The host heard the peer's end of stream, and the socket's close. */
	bool shut;
	bool ended;
	const struct cred *cred;
	struct file *file;
	struct socket *sock;
	struct work_struct work;
	struct work_struct free_work;
	struct rcu_head rcu;
	/* Bytes from the host for the peer, and from the peer for the host. */
	u8 *up;
	unsigned int up_offset, up_length;
	u8 *down;
	unsigned int down_offset, down_length;
};

struct gsock_open {
	struct list_head node;
	int id;
};

static DEFINE_XARRAY(gsock_ids);
static struct workqueue_struct *gsock_wq;
static DEFINE_SPINLOCK(gsock_opens_lock);
static LIST_HEAD(gsock_opens);
static struct work_struct gsock_open_work;

static void gsock_free(struct work_struct *work)
{
	struct gsock *g = container_of(work, struct gsock, free_work);

	if (g->file) {
		write_lock_bh(&g->sock->sk->sk_callback_lock);
		g->sock->sk->sk_user_data = NULL;
		write_unlock_bh(&g->sock->sk->sk_callback_lock);
		fput(g->file);
	}
	put_cred(g->cred);
	kvfree(g->up);
	kvfree(g->down);
	kfree_rcu(g, rcu);
}

static void gsock_release(struct kref *ref)
{
	struct gsock *g = container_of(ref, struct gsock, ref);

	queue_work(system_wq, &g->free_work);
}

static void gsock_put(struct gsock *g)
{
	kref_put(&g->ref, gsock_release);
}

static void gsock_kick(struct gsock *g)
{
	if (!kref_get_unless_zero(&g->ref))
		return;
	if (!queue_work(gsock_wq, &g->work))
		gsock_put(g);
}

/* Closes the socket: the host hears `error` (0 for an orderly close), and
 * the table lets the socket go. */
static void gsock_close(struct gsock *g, int error)
{
	if (g->state == GSOCK_CLOSED)
		return;
	if (g->state == GSOCK_CONNECTING)
		darwin_uml_gsock_connected(g->id, error ? error : -ECONNABORTED);
	else if (!g->ended)
		darwin_uml_gsock_end(g->id, error);
	g->ended = true;
	g->state = GSOCK_CLOSED;
	if (error && g->sock)
		sock_no_linger(g->sock->sk);
	if (xa_erase(&gsock_ids, g->id))
		gsock_put(g);
}

static void gsock_sock_event(struct sock *sk)
{
	struct gsock *g;

	read_lock_bh(&sk->sk_callback_lock);
	g = sk->sk_user_data;
	if (g)
		gsock_kick(g);
	read_unlock_bh(&sk->sk_callback_lock);
}

static void gsock_write_space(struct sock *sk)
{
	if (sk->sk_socket && sk_stream_is_writeable(sk))
		clear_bit(SOCK_NOSPACE, &sk->sk_socket->flags);
	gsock_sock_event(sk);
}

/* Moves bytes both ways until neither side gives or takes more. */
static void gsock_relay(struct gsock *g)
{
	unsigned int rounds = GSOCK_ROUNDS;
	bool progress;

	do {
		struct kvec vec;
		long result;

		progress = false;
		/* The host's bytes to the peer. */
		if (!g->up_length && !g->host_eof) {
			result = darwin_uml_gsock_read(g->id, g->up, GSOCK_BUFFER);
			if (result > 0) {
				g->up_offset = 0;
				g->up_length = result;
				progress = true;
			} else if (result == 0) {
				g->host_eof = true;
				progress = true;
				if (g->stream)
					kernel_sock_shutdown(g->sock, SHUT_WR);
			} else if (result != -EAGAIN) {
				gsock_close(g, result);
				return;
			}
		}
		if (g->up_length) {
			struct msghdr msg = { .msg_flags = MSG_DONTWAIT |
						MSG_NOSIGNAL };

			vec.iov_base = g->up + g->up_offset;
			vec.iov_len = g->up_length;
			result = kernel_sendmsg(g->sock, &msg, &vec, 1,
						vec.iov_len);
			if (result > 0 && g->stream) {
				g->up_offset += result;
				g->up_length -= result;
				progress = true;
			} else if (result >= 0 || (!g->stream &&
						   result != -EAGAIN)) {
				/* A datagram goes whole or not at all. */
				g->up_length = 0;
				progress = true;
			} else if (result != -EAGAIN) {
				gsock_close(g, result);
				return;
			}
		}
		/* The peer's bytes to the host. */
		if (!g->down_length && !g->peer_eof) {
			struct msghdr msg = { .msg_flags = MSG_DONTWAIT };

			vec.iov_base = g->down;
			vec.iov_len = GSOCK_BUFFER;
			result = kernel_recvmsg(g->sock, &msg, &vec, 1,
						vec.iov_len, MSG_DONTWAIT);
			if (result > 0 || (result == 0 && !g->stream)) {
				g->down_offset = 0;
				g->down_length = result;
				progress = true;
				if (!result)
					continue;
			} else if (result == 0) {
				g->peer_eof = true;
				progress = true;
			} else if (result != -EAGAIN) {
				gsock_close(g, result);
				return;
			}
		}
		if (g->down_length) {
			result = darwin_uml_gsock_write(g->id,
							g->down + g->down_offset,
							g->down_length);
			if (result > 0) {
				g->down_offset += result;
				g->down_length -= result;
				if (!g->stream)
					g->down_length = 0;
				progress = true;
			} else if (result != -EAGAIN) {
				gsock_close(g, result);
				return;
			}
		}
		if (g->peer_eof && !g->down_length && !g->shut) {
			/* The host's side stops sending once it wrote all. */
			darwin_uml_gsock_shutdown(g->id);
			g->shut = true;
		}
		if (g->stream && g->peer_eof && g->host_eof &&
		    !g->up_length && !g->down_length) {
			gsock_close(g, 0);
			return;
		}
	} while (progress && --rounds);
	if (progress)
		gsock_kick(g);
}

static void gsock_work(struct work_struct *work)
{
	struct gsock *g = container_of(work, struct gsock, work);

	if (g->state == GSOCK_CLOSED)
		goto out;
	if (READ_ONCE(g->hangup)) {
		gsock_close(g, g->state == GSOCK_CONNECTING ? -ECONNABORTED : 0);
		goto out;
	}
	if (g->state == GSOCK_CONNECTING) {
		struct sock *sk = g->sock->sk;
		int error = sock_error(sk);

		if (error) {
			gsock_close(g, -error);
			goto out;
		}
		if (sk->sk_state != TCP_ESTABLISHED)
			goto out;
		g->state = GSOCK_OPEN;
		darwin_uml_gsock_connected(g->id, 0);
	}
	gsock_relay(g);
out:
	gsock_put(g);
}

/* Credentials of Linux user `uid`, its group the same number, with no
 * supplementary groups and no capabilities. */
static const struct cred *gsock_cred(u32 uid)
{
	struct cred *cred = prepare_kernel_cred(&init_task);
	kuid_t user = make_kuid(&init_user_ns, uid);
	kgid_t group = make_kgid(&init_user_ns, uid);

	if (!cred)
		return NULL;
	if (!uid_valid(user) || !gid_valid(group)) {
		put_cred(cred);
		return NULL;
	}
	cred->uid = cred->euid = cred->suid = cred->fsuid = user;
	cred->gid = cred->egid = cred->sgid = cred->fsgid = group;
	cred->cap_inheritable = CAP_EMPTY_SET;
	cred->cap_permitted = CAP_EMPTY_SET;
	cred->cap_effective = CAP_EMPTY_SET;
	cred->cap_bset = CAP_EMPTY_SET;
	cred->cap_ambient = CAP_EMPTY_SET;
	return cred;
}

static int gsock_address(const struct darwin_uml_hsock_address *peer,
			 struct sockaddr_storage *address)
{
	memset(address, 0, sizeof(*address));
	if (peer->family == DARWIN_UML_HSOCK_INET) {
		struct sockaddr_in *in = (struct sockaddr_in *)address;

		in->sin_family = AF_INET;
		in->sin_port = peer->port;
		memcpy(&in->sin_addr, peer->address, 4);
		return sizeof(*in);
	}
	if (peer->family == DARWIN_UML_HSOCK_INET6) {
		struct sockaddr_in6 *in6 = (struct sockaddr_in6 *)address;

		in6->sin6_family = AF_INET6;
		in6->sin6_port = peer->port;
		in6->sin6_flowinfo = peer->flowinfo;
		in6->sin6_scope_id = peer->scope_id;
		memcpy(&in6->sin6_addr, peer->address, 16);
		return sizeof(*in6);
	}
	return -EAFNOSUPPORT;
}

/* Opens and connects the socket the host asks for as `id`. */
static void gsock_open(int id)
{
	struct darwin_uml_gsock_request request;
	struct sockaddr_storage address;
	const struct cred *old = NULL;
	struct socket *sock;
	struct file *file;
	struct gsock *g;
	bool inbound;
	int length;
	int error;

	error = darwin_uml_gsock_request(id, &request);
	if (error)
		return;
	inbound = request.flags & DARWIN_UML_GSOCK_INBOUND;
	length = inbound ? 0 : gsock_address(&request.peer, &address);
	if (length < 0 || (request.flags & ~DARWIN_UML_GSOCK_INBOUND) ||
	    (request.type != DARWIN_UML_HSOCK_STREAM &&
	     request.type != DARWIN_UML_HSOCK_DGRAM)) {
		darwin_uml_gsock_connected(id, -EINVAL);
		return;
	}
	g = kzalloc(sizeof(*g), GFP_KERNEL);
	if (!g) {
		darwin_uml_gsock_connected(id, -ENOMEM);
		return;
	}
	kref_init(&g->ref);
	g->id = id;
	g->stream = request.type == DARWIN_UML_HSOCK_STREAM;
	INIT_WORK(&g->work, gsock_work);
	INIT_WORK(&g->free_work, gsock_free);
	g->cred = inbound ? NULL : gsock_cred(request.uid);
	g->up = kvmalloc(GSOCK_BUFFER, GFP_KERNEL);
	g->down = kvmalloc(GSOCK_BUFFER, GFP_KERNEL);
	if ((!inbound && !g->cred) || !g->up || !g->down) {
		darwin_uml_gsock_connected(id, inbound || g->cred ? -ENOMEM :
					   -EINVAL);
		gsock_put(g);
		return;
	}
	if (xa_insert(&gsock_ids, id, g, GFP_KERNEL)) {
		darwin_uml_gsock_connected(id, -EBUSY);
		gsock_put(g);
		return;
	}

	if (inbound) {
		/* The proxy's stand-in for the host's peer. */
		length = darwin_hostnet_inbound_socket(g->stream,
						       &request.source,
						       request.peer.port, &sock,
						       &address);
		error = min(length, 0);
	} else {
		/* The socket, its file and its connect are the user's. */
		old = override_creds(g->cred);
		error = sock_create_kern(&init_net, address.ss_family,
					 g->stream ? SOCK_STREAM : SOCK_DGRAM,
					 g->stream ? IPPROTO_TCP : IPPROTO_UDP,
					 &sock);
		if (!error) {
			error = BPF_CGROUP_RUN_PROG_INET_SOCK(sock->sk);
			if (error)
				sock_release(sock);
		}
	}
	if (!error) {
		file = sock_alloc_file(sock, O_NONBLOCK, NULL);
		if (IS_ERR(file)) {
			error = PTR_ERR(file);
		} else {
			struct sock *sk = sock->sk;

			g->file = file;
			g->sock = sock;
			write_lock_bh(&sk->sk_callback_lock);
			sk->sk_user_data = g;
			sk->sk_data_ready = gsock_sock_event;
			sk->sk_state_change = gsock_sock_event;
			sk->sk_write_space = gsock_write_space;
			write_unlock_bh(&sk->sk_callback_lock);
			error = kernel_connect(sock, (struct sockaddr *)&address,
					       length, O_NONBLOCK);
		}
	}
	if (old)
		revert_creds(old);

	if (error == -EINPROGRESS) {
		gsock_kick(g);
		return;
	}
	if (error) {
		gsock_close(g, error);
		return;
	}
	g->state = GSOCK_OPEN;
	darwin_uml_gsock_connected(id, 0);
	gsock_kick(g);
}

static void gsock_open_all(struct work_struct *work)
{
	LIST_HEAD(opens);
	struct gsock_open *open, *next;

	spin_lock_irq(&gsock_opens_lock);
	list_splice_init(&gsock_opens, &opens);
	spin_unlock_irq(&gsock_opens_lock);
	list_for_each_entry_safe(open, next, &opens, node) {
		list_del(&open->node);
		gsock_open(open->id);
		kfree(open);
	}
}

static irqreturn_t gsock_interrupt(int irq, void *data)
{
	struct darwin_uml_hsock_event events[GSOCK_EVENTS];
	bool opened = false;
	int count;
	int i;

	count = darwin_uml_gsock_events(events, ARRAY_SIZE(events));
	if (count <= 0)
		return IRQ_NONE;
	rcu_read_lock();
	for (i = 0; i < count; i++) {
		struct gsock *g;

		if (events[i].ready & DARWIN_UML_GSOCK_OPEN) {
			struct gsock_open *open = kmalloc(sizeof(*open),
							  GFP_ATOMIC);

			if (!open) {
				darwin_uml_gsock_connected(events[i].socket,
							   -ENOMEM);
				continue;
			}
			open->id = events[i].socket;
			spin_lock(&gsock_opens_lock);
			list_add_tail(&open->node, &gsock_opens);
			spin_unlock(&gsock_opens_lock);
			opened = true;
			continue;
		}
		g = xa_load(&gsock_ids, events[i].socket);
		if (!g)
			continue;
		if (events[i].ready & DARWIN_UML_GSOCK_HANGUP)
			WRITE_ONCE(g->hangup, true);
		gsock_kick(g);
	}
	rcu_read_unlock();
	if (opened)
		queue_work(gsock_wq, &gsock_open_work);
	return IRQ_HANDLED;
}

static int __init darwin_guestsock_init(void)
{
	int descriptor = darwin_uml_gsock_irq_fd();
	int irq;

	if (descriptor < 0)
		return 0;
	gsock_wq = alloc_workqueue("darwin-guestsock", WQ_UNBOUND, 0);
	if (!gsock_wq)
		return -ENOMEM;
	INIT_WORK(&gsock_open_work, gsock_open_all);
	irq = um_request_irq(UM_IRQ_ALLOC, descriptor, IRQ_READ,
			     gsock_interrupt, 0, "darwin-guestsock", NULL);
	if (irq < 0) {
		pr_warn("Darwin guest sockets: no interrupt (%d)\n", irq);
		return 0;
	}
	pr_info("Darwin guest sockets: the host may open sockets as a guest user\n");
	return 0;
}
late_initcall(darwin_guestsock_init);
