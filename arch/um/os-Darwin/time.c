// SPDX-License-Identifier: GPL-2.0

#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <string.h>
#include <sys/event.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>
#include <irq_user.h>
#include <kern_util.h>
#include <os.h>
#include <smp.h>
#include "bridge.h"
#include "irq.h"
#include "internal.h"

/* What the idle wait of a CPU keeps between waits.  The CPU's carrier owns it
 * and it survives the CPU going offline and coming back; see idle_wait().
 */
struct darwin_idle_wait {
	/* The kqueue the wait blocks on, once created. */
	int created;
	int queue;
	/* The host's stop descriptor registered on it, or -1. */
	int stop_fd;
	/* The deadline timer's knote may exist: set by the wait that adds it,
	 * cleared when a wait returns it or deletes it.
	 */
	int timer_armed;
	/* The host refused the deadline timer: waits time out instead. */
	int timer_refused;
	/* The wait itself failed, which was reported. */
	int wait_failed;
};

struct darwin_cpu_timer {
	unsigned long long delay_ns;
	unsigned long long deadline_ns;
	int active;
	int periodic;
	struct darwin_idle_wait idle;
};

static struct darwin_cpu_timer cpu_timers[CONFIG_NR_CPUS];

static struct darwin_cpu_timer *timer_for_cpu(int cpu)
{
	if (cpu < 0 || cpu >= CONFIG_NR_CPUS)
		panic("Darwin: invalid timer CPU %d", cpu);
	return &cpu_timers[cpu];
}

static long long timespec_to_ns(const struct timespec *time)
{
	return (long long)time->tv_sec * UM_NSEC_PER_SEC + time->tv_nsec;
}

long long os_persistent_clock_emulation(void)
{
	struct timespec time;

	clock_gettime(CLOCK_REALTIME, &time);
	return timespec_to_ns(&time);
}

long long os_nsecs(void)
{
	struct timespec time;

	clock_gettime(CLOCK_MONOTONIC, &time);
	return timespec_to_ns(&time);
}

int os_timer_create(void)
{
	struct darwin_cpu_timer *state = timer_for_cpu(uml_curr_cpu());
	struct darwin_idle_wait idle = state->idle;

	/* A re-onlined CPU keeps the queue its carrier already created. */
	memset(state, 0, sizeof(*state));
	state->idle = idle;
	return 0;
}

static int set_timer(int cpu, unsigned long long nsecs, int periodic)
{
	struct darwin_cpu_timer *state = timer_for_cpu(cpu);
	struct itimerval timer = { };
	unsigned long long usecs = (nsecs + 999) / 1000;

	state->delay_ns = nsecs;
	state->deadline_ns = (unsigned long long)os_nsecs() + nsecs;
	state->active = 1;
	state->periodic = periodic;
	if (usecs == 0)
		usecs = 1;
	timer.it_value.tv_sec = usecs / 1000000;
	timer.it_value.tv_usec = usecs % 1000000;
	if (periodic)
		timer.it_interval = timer.it_value;
	if (darwin_timers_cooperative() || cpu != 0)
		return 0;
	if (setitimer(ITIMER_REAL, &timer, NULL) < 0)
		return -errno;
	return 0;
}

int os_timer_set_interval(int cpu, unsigned long long nsecs)
{
	return set_timer(cpu, nsecs, 1);
}

int os_timer_one_shot(int cpu, unsigned long long nsecs)
{
	return set_timer(cpu, nsecs, 0);
}

void os_timer_disable(int cpu)
{
	struct darwin_cpu_timer *state = timer_for_cpu(cpu);
	struct itimerval timer = { };

	state->active = 0;
	state->deadline_ns = 0;
	if (cpu == 0 && !darwin_timers_cooperative())
		setitimer(ITIMER_REAL, &timer, NULL);
}

void darwin_timer_enable_cooperative(void)
{
	struct itimerval timer = { };
	unsigned long long now = (unsigned long long)os_nsecs();
	int cpu;

	/* ITIMER_REAL is process-directed on Darwin and can remain associated
	 * with a UML pthread which the guest scheduler has parked.  From this
	 * point onward the idle path and safe guest/kernel boundaries own the
	 * monotonic deadline and deliver clock interrupts from a UML kernel
	 * context.
	 */
	setitimer(ITIMER_REAL, &timer, NULL);
	for (cpu = 0; cpu < CONFIG_NR_CPUS; cpu++)
		if (cpu_timers[cpu].active)
			cpu_timers[cpu].deadline_ns = now +
				cpu_timers[cpu].delay_ns;
}

