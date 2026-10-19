// SPDX-License-Identifier: GPL-2.0

#include <errno.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <string.h>
#include <sys/event.h>
#include <unistd.h>
#include <irq_user.h>
#include <os.h>
#include "irq.h"

#define DARWIN_MAX_EVENTS 64
#define DARWIN_NOTIFICATION_BATCH 16
#define DARWIN_NOTIFICATION_STOP_IDENT 1
#define DARWIN_EVENT_READ 1
#define DARWIN_EVENT_WRITE 2

struct watched_fd {
	int fd;
	int events;
	void *data;
	/* Darwin's O_ASYNC: readiness also ends CPU0's idle wait. */
	int notify;
};

static struct watched_fd watched[DARWIN_MAX_EVENTS];
static struct watched_fd triggered[DARWIN_MAX_EVENTS];
static int watched_count;
/* Orders the registry against callers that hold no kernel IRQ lock. */
static pthread_mutex_t watched_lock = PTHREAD_MUTEX_INITIALIZER;
static int notification_kqueue = -1;
static int dispatch_kqueue = -1;
static pthread_mutex_t idle_waiter_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t idle_waiter_ready = PTHREAD_COND_INITIALIZER;
static pthread_t idle_waiter;
static pthread_t notification_worker;
static int idle_waiter_valid;
static int notification_worker_joinable;
static int notification_stopping;

static void wake_signal_handler(int signal)
{
	(void)signal;
}

static void *notification_thread(void *unused)
{
	struct kevent events[DARWIN_NOTIFICATION_BATCH];
	sigset_t blocked;

	(void)unused;
	os_set_thread_name("uml-irq-notify");
	/* This helper is created before Darwin switches UML to cooperative
	 * timers.  Never let the process-wide ITIMER_REAL select it as the
	 * recipient: the guest clock must run on the UML kernel/idle thread.
	 */
	sigemptyset(&blocked);
	sigaddset(&blocked, SIGALRM);
	(void)pthread_sigmask(SIG_BLOCK, &blocked, NULL);
	for (;;) {
		pthread_t target;
		int have_target;
		int count;
		int index;

		count = kevent(notification_kqueue, NULL, 0, events,
			       DARWIN_NOTIFICATION_BATCH, NULL);
		if (count < 0) {
			if (errno == EINTR)
				continue;
			return NULL;
		}
		for (index = 0; index < count; index++)
			if (events[index].filter == EVFILT_USER &&
			    events[index].ident == DARWIN_NOTIFICATION_STOP_IDENT)
				return NULL;
		pthread_mutex_lock(&idle_waiter_lock);
		/* Keep the wake until an idle carrier can dispatch it.  Dispatch has
		 * its own kqueue, so this helper never consumes the guest IRQ edge.
		 */
		while (!idle_waiter_valid && !notification_stopping)
			pthread_cond_wait(&idle_waiter_ready, &idle_waiter_lock);
		if (notification_stopping) {
			pthread_mutex_unlock(&idle_waiter_lock);
			return NULL;
		}
		have_target = idle_waiter_valid;
		target = idle_waiter;
		if (have_target)
			(void)pthread_kill(target, SIGUSR2);
		pthread_mutex_unlock(&idle_waiter_lock);
	}
}

static int update_filter(int queue, int fd, short filter, int add, void *data)
{
	struct kevent change;
	int result;

	if (queue < 0)
		return 0;
	/* Delete/add also rearms an unchanged ready descriptor, matching
	 * EPOLL_CTL_MOD.  EV_CLEAR matches UML's EPOLLET registration: a
	 * nested IRQ dispatch must not spin on data its outer handler owns.
	 */
	EV_SET(&change, (uintptr_t)fd, filter, EV_DELETE, 0, 0, NULL);
	result = kevent(queue, &change, 1, NULL, 0, NULL);
	if (result < 0 && errno != ENOENT)
		return -errno;
	if (!add)
		return 0;
	EV_SET(&change, (uintptr_t)fd, filter,
	       EV_ADD | EV_ENABLE | EV_CLEAR, 0, 0, data);
	return kevent(queue, &change, 1, NULL, 0, NULL) < 0 ? -errno : 0;
}

/* The dispatch queue keeps every registered edge, so nothing that arrives
 * while a descriptor's notification is off is lost: CPU0 dispatches it at
 * its next poll.  Only the notification queue follows `notify'.
 */
static int update_registration(int fd, int events, void *data, int notify)
{
	int queues[] = { dispatch_kqueue, notification_kqueue };
	unsigned int index;
	int error;

	for (index = 0; index < sizeof(queues) / sizeof(queues[0]); index++) {
		int wanted = queues[index] == dispatch_kqueue || notify ?
			events : 0;

		error = update_filter(queues[index], fd, EVFILT_READ,
				      wanted & DARWIN_EVENT_READ, data);
		if (error == 0)
			error = update_filter(queues[index], fd, EVFILT_WRITE,
					      wanted & DARWIN_EVENT_WRITE, data);
		if (error < 0)
			return error;
	}
	return 0;
}

