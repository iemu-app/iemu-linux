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
#include "internal.h"
#include "irq.h"

#define DARWIN_MAX_EVENTS 64
#define DARWIN_NOTIFICATION_BATCH 16
#define DARWIN_NOTIFICATION_STOP_IDENT 1
#define DARWIN_NOTIFICATION_PARK_IDENT 2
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
/* Holds the stop event and the one that CPU0's idle entry triggers; see
 * darwin_irq_idle_begin().
 */
static int park_kqueue = -1;
static int dispatch_kqueue = -1;
static pthread_t notification_worker;
static int notification_worker_joinable;
/*
 * CPU0's idle queue, the kqueue its idle wait blocks on, is stored in
 * idle_waiter_queue at its first idle entry, once.  The notification thread
 * triggers the queue's DARWIN_IRQ_IDLE_WAKE_IDENT event to end the wait.
 */
static int idle_waiter_queue = -1;
static int idle_waiter_set;
/*
 * The wake of CPU0's idle wait, shared between the notification thread and
 * CPU0's carrier without a lock; see darwin_irq_idle_begin().  Both are
 * accessed in sequentially consistent order only.
 */
static int idle_waiter_valid;
static int idle_wake_pending;
/* The notification thread waits on park_kqueue for CPU0's next idle entry. */
static int notification_parked;

/*
 * The dispatch token.  triggered[] and the IRQ core's per-IRQ active and
 * pending flags belong to whoever dispatches host events, so only one CPU
 * dispatches at a time.  CPU0 tries at every tick and idle exit.  Another
 * CPU tries only when no CPU has begun a dispatch for
 * DARWIN_IRQ_TAKEOVER_NS, which bounds how long an event waits when the host
 * keeps CPU0 from running.  Nothing waits for the token: a CPU that finds it
 * taken skips its dispatch, and the edge stays in the dispatch queue for the
 * holder to collect.
 *
 * The holder collects with a loop that ends at a kevent() that returns
 * nothing, and releases the token a little later.  An edge that arrives in
 * between, and a CPU0 that tried and found the token taken, would both be
 * missed, so CPU0 leaves a note.  `dispatch_missed' and `dispatch_owner' are
 * accessed in sequentially consistent order, and each side stores one and
 * then loads the other:
 *
 *	CPU0: (1) the compare-and-swap fails, with the owner still set
 *	      (2) store dispatch_missed = 1
 *	      (3) load dispatch_owner
 *	holder: (a) store dispatch_owner = -1
 *	        (b) load dispatch_missed
 *
 * In the one total order either (2) precedes (b), so the holder sees the note,
 * clears it and dispatches again, and that kevent() follows (1) and so every
 * edge CPU0 meant to collect; or (b) precedes (2), so (a) precedes (3), and
 * CPU0 sees the token free or taken again.  Free, it takes the token and
 * collects.  Taken again, by a CPU whose compare-and-swap follows (a) and so
 * (1), that CPU's collection covers the edge.  Either way a kevent() follows
 * every failed attempt of CPU0, and no timed poll is needed.  Another CPU
 * leaves no note: its attempt is the takeover of a late CPU0, and the next
 * follows within DARWIN_IRQ_TAKEOVER_NS.  The compare-and-swap is sequentially
 * consistent, so that (1) is in the total order as well.
 */
static int dispatch_owner = -1;
static int dispatch_missed;
static unsigned long long last_dispatch_ns;
/*
 * Set by the poll of the dispatch queue when it returns an edge, and read and
 * cleared by the holder of the token around its own handlers.
 */
static int dispatch_collected;

static void wake_signal_handler(int signal)
{
	(void)signal;
}

/*
 * End CPU0's idle wait.  The trigger waits in the wait's own kqueue until a
 * kevent() collects it, so it needs no atomic signal mask, and it is posted
 * without taking anything CPU0 holds: the host can stop CPU0's carrier,
 * inside its wait or out of it, and the trigger returns all the same.
 */