static int consume_expired_timer(struct darwin_cpu_timer *state,
				 unsigned long long now)
{
	if (!state->active || now < state->deadline_ns)
		return 0;
	if (state->periodic) {
		do {
			state->deadline_ns += state->delay_ns;
		} while (state->deadline_ns <= now);
	} else {
		state->active = 0;
		state->deadline_ns = 0;
	}
	return 1;
}

void darwin_timer_poll(struct uml_pt_regs *registers)
{
	struct darwin_cpu_timer *state;
	unsigned long long now;
	int cpu;

	darwin_ipi_poll();
	/* IPI completion may schedule this task on another virtual CPU. */
	cpu = uml_curr_cpu();
	state = timer_for_cpu(cpu);
	if (!darwin_timers_cooperative() || !state->active)
		return;
	now = (unsigned long long)os_nsecs();
	if (consume_expired_timer(state, now)) {
		int previous = darwin_mask_irqs_trace();

		/*
		 * Darwin does not provide Linux-style per-thread SIGIO ownership,
		 * so host descriptor events are collected by the CPUs themselves,
		 * one at a time.  Do it at the same safe clock boundary while the
		 * CPU is busy as well as from the idle path; otherwise a CPU-bound
		 * guest can starve console and network readiness indefinitely.
		 * CPU0 always collects.  Another CPU takes over only when no CPU
		 * has dispatched for a while, as the host can hold CPU0's carrier
		 * for much longer than a tick; see darwin_irq_dispatch().
		 */
		darwin_irq_dispatch(cpu, now, registers);
		timer_handler(SIGALRM, NULL, registers);
		darwin_restore_irqs_trace(previous);
	}
}

/* The most results one idle wait takes at once: the deadline timer, the IPI
 * wake pipe, the stop descriptor and CPU0's trigger.  What does not fit is
 * returned by the next wait, since the pipe and the stop descriptor stay
 * readable and the timer and the trigger stay pending.
 */
#define DARWIN_IDLE_EVENTS 4

/* Add the registrations an idle wait watches.  A missing one is a lost wake,
 * so a failure here is fatal, as the IPI pipes' is in os_init_smp().
 */
static void idle_watch(struct darwin_idle_wait *idle, int cpu, short filter,
		       uintptr_t ident, unsigned short flags)
{
	struct kevent registration;

	EV_SET(&registration, ident, filter, EV_ADD | flags, 0, 0, NULL);
	if (kevent(idle->queue, &registration, 1, NULL, 0, NULL) < 0)
		panic("Darwin: CPU%d cannot watch %lu (filter %d) for its idle wait: %d",
		      cpu, (unsigned long)ident, (int)filter, errno);
}

/* A CPU's idle wait blocks on one kqueue that holds everything which ends it:
 * the deadline timer, armed by the wait itself, the IPI wake pipe, the host's
 * stop descriptor and, on CPU0, the event the IRQ notification thread
 * triggers (darwin_irq_idle_begin()).  The queue is created at the CPU's first
 * cooperative idle wait.  Cooperative timers start after os_init_smp(), so the
 * pipe exists by then.
 */
static void idle_queue_create(struct darwin_idle_wait *idle, int cpu)
{
	int ipi_fd = darwin_ipi_idle_fd();
	int queue = kqueue();

	if (queue < 0)
		panic("Darwin: CPU%d cannot create its idle queue: %d", cpu, errno);
	(void)os_set_exec_close(queue);
	idle->queue = queue;
	idle->stop_fd = -1;
	if (ipi_fd >= 0)
		idle_watch(idle, cpu, EVFILT_READ, (uintptr_t)ipi_fd, 0);
	if (cpu == 0)
		idle_watch(idle, cpu, EVFILT_USER, DARWIN_IRQ_IDLE_WAKE_IDENT,
			   EV_CLEAR);
	idle->created = 1;
}

