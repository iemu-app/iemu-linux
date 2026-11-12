// SPDX-License-Identifier: GPL-2.0

#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <string.h>
#include <sys/event.h>
#include <sys/select.h>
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

struct darwin_cpu_timer {
	unsigned long long delay_ns;
	unsigned long long deadline_ns;
	int active;
	int periodic;
	/* Owned by the CPU's carrier; see arm_idle_deadline(). */
	int deadline_queue;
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
	int deadline_queue = state->deadline_queue;

	/* A re-onlined CPU keeps the queue its carrier already created. */
	memset(state, 0, sizeof(*state));
	state->deadline_queue = deadline_queue;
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

/* A pselect() timeout is subject to Darwin timer coalescing, which lets a
 * one-millisecond wait overrun by about half a millisecond.  A critical
 * kqueue timer is delivered on time, and the queue is readable once it fires,
 * so the idle wait keeps pselect() for its atomic signal mask and adds the
 * queue to its read set.  Returns the descriptor, or -1 to fall back to the
 * pselect() timeout alone.
 */
static int arm_idle_deadline(struct darwin_cpu_timer *state,
			     unsigned long long remaining)
{
	struct kevent timer;

	if (state->deadline_queue < 0)
		return -1;
	if (!state->deadline_queue) {
		int queue = kqueue();

		if (queue < 0 || queue >= FD_SETSIZE) {
			if (queue >= 0)
				close(queue);
			state->deadline_queue = -1;
			return -1;
		}
		(void)os_set_exec_close(queue);
		state->deadline_queue = queue;
	}
	EV_SET(&timer, 0, EVFILT_TIMER, EV_ADD | EV_ONESHOT,
	       NOTE_NSECONDS | NOTE_CRITICAL, (intptr_t)remaining, NULL);
	if (kevent(state->deadline_queue, &timer, 1, NULL, 0, NULL) < 0)
		return -1;
	return state->deadline_queue;
}

static void disarm_idle_deadline(struct darwin_cpu_timer *state)
{
	static const struct timespec poll_only;
	struct kevent timer;
	struct kevent result;

	/* Deleting the knote also discards a delivery nobody collected. */
	EV_SET(&timer, 0, EVFILT_TIMER, EV_DELETE, 0, 0, NULL);
	(void)kevent(state->deadline_queue, &timer, 1, &result, 1, &poll_only);
}

static void add_wake_fd(fd_set *read_fds, int fd)
{
	/* Darwin's fortified FD_SET asks libc to validate the backing
	 * object.  UML kernel stacks are outside a native pthread's
	 * conventional stack allocation, so that check rejects this valid
	 * local fd_set and silently leaves it empty.  Callers bound fd by
	 * FD_SETSIZE, which provides the required safety instead.
	 */
	read_fds->fds_bits[(unsigned int)fd /
		(sizeof(read_fds->fds_bits[0]) * 8)] |=
		1U << ((unsigned int)fd % (sizeof(read_fds->fds_bits[0]) * 8));
}

static int wake_fd_ready(const fd_set *read_fds, int fd)
{
	/* Unfortified for the same reason as add_wake_fd(). */
	return (read_fds->fds_bits[(unsigned int)fd /
		(sizeof(read_fds->fds_bits[0]) * 8)] &
		(1U << ((unsigned int)fd %
			(sizeof(read_fds->fds_bits[0]) * 8)))) != 0;
}

void os_idle_sleep(void)
{
	int cpu = uml_curr_cpu();
	struct darwin_cpu_timer *state = timer_for_cpu(cpu);

	if (!darwin_timers_cooperative()) {
		pause();
	} else {
		sigset_t mask;
		fd_set read_fds;
		struct uml_pt_regs registers;
		struct timespec timeout;
		struct timespec *timeout_pointer = NULL;
		unsigned long long now;
		unsigned long long remaining;
		int ipi_fd;
		int stop_fd;
		int deadline_fd = -1;
		int wake_fd;
		int fire_timer = 0;
		int edge_left = 0;
		int handled = 0;
		int pipe_empty;
		int ready;

		if (cpu == 0)
			edge_left = darwin_irq_idle_begin();
		pthread_sigmask(SIG_SETMASK, NULL, &mask);
		if (cpu == 0)
			sigdelset(&mask, SIGUSR2);
		sigdelset(&mask, DARWIN_IPI_SIGNAL);
		/* Drain readiness which appeared before the kqueue waiter was
		 * published.  Any later edge queues SIGUSR2 while it is blocked,
		 * making the following pselect race-free.
		 */
		memset(&registers, 0, sizeof(registers));
		if (cpu == 0)
			handled = darwin_irq_dispatch(0,
						      (unsigned long long)os_nsecs(),
						      &registers) ==
				  DARWIN_IRQ_HANDLED;
		if (state->active) {
			now = (unsigned long long)os_nsecs();
			remaining = state->deadline_ns > now ?
				state->deadline_ns - now : 0;
			timeout.tv_sec = (time_t)(remaining / UM_NSEC_PER_SEC);
			timeout.tv_nsec = (long)(remaining % UM_NSEC_PER_SEC);
			timeout_pointer = &timeout;
			if (remaining)
				deadline_fd = arm_idle_deadline(state, remaining);
		}
		ipi_fd = darwin_ipi_idle_fd();
		stop_fd = darwin_uml_stop_fd();
		FD_ZERO(&read_fds);
		if (ipi_fd >= FD_SETSIZE)
			panic("Darwin: CPU%d IPI wake fd %d exceeds FD_SETSIZE",
			      cpu, ipi_fd);
		if (ipi_fd >= 0)
			add_wake_fd(&read_fds, ipi_fd);
		if (stop_fd >= FD_SETSIZE)
			panic("Darwin: host stop fd %d exceeds FD_SETSIZE", stop_fd);
		if (stop_fd >= 0)
			add_wake_fd(&read_fds, stop_fd);
		if (deadline_fd >= 0)
			add_wake_fd(&read_fds, deadline_fd);
		wake_fd = ipi_fd > stop_fd ? ipi_fd : stop_fd;
		if (deadline_fd > wake_fd)
			wake_fd = deadline_fd;
		darwin_ipi_idle_begin();
		/* A vector pending here has no wake edge of its own; see
		 * darwin_ipi_idle_pending().  Drain it below rather than sleep on it.
		 * Nor has an edge which the notification thread left for this idle
		 * entry (darwin_irq_idle_begin()).  Nor has a task which a handler of
		 * the dispatch above made runnable here: it set this idle task's
		 * need-resched flag, which the idle loop reads only when this
		 * function returns, so the wait is skipped for it to switch.
		 */
		if (darwin_ipi_idle_pending() || edge_left || handled) {
			timeout.tv_sec = 0;
			timeout.tv_nsec = 0;
			timeout_pointer = &timeout;
		}
		ready = pselect(wake_fd >= 0 ? wake_fd + 1 : 0,
				wake_fd >= 0 ? &read_fds : NULL, NULL, NULL,
				timeout_pointer, &mask);
		if (deadline_fd >= 0)
			disarm_idle_deadline(state);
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
		/* A wait which returned without an error and left the IPI pipe out
		 * of its result set found the pipe empty, as it is at nearly every
		 * wake by the deadline or the stop descriptor, so draining it first
		 * would only confirm that.  Nothing is lost by not looking: the byte
		 * only ends a wait, the vectors are the pending mask, which the poll
		 * reads whatever woke the wait, and a sender sets its vector before
		 * it writes its byte.  A byte which lands after the wait looked is
		 * consumed by the drain a poll makes when it finds a vector pending,
		 * or else ends the next wait at once.  An error leaves the result
		 * set undefined (EINTR is how SIGUSR2 and the IPI signal end a
		 * wait), so then the pipe is drained first, as it always was.
		 */
		pipe_empty = ready >= 0 && ipi_fd >= 0 &&
			     !wake_fd_ready(&read_fds, ipi_fd);
		if (pipe_empty) {
			darwin_ipi_poll();
		} else {
			/* Drain the pipe before the bitmask.  An IPI which races after
			 * the mask exchange leaves a fresh byte readable for the next
			 * idle wait; one which races before it is included in this
			 * drain, so the poll makes no drain of its own.
			 */
			darwin_ipi_idle_drain();
			darwin_ipi_idle_poll();
		}
		if (fire_timer)
			timer_handler(SIGALRM, NULL, &registers);
		/* A CPU which may dispatches descriptor IRQs here, from idle
		 * kernel context.  The kqueue notification thread's SIGUSR2 only
		 * ends the wait above; its handler does no work.
		 */
		memset(&registers, 0, sizeof(registers));
		darwin_irq_dispatch(cpu, (unsigned long long)os_nsecs(),
				    &registers);
	}
}