static void wake_idle_waiter(void)
{
	struct kevent trigger;
	int queue = __atomic_load_n(&idle_waiter_queue, __ATOMIC_RELAXED);

	EV_SET(&trigger, DARWIN_IRQ_IDLE_WAKE_IDENT, EVFILT_USER, 0,
	       NOTE_TRIGGER, 0, NULL);
	while (kevent(queue, &trigger, 1, NULL, 0, NULL) < 0 && errno == EINTR)
		;
}

/* True once a dispatch has begun at or after `edge'. */
static int dispatched_since(unsigned long long edge)
{
	return (long long)(__atomic_load_n(&last_dispatch_ns,
					   __ATOMIC_RELAXED) - edge) >= 0;
}

static int take_token(int cpu, int *owner)
{
	*owner = -1;
	return __atomic_compare_exchange_n(&dispatch_owner, owner, cpu, 0,
					   __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
}

/*
 * Dispatch the host's descriptor events if this CPU may: CPU0 always, any other
 * CPU only when no dispatch has begun for DARWIN_IRQ_TAKEOVER_NS, and only
 * while no other CPU holds the token.  Returns 0 if it did not dispatch, 1 if
 * it dispatched and no edge was waiting, and DARWIN_IRQ_HANDLED if it ran the
 * handlers of an edge.  It is called where an interrupt could arrive on this
 * CPU, with the logical IRQs as the caller's tick has them, and may run any
 * handler and softirq.
 *
 * A handler can make a task runnable on this CPU, which sets the idle task's
 * need-resched flag and leaves the switch to the idle loop; the dispatch ends
 * without a preempt check (see sigio_handler()).  A caller that is about to
 * sleep must therefore not sleep when the result is DARWIN_IRQ_HANDLED, but
 * return to the idle loop, which looks at the flag.
 */
int darwin_irq_dispatch(int cpu, unsigned long long now,
			struct uml_pt_regs *registers)
{
	int owner;
	int handled = 0;

	if (cpu != 0 &&
	    (long long)(now - __atomic_load_n(&last_dispatch_ns,
					      __ATOMIC_RELAXED)) <
		    (long long)DARWIN_IRQ_TAKEOVER_NS)
		return 0;
	if (!take_token(cpu, &owner)) {
		/* This CPU's own dispatch is under way: its loop collects. */
		if (cpu != 0 || owner == cpu)
			return 0;
		__atomic_store_n(&dispatch_missed, 1, __ATOMIC_SEQ_CST);
		if (__atomic_load_n(&dispatch_owner, __ATOMIC_SEQ_CST) != -1 ||
		    !take_token(cpu, &owner))
			return 0;
		/* What the note was left for is collected below. */
		__atomic_store_n(&dispatch_missed, 0, __ATOMIC_SEQ_CST);
	}
	/* Only the holder writes the stamp, and it never goes back. */
	if ((long long)(now - last_dispatch_ns) > 0)
		__atomic_store_n(&last_dispatch_ns, now, __ATOMIC_RELAXED);
	do {
		__atomic_store_n(&dispatch_collected, 0, __ATOMIC_RELAXED);
		sigio_handler(SIGIO, NULL, registers, NULL);
		if (__atomic_load_n(&dispatch_collected, __ATOMIC_RELAXED))
			handled = 1;
		__atomic_store_n(&dispatch_owner, -1, __ATOMIC_SEQ_CST);
	} while (__atomic_load_n(&dispatch_missed, __ATOMIC_SEQ_CST) &&
		 __atomic_exchange_n(&dispatch_missed, 0, __ATOMIC_SEQ_CST) &&
		 take_token(cpu, &owner));
	return handled ? DARWIN_IRQ_HANDLED : 1;
}

static struct timespec relative_time(unsigned long long target,
				     unsigned long long now)
{
	unsigned long long left = target > now ? target - now : 0;
	struct timespec time = {
		.tv_sec = (time_t)(left / UM_NSEC_PER_SEC),
		.tv_nsec = (long)(left % UM_NSEC_PER_SEC),
	};

	return time;
}

/*
 * The thread that turns a descriptor's edge into a wake.  It never consumes
 * the edge, which stays in the dispatch queue; it makes sure a CPU comes to
 * collect it:
 *
 * - a CPU0 in its idle wait is woken, which ends the wait, and one that is
 *   not idle is woken at its next idle entry (idle_wake_pending; a system
 *   suspend drains nothing before it sleeps, so it relies on this); and
 * - an edge that no dispatch has begun after for DARWIN_IRQ_TAKEOVER_NS means
 *   CPU0 is late, busy or idle, so an idle secondary is woken to dispatch it,
 *   and again after each interval until a dispatch begins.  A secondary that
 *   is busy needs no wake: its own tick takes over.
 *
 * The thread never waits for CPU0, so it reads the next edge while CPU0 is
 * held.  While CPU0 is not idle it stops reading edges, though, because a
 * busy CPU0 collects them at its tick and each further edge would only wake
 * the thread to do nothing.  It leaves idle_wake_pending set and waits on
 * park_kqueue, which holds the stop event and the event that CPU0's next idle
 * entry triggers, for as long as the takeover deadline allows.  The edges
 * that arrive meanwhile coalesce in notification_kqueue; see
 * darwin_irq_idle_begin() for why none of them waits for the deadline when
 * CPU0 is idle.
 *
 * On leaving such a wait the thread polls once.  An edge that poll returns
 * has been in the queue since some time after the previous read.  One that
 * arrived before the last dispatch began was collected by it, so the earliest
 * the edge can have gone unserved is the later of the previous read and that
 * dispatch, and its deadline is counted from there, not from this read, which
 * could keep an edge of a late CPU0 waiting for a second period.  Only a
 * dispatch that begins after the read counts as serving it, and a dispatch
 * that began after the oldest unserved edge was read is cleared before a
 * later edge is counted, because it may have preceded that edge.
 */
static void *notification_thread(void *unused)
{
	struct kevent events[DARWIN_NOTIFICATION_BATCH];
	sigset_t blocked;
	unsigned long long seen = 0;
	unsigned long long late_at = 0;
	unsigned long long read_at = 0;
	unsigned long long retry = DARWIN_IRQ_TAKEOVER_CHECK_NS;
	int unserved = 0;
	int parked = 0;
	int waited;
	int delayed = 0;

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
		struct timespec wait;
		const struct timespec *timeout = NULL;
		unsigned long long now;
		int count;
		int index;

		if (delayed) {
			/* Just unparked: collect what arrived meanwhile. */
			wait.tv_sec = 0;
			wait.tv_nsec = 0;
			timeout = &wait;
		} else if (unserved) {
			wait = relative_time(late_at,
					     (unsigned long long)os_nsecs());
			timeout = &wait;
		}
		count = kevent(parked ? park_kqueue : notification_kqueue,
			       NULL, 0, events, DARWIN_NOTIFICATION_BATCH,
			       timeout);
		if (count < 0) {
			if (errno == EINTR)
				continue;
			return NULL;
		}
		for (index = 0; index < count; index++)
			if (events[index].filter == EVFILT_USER &&
			    events[index].ident == DARWIN_NOTIFICATION_STOP_IDENT)
				return NULL;
		now = (unsigned long long)os_nsecs();
		waited = parked;
		if (parked) {
			/* An event is CPU0's idle entry, which has cleared
			 * notification_parked; none is the deadline.
			 */
			if (count > 0) {
				parked = 0;
				delayed = 1;
			}
			count = 0;
		}
		/* A dispatch that began after the oldest edge was read may
		 * have preceded an edge read now, so this one is counted from
		 * here: the dispatch is cleared first.
		 */
		if (unserved && dispatched_since(seen))
			unserved = 0;
		/* The oldest edge no dispatch has begun after sets the
		 * deadline; later ones share its dispatch.
		 */
		if (count > 0 && !unserved) {
			unsigned long long since = now;

			if (delayed) {
				since = read_at;
				if ((long long)(__atomic_load_n(
					&last_dispatch_ns,
					__ATOMIC_RELAXED) - since) > 0)
					since = __atomic_load_n(
						&last_dispatch_ns,
						__ATOMIC_RELAXED);
			}
			unserved = 1;
			seen = now;
			late_at = since + DARWIN_IRQ_TAKEOVER_NS;
			retry = DARWIN_IRQ_TAKEOVER_CHECK_NS;
			/* One that has begun since is after the read. */
			if (dispatched_since(seen))
				unserved = 0;
		}
		if (!waited) {
			delayed = 0;
			read_at = now;
		}
		if (unserved && now >= late_at) {
			int woke = darwin_wake_idle_secondary();

			if (woke < 0) {
				/* A single CPU has nobody to take over. */
				unserved = 0;
			} else if (woke) {
				late_at = now + DARWIN_IRQ_TAKEOVER_NS;
			} else {
				/* None is idle.  A busy one takes over at its
				 * own tick, an idle one may be about to wait:
				 * look again soon, then less often.
				 */
				late_at = now + retry;
				retry = retry * 2 < DARWIN_IRQ_TAKEOVER_NS ?
					retry * 2 : DARWIN_IRQ_TAKEOVER_NS;
			}
		}
		if (parked) {
			if (unserved)
				continue;
			/* Everything read so far has been served: read edges
			 * again.  If CPU0 has cleared the flag meanwhile its
			 * event is on the way, and ends the next park at once,
			 * which costs one wake.
			 */
			parked = 0;
			delayed = 1;
			(void)__atomic_exchange_n(&notification_parked, 0,
						  __ATOMIC_SEQ_CST);
			continue;
		}
		if (count == 0)
			continue;
		/* Dispatch has its own kqueue, so this helper never consumes the
		 * guest IRQ edge.  Make an idle CPU0 come and collect it; see
		 * darwin_irq_idle_begin() for why this loses no wake.
		 */
		__atomic_store_n(&idle_wake_pending, 1, __ATOMIC_SEQ_CST);
		if (__atomic_load_n(&idle_waiter_valid, __ATOMIC_SEQ_CST)) {
			if (__atomic_exchange_n(&idle_wake_pending, 0,
						__ATOMIC_SEQ_CST))
				wake_idle_waiter();
		} else if (unserved) {
			/* CPU0 is not idle: park until it is. */
			__atomic_store_n(&notification_parked, 1,
					 __ATOMIC_SEQ_CST);
			if (__atomic_load_n(&idle_waiter_valid,
					    __ATOMIC_SEQ_CST))
				(void)__atomic_exchange_n(&notification_parked,
							  0, __ATOMIC_SEQ_CST);
			else
				parked = 1;
		}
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
 * while a descriptor's notification is off is lost: a dispatch collects it at
 * the next poll.  Only the notification queue follows `notify'.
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

/*
 * CPU0's carrier enters an idle wait, which blocks on `queue'.  Returns whether
 * an edge was left for it, in which case the wait must not sleep.
 *
 * The notification thread wakes CPU0 without taking anything CPU0 holds, so
 * a carrier the host has stopped cannot hold the thread up with it.  They share
 * `idle_waiter_valid' (CPU0 is in, or about to enter, the wait that a trigger
 * of `queue' ends) and `idle_wake_pending' (an edge is waiting for CPU0), in
 * sequentially consistent order, and each side stores one and then loads the
 * other:
 *
 *	thread: (1) store idle_wake_pending = 1
 *	        (2) load idle_waiter_valid; if set, (3) exchange idle_wake_pending
 *	            for 0, and if that was 1, trigger CPU0's queue
 *	CPU0:   (a) store idle_waiter_valid = 1
 *	        (b) exchange idle_wake_pending for 0, and if that was 1, do not
 *	            sleep
 *
 * In the one total order either (1) precedes (b), so CPU0 takes the edge and
 * does not sleep; or (b) precedes (1), so (a) precedes (2), the thread sees
 * the wait and, unless CPU0 has left it, takes the edge and triggers.  If CPU0
 * has left it, valid is clear and the edge stays pending for the next entry.
 * The exchange gives the edge to one side only, so a trigger is not repeated.
 * A trigger posted after CPU0 left the wait stays pending in the queue, which
 * clears it only when a wait returns it, and ends the next idle wait early at
 * the worst; unlike a signal it cannot interrupt guest code.  The thread
 * triggers only after it saw `idle_waiter_valid' set, which is after the first
 * entry, and `idle_waiter_queue' is stored before the first (a), so a thread
 * that saw valid set sees the queue.  The queue holds the trigger's event from
 * its creation, before the first entry.
 *
 * The wait is a kevent(), which has no signal mask to change atomically, so
 * the wake is not a signal.  CPU0 still installs SIGUSR2's no-op handler and
 * blocks the signal from its first idle entry on, as it did when the signal
 * was the wake: a stray process-directed SIGUSR2 then never lands on the
 * carrier between its waits (nor on one that is not allowed asynchronous
 * signals, see carriers_block_async_signals()).  The mask changes with
 * pthread_sigmask(), as sigprocmask() rewrites every thread's mask on Darwin.
 *
 * Parking.  A thread that read an edge while CPU0 is not idle waits on
 * park_kqueue instead of reading further edges (see notification_thread()),
 * and CPU0's idle entry ends that wait.  They meet through
 * `notification_parked', again a store and then a load on each side:
 *
 *	thread: (p1) store notification_parked = 1
 *	        (p2) load idle_waiter_valid; if set, do not park
 *	CPU0:   (a) store idle_waiter_valid = 1, as above
 *	        (c) exchange notification_parked for 0, and if that was 1,
 *	            trigger the user event of park_kqueue
 *
 * A thread that parks saw valid clear at (p2), so the next entry of CPU0 has
 * its (a), and so its (c), after (p1).  That (c) finds the flag set, unless
 * an earlier (c) cleared it and has its event on the way, and triggers the
 * event, which stays pending until a wait on park_kqueue returns it.  So
 * whenever the thread is parked the flag is set or an event is on the way,
 * and CPU0's next entry wakes it.  For an edge that arrives while CPU0 is
 * in its wait, the thread therefore either is reading edges or is woken by
 * that entry to read them, and wakes CPU0 after a wake-up latency; it is
 * never left to the takeover deadline, which is only the timeout of a wait
 * that CPU0's entry ends.  The edge that parked the thread is not lost
 * either: (1) precedes (p1), so the pending flag is set, and (b) of the
 * entry that wakes the thread takes it.  When the thread leaves the park for
 * its deadline it clears the flag itself; if CPU0 cleared it first, that
 * event ends the thread's next park early, which costs one wake.
 */
int darwin_irq_idle_begin(int queue)
{
	int edge;

	if (!idle_waiter_set) {
		sigset_t block;

		sigemptyset(&block);
		sigaddset(&block, SIGUSR2);
		if (pthread_sigmask(SIG_BLOCK, &block, NULL) != 0)
			panic("Darwin: unable to block the IRQ wake signal");
		__atomic_store_n(&idle_waiter_queue, queue, __ATOMIC_RELAXED);
		idle_waiter_set = 1;
	}
	__atomic_store_n(&idle_waiter_valid, 1, __ATOMIC_SEQ_CST);
	edge = __atomic_exchange_n(&idle_wake_pending, 0, __ATOMIC_SEQ_CST);
	if (__atomic_exchange_n(&notification_parked, 0, __ATOMIC_SEQ_CST)) {
		struct kevent trigger;

		EV_SET(&trigger, DARWIN_NOTIFICATION_PARK_IDENT, EVFILT_USER,
		       0, NOTE_TRIGGER, 0, NULL);
		while (kevent(park_kqueue, &trigger, 1, NULL, 0, NULL) < 0) {
			/* The queue is closed once the thread is stopped. */
			if (errno == EBADF)
				break;
			if (errno != EINTR)
				panic("Darwin: unable to wake the IRQ notification thread: %d",
				      errno);
		}
	}
	return edge;
}

void darwin_irq_idle_end(void)
{
	__atomic_store_n(&idle_waiter_valid, 0, __ATOMIC_SEQ_CST);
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

static void close_kqueues(void)
{
	if (park_kqueue >= 0) {
		close(park_kqueue);
		park_kqueue = -1;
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

int os_setup_epoll(void)
{
	struct sigaction action = { };
	struct kevent stop_event;
	struct kevent park_events[2];
	int index;
	int error;

	if (notification_kqueue >= 0)
		return 0;
	/* A guest that restarts in this process starts with a free token and
	 * no idle wait.
	 */
	__atomic_store_n(&dispatch_owner, -1, __ATOMIC_SEQ_CST);
	__atomic_store_n(&dispatch_missed, 0, __ATOMIC_SEQ_CST);
	__atomic_store_n(&last_dispatch_ns, 0, __ATOMIC_RELAXED);
	__atomic_store_n(&idle_waiter_valid, 0, __ATOMIC_SEQ_CST);
	__atomic_store_n(&idle_wake_pending, 0, __ATOMIC_SEQ_CST);
	__atomic_store_n(&notification_parked, 0, __ATOMIC_SEQ_CST);
	idle_waiter_set = 0;
	__atomic_store_n(&idle_waiter_queue, -1, __ATOMIC_RELAXED);
	action.sa_handler = wake_signal_handler;
	sigemptyset(&action.sa_mask);
	/* SIGUSR2 once ended CPU0's idle wait and no longer does; CPU0 blocks it
	 * from its first idle entry on (darwin_irq_idle_begin()).  The handler
	 * stays, so the signal is never fatal and, were one unblocked, it would
	 * only end a system call early.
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
		close_kqueues();
		return error;
	}
	park_kqueue = kqueue();
	if (park_kqueue < 0) {
		error = -errno;
		close_kqueues();
		return error;
	}
	EV_SET(&park_events[0], DARWIN_NOTIFICATION_STOP_IDENT, EVFILT_USER,
	       EV_ADD | EV_CLEAR, 0, 0, NULL);
	EV_SET(&park_events[1], DARWIN_NOTIFICATION_PARK_IDENT, EVFILT_USER,
	       EV_ADD | EV_CLEAR, 0, 0, NULL);
	if (kevent(park_kqueue, park_events, 2, NULL, 0, NULL) < 0) {
		error = -errno;
		close_kqueues();
		return error;
	}
	dispatch_kqueue = kqueue();
	if (dispatch_kqueue < 0) {
		error = -errno;
		close_kqueues();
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
			close_kqueues();
			return error;
		}
	}
	pthread_mutex_unlock(&watched_lock);
	error = pthread_create(&notification_worker, NULL,
			       notification_thread, NULL);
	if (error != 0) {
		close_kqueues();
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
	if (count > 0)
		__atomic_store_n(&dispatch_collected, 1, __ATOMIC_RELAXED);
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
		/* The thread waits on one of the two queues. */
		EV_SET(&stop_event, DARWIN_NOTIFICATION_STOP_IDENT, EVFILT_USER,
		       0, NOTE_TRIGGER, 0, NULL);
		if (notification_kqueue < 0 || park_kqueue < 0 ||
		    kevent(notification_kqueue, &stop_event, 1, NULL, 0, NULL) < 0 ||
		    kevent(park_kqueue, &stop_event, 1, NULL, 0, NULL) < 0)
			panic("Darwin: unable to stop IRQ notification thread: %d",
			      errno);
		error = pthread_join(notification_worker, NULL);
		if (error != 0)
			panic("Darwin: unable to join IRQ notification thread: %d",
			      error);
		notification_worker_joinable = 0;
		/* It may have been stopped while parked. */
		__atomic_store_n(&notification_parked, 0, __ATOMIC_SEQ_CST);
	}
	close_kqueues();
}