/* The stop descriptor belongs to the run, so it is watched as it is found. */
static void idle_watch_stop(struct darwin_idle_wait *idle, int cpu, int stop_fd)
{
	if (stop_fd >= 0)
		idle_watch(idle, cpu, EVFILT_READ, (uintptr_t)stop_fd, 0);
	idle->stop_fd = stop_fd;
}

/*
 * A critical kqueue timer is delivered on time, where a wait's own timeout is
 * subject to Darwin timer coalescing, which lets a one-millisecond wait overrun
 * by about half a millisecond with pselect() and by an eighth of its length
 * with kevent().  So the deadline is a one-shot critical timer that the call
 * which waits adds in its change list, and the call has no timeout of its own.
 * That is the whole wait: one kevent() when the deadline ends it.
 *
 * A wake by anything else leaves the timer in the queue.  No wait deletes it,
 * which would cost a call: the next wait that has a deadline adds it again,
 * which replaces it and discards a delivery that nobody collected, and one
 * that has none deletes it in the same call that waits.  A timer left over
 * can only fire while its CPU is not waiting, which does no more than the
 * kernel's work for a timer.  `timer_armed' tracks whether the knote may exist,
 * since deleting one that does not returns an error at once.
 *
 * Nothing the timer, the pipe or the stop descriptor deliver is trusted for
 * more than its wake: the deadline is read from the clock, the vectors are the
 * pending mask and the stop checkpoint reads its flag.  The pipe's count of
 * bytes is the exception, and only decides how the exit drains it.
 *
 * The call takes no signal mask, so a signal which ends the wait does so with
 * EINTR whenever it is not blocked: the IPI signal, except on an SME run's
 * carrier (carriers_block_async_signals()), where only the pipe wakes it.  An
 * error leaves the result unknown and the pipe is then drained in full.
 */