/*
 * Linux UML asks for SIGIO with O_ASYNC, and a system suspend clears it on
 * every descriptor that is not a wake source, so that only a wake source
 * interrupts the suspended CPU's sleep.  Darwin's SIGIO is the notification
 * thread, so a descriptor's O_ASYNC is its registration on that thread's
 * queue.  Clearing it removes the registration; setting it adds it back
 * with the descriptor's current events, and an edge that is already ready
 * then notifies at once.  A descriptor that has no registration yet gets
 * one with notification on, as the IRQ core sets O_ASYNC before registering.
 */
int darwin_irq_set_notification(int fd, int notify)
{
	int index;
	int error = 0;

	pthread_mutex_lock(&watched_lock);
	for (index = 0; index < watched_count; index++) {
		struct watched_fd *entry = &watched[index];

		if (entry->fd != fd)
			continue;
		if (entry->notify != notify) {
			error = update_filter(notification_kqueue, fd,
					      EVFILT_READ,
					      notify ? entry->events &
						DARWIN_EVENT_READ : 0,
					      entry->data);
			if (error == 0)
				error = update_filter(notification_kqueue, fd,
						      EVFILT_WRITE,
						      notify ? entry->events &
							DARWIN_EVENT_WRITE : 0,
						      entry->data);
		}
		if (error == 0)
			entry->notify = notify;
		break;
	}
	pthread_mutex_unlock(&watched_lock);
	return error;
}

/*
 * True when a descriptor that still notifies, which during a system suspend
 * means a wake source, has input waiting.  This is a level check: an idle
 * sleep that ended for anything else, such as a host signal or an edge the
 * notification thread collected before the suspend cleared its descriptor,
 * finds nothing here.
 */
int os_irq_wake_pending(void)
{
	int index;
	int pending = 0;

	pthread_mutex_lock(&watched_lock);
	for (index = 0; index < watched_count && !pending; index++) {
		struct pollfd descriptor = {
			.fd = watched[index].fd,
			.events = POLLIN,
		};

		if (!watched[index].notify ||
		    !(watched[index].events & DARWIN_EVENT_READ))
			continue;
		pending = poll(&descriptor, 1, 0) > 0 &&
			(descriptor.revents & (POLLIN | POLLHUP | POLLERR));
	}
	pthread_mutex_unlock(&watched_lock);
	return pending;
}

void darwin_irq_idle_begin(sigset_t *previous_mask)
{
	sigset_t block;

	sigemptyset(&block);
	sigaddset(&block, SIGUSR2);
	if (pthread_sigmask(SIG_BLOCK, &block, previous_mask) != 0)
		panic("Darwin: unable to block the IRQ wake signal");
	pthread_mutex_lock(&idle_waiter_lock);
	idle_waiter = pthread_self();
	idle_waiter_valid = 1;
	pthread_cond_signal(&idle_waiter_ready);
	pthread_mutex_unlock(&idle_waiter_lock);
}

void darwin_irq_idle_end(const sigset_t *previous_mask)
{
	pthread_mutex_lock(&idle_waiter_lock);
	idle_waiter_valid = 0;
	pthread_mutex_unlock(&idle_waiter_lock);
	if (pthread_sigmask(SIG_SETMASK, previous_mask, NULL) != 0)
		panic("Darwin: unable to restore the IRQ wake signal mask");
}

void *os_epoll_get_data_pointer(int index)
{
	return triggered[index].data;
}

int os_epoll_triggered(int index, int events)
{
	return triggered[index].events & events;
}

int os_event_mask(enum um_irq_type type)
{
	return type == IRQ_READ ? DARWIN_EVENT_READ : DARWIN_EVENT_WRITE;
}

int os_setup_epoll(void)
{
	struct sigaction action = { };
	struct kevent stop_event;
	int index;
	int error;

	if (notification_kqueue >= 0)
		return 0;
	action.sa_handler = wake_signal_handler;
	sigemptyset(&action.sa_mask);
	/* SIGUSR2 is a wake edge for the idle pselect(), not work to run from a
	 * signal frame.  It must interrupt that wait so the idle kernel context
	 * can poll and deliver descriptor IRQs.
	 */
	action.sa_flags = 0;
	if (sigaction(SIGUSR2, &action, NULL) < 0)
		return -errno;
	notification_kqueue = kqueue();
	if (notification_kqueue < 0)
		return -errno;
	EV_SET(&stop_event, DARWIN_NOTIFICATION_STOP_IDENT, EVFILT_USER,
	       EV_ADD | EV_CLEAR, 0, 0, NULL);
	if (kevent(notification_kqueue, &stop_event, 1, NULL, 0, NULL) < 0) {
		error = -errno;
		close(notification_kqueue);
		notification_kqueue = -1;
		return error;
	}
	dispatch_kqueue = kqueue();
	if (dispatch_kqueue < 0) {
		error = -errno;
		close(notification_kqueue);
		notification_kqueue = -1;
		return error;
	}
	/* Preserve registrations made before the common IRQ layer starts. */
	pthread_mutex_lock(&watched_lock);
	for (index = 0; index < watched_count; index++) {
		error = update_registration(watched[index].fd,
					    watched[index].events, watched[index].data,
					    watched[index].notify);
		if (error < 0) {
			pthread_mutex_unlock(&watched_lock);
			close(dispatch_kqueue);
			dispatch_kqueue = -1;
			close(notification_kqueue);
			notification_kqueue = -1;
			return error;
		}
	}
	pthread_mutex_unlock(&watched_lock);
	pthread_mutex_lock(&idle_waiter_lock);
	notification_stopping = 0;
	pthread_mutex_unlock(&idle_waiter_lock);
	error = pthread_create(&notification_worker, NULL,
			       notification_thread, NULL);
	if (error != 0) {
		close(dispatch_kqueue);
		dispatch_kqueue = -1;
		close(notification_kqueue);
		notification_kqueue = -1;
		return -error;
	}
	notification_worker_joinable = 1;
	return 0;
}