static void idle_wait(struct darwin_cpu_timer *state, int cpu)
{
	static const struct timespec poll_only;
	struct darwin_idle_wait *idle = &state->idle;
	struct kevent events[DARWIN_IDLE_EVENTS];
	struct kevent change = { };
	struct uml_pt_regs registers;
	struct timespec fallback;
	const struct timespec *timeout = NULL;
	unsigned long long now;
	unsigned long long remaining;
	long pipe_bytes;
	int ipi_fd = darwin_ipi_idle_fd();
	int stop_fd = darwin_uml_stop_fd();
	int fire_timer = 0;
	int edge_left = 0;
	int handled = 0;
	int changes = 0;
	int count;
	int index;

	if (!idle->created)
		idle_queue_create(idle, cpu);
	if (stop_fd != idle->stop_fd)
		idle_watch_stop(idle, cpu, stop_fd);
	if (cpu == 0)
		edge_left = darwin_irq_idle_begin(idle->queue);
	/* Drain readiness which appeared before the kqueue waiter was
	 * published.  Any later edge triggers CPU0's event in the queue, which
	 * ends the wait below whatever the order.
	 */
	memset(&registers, 0, sizeof(registers));
	if (cpu == 0)
		handled = darwin_irq_dispatch(0, (unsigned long long)os_nsecs(),
					      &registers) == DARWIN_IRQ_HANDLED;
	if (state->active) {
		now = (unsigned long long)os_nsecs();
		remaining = state->deadline_ns > now ? state->deadline_ns - now : 0;
		if (!remaining) {
			timeout = &poll_only;
		} else if (idle->timer_refused) {
			fallback.tv_sec = (time_t)(remaining / UM_NSEC_PER_SEC);
			fallback.tv_nsec = (long)(remaining % UM_NSEC_PER_SEC);
			timeout = &fallback;
		} else {
			EV_SET(&change, 0, EVFILT_TIMER, EV_ADD | EV_ONESHOT,
			       NOTE_NSECONDS | NOTE_CRITICAL, (intptr_t)remaining,
			       NULL);
			changes = 1;
		}
	} else if (idle->timer_armed) {
		/* No deadline (a suspend, or nothing queued): the wait is
		 * for the other wakes only.
		 */
		EV_SET(&change, 0, EVFILT_TIMER, EV_DELETE, 0, 0, NULL);
		changes = 1;
	}
	darwin_ipi_idle_begin();
	/* A vector pending here has no wake edge of its own; see
	 * darwin_ipi_idle_pending().  Drain it below rather than sleep on it.
	 * Nor has an edge which the notification thread left for this idle
	 * entry (darwin_irq_idle_begin()).  Nor has a task which a handler of
	 * the dispatch above made runnable here: it set this idle task's
	 * need-resched flag, which the idle loop reads only when this function
	 * returns, so the wait is skipped for it to switch.
	 */
	if (darwin_ipi_idle_pending() || edge_left || handled) {
		timeout = &poll_only;
		changes = 0;
	}
	count = kevent(idle->queue, changes ? &change : NULL, changes, events,
		       DARWIN_IDLE_EVENTS, timeout);
	if (count < 0 && errno != EINTR && !idle->wait_failed) {
		idle->wait_failed = 1;
		os_warn("Darwin: CPU%d idle wait failed: %d\n", cpu, errno);
	}
	if (changes)
		idle->timer_armed = (change.flags & EV_ADD) != 0;
	/* A pipe the wait did not report is empty, as it is at nearly every
	 * wake by the deadline or the stop descriptor; after an error, or a
	 * refused change, nothing is known (-1).
	 */
	pipe_bytes = count >= 0 ? 0 : -1;
	for (index = 0; index < count; index++) {
		const struct kevent *event = &events[index];

		if (event->filter == EVFILT_TIMER) {
			/* Delivered or refused, it is not in the queue now. */
			idle->timer_armed = 0;
			/* A refused change ends the call before it looks at the
			 * queue, so the pipe is not known to be empty.
			 */
			if (event->flags & EV_ERROR)
				pipe_bytes = -1;
			if ((event->flags & EV_ERROR) && changes &&
			    (change.flags & EV_ADD) && !idle->timer_refused) {
				idle->timer_refused = 1;
				os_warn("Darwin: CPU%d cannot arm its idle timer (%d); "
					"its waits will time out instead\n",
					cpu, (int)event->data);
			}
		} else if (event->filter == EVFILT_READ &&
			   (int)event->ident == ipi_fd && event->data > 0) {
			pipe_bytes = (long)event->data;
		}
	}
	/* Clear before draining.  A sender which observed the idle state has
	 * already left a pipe byte; a later sender will use the signal wake
	 * path while this CPU processes the completed wait.
	 */
	darwin_ipi_idle_end();
	now = (unsigned long long)os_nsecs();
	if (state->active)
		fire_timer = consume_expired_timer(state, now);
	if (cpu == 0)
		darwin_irq_idle_end();
	darwin_host_stop_checkpoint();
	/* A wait which returned without an error and did not report the IPI
	 * pipe found it empty, so draining it first would only confirm that.
	 * Nothing is lost by not looking: the byte only ends a wait, the
	 * vectors are the pending mask, which the poll reads whatever woke the
	 * wait, and a sender sets its vector before it writes its byte.  A
	 * byte which lands after the wait looked is consumed by the drain a
	 * poll makes when it finds a vector pending, or else ends the next
	 * wait at once.  A pipe the wait reported is read before the mask is,
	 * so a byte which a sender wrote before then is not left behind, and
	 * the poll makes no drain of its own.
	 */
	if (pipe_bytes == 0) {
		darwin_ipi_poll();
	} else {
		if (pipe_bytes > 0)
			darwin_ipi_idle_consume(pipe_bytes);
		else
			darwin_ipi_idle_drain();
		darwin_ipi_idle_poll();
	}
	if (fire_timer)
		timer_handler(SIGALRM, NULL, &registers);
	/* A CPU which may dispatches descriptor IRQs here, from idle kernel
	 * context.  The notification thread's trigger only ends the wait above;
	 * it does no work.
	 */
	memset(&registers, 0, sizeof(registers));
	darwin_irq_dispatch(cpu, (unsigned long long)os_nsecs(), &registers);
}

void os_idle_sleep(void)
{
	int cpu = uml_curr_cpu();
	struct darwin_cpu_timer *state = timer_for_cpu(cpu);

	if (!darwin_timers_cooperative())
		pause();
	else
		idle_wait(state, cpu);
}