int os_waiting_for_events_epoll(void)
{
	struct kevent events[DARWIN_MAX_EVENTS];
	const struct timespec immediate = { 0, 0 };
	int count;
	int index;

	if (dispatch_kqueue < 0)
		return 0;
	count = kevent(dispatch_kqueue, NULL, 0, events,
		       DARWIN_MAX_EVENTS, &immediate);
	if (count < 0)
		return errno == EINTR ? 0 : -errno;
	for (index = 0; index < count; index++) {
		triggered[index] = (struct watched_fd) {
			.fd = (int)events[index].ident,
			.events = events[index].filter == EVFILT_READ ?
				DARWIN_EVENT_READ : DARWIN_EVENT_WRITE,
			.data = events[index].udata,
		};
	}
	return count;
}

static int modify_watched(int events, int fd, void *data)
{
	int index;

	for (index = 0; index < watched_count; index++) {
		struct watched_fd *entry = &watched[index];

		if (entry->fd == fd) {
			int result = update_registration(fd, events, data,
							 entry->notify);

			if (result < 0) {
				(void)update_registration(fd, entry->events,
							  entry->data,
							  entry->notify);
				return result;
			}
			entry->events = events;
			entry->data = data;
			return 0;
		}
	}
	return -ENOENT;
}

int os_add_epoll_fd(int events, int fd, void *data)
{
	int result;

	pthread_mutex_lock(&watched_lock);
	result = modify_watched(events, fd, data);
	if (result != -ENOENT)
		goto out;
	result = -ENOSPC;
	if (watched_count >= DARWIN_MAX_EVENTS)
		goto out;
	result = update_registration(fd, events, data, 1);
	if (result < 0) {
		(void)update_registration(fd, 0, NULL, 0);
		goto out;
	}
	watched[watched_count++] = (struct watched_fd) {
		.fd = fd, .events = events, .data = data, .notify = 1,
	};
out:
	pthread_mutex_unlock(&watched_lock);
	return result;
}

int os_del_epoll_fd(int fd)
{
	int index;
	int result = -ENOENT;

	pthread_mutex_lock(&watched_lock);
	for (index = 0; index < watched_count; index++) {
		if (watched[index].fd == fd) {
			(void)update_registration(fd, 0, NULL, 0);
			memmove(&watched[index], &watched[index + 1],
				(size_t)(watched_count - index - 1) *
					sizeof(watched[0]));
			watched_count--;
			result = 0;
			break;
		}
	}
	pthread_mutex_unlock(&watched_lock);
	return result;
}

void os_set_ioignore(void)
{
	signal(SIGIO, SIG_IGN);
}

void os_close_epoll_fd(void)
{
	struct kevent stop_event;
	int error;

	pthread_mutex_lock(&watched_lock);
	watched_count = 0;
	pthread_mutex_unlock(&watched_lock);
	if (notification_worker_joinable) {
		pthread_mutex_lock(&idle_waiter_lock);
		notification_stopping = 1;
		pthread_cond_broadcast(&idle_waiter_ready);
		pthread_mutex_unlock(&idle_waiter_lock);
		EV_SET(&stop_event, DARWIN_NOTIFICATION_STOP_IDENT, EVFILT_USER,
		       0, NOTE_TRIGGER, 0, NULL);
		if (notification_kqueue < 0 ||
		    kevent(notification_kqueue, &stop_event, 1, NULL, 0, NULL) < 0)
			panic("Darwin: unable to stop IRQ notification thread: %d",
			      errno);
		error = pthread_join(notification_worker, NULL);
		if (error != 0)
			panic("Darwin: unable to join IRQ notification thread: %d",
			      error);
		notification_worker_joinable = 0;
	}
	if (dispatch_kqueue >= 0) {
		close(dispatch_kqueue);
		dispatch_kqueue = -1;
	}
	if (notification_kqueue >= 0) {
		close(notification_kqueue);
		notification_kqueue = -1;
	}
}
