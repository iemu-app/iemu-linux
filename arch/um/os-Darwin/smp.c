// SPDX-License-Identifier: GPL-2.0

#include <errno.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdint.h>
#include <stdlib.h>
#include <unistd.h>
#include <as-layout.h>
#include <kern_util.h>
#include <longjmp.h>
#include <os.h>
#include <skas.h>
#include <smp.h>
#include "bridge.h"
#include "internal.h"

struct cpu_thread_data {
	int cpu;
	int primary;
	void *stack;
	jmp_buf *switch_buffer;
	jmp_buf native_context;
};


static pthread_key_t current_cpu_key;
/* The carrier's CPU itself, so that no carrier, which is NULL, reads as 0. */
static pthread_key_t current_cpu_number_key;
static pthread_once_t current_cpu_once = PTHREAD_ONCE_INIT;
static int current_cpu_key_ready;
/*
 * The byte offset of current_cpu_number_key's word in a thread's TSD once a
 * carrier has verified the layout, 0 until then, and negative for good after
 * a mismatch.  See uml_curr_cpu().
 */
static long current_cpu_slot;
static uintptr_t cpu_threads[CONFIG_NR_CPUS];
static uintptr_t cpu_thread_hazards[CONFIG_NR_CPUS];
static unsigned int pending_ipis[CONFIG_NR_CPUS];
static unsigned int guest_ipi_sequences[CONFIG_NR_CPUS];
static unsigned char guest_executing[CONFIG_NR_CPUS];
static unsigned int spin_relax_counts[CONFIG_NR_CPUS];
static unsigned char ipi_idle_waiting[CONFIG_NR_CPUS];
static int ipi_wake_pipes[CONFIG_NR_CPUS][2] = {
	[0 ... CONFIG_NR_CPUS - 1] = { -1, -1 },
};
/*
 * The bytes written to each CPU's wake pipe, each counted once its write has
 * returned, and the bytes that CPU, the pipe's only reader, has read from it.
 * See darwin_ipi_idle_drain().
 */
static unsigned int ipi_wake_written[CONFIG_NR_CPUS];
static unsigned int ipi_wake_read[CONFIG_NR_CPUS];
static pthread_mutex_t futex_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t futex_condition = PTHREAD_COND_INITIALIZER;
static pthread_t carrier_threads[CONFIG_NR_CPUS];
static unsigned char carrier_joinable[CONFIG_NR_CPUS];

static void retire_cpu_carrier(void *value)
{
	struct cpu_thread_data *carrier = value;

	if (carrier == NULL)
		return;
	darwin_retire_cpu_thread(pthread_self());
	darwin_release_embedded_thread();
	free(carrier);
}

static void create_current_cpu_key(void)
{
	/* The destructor is the one lifetime boundary for a fixed vCPU carrier.
	 * It remains registered while custom UML longjmp moves execution between
	 * Linux task stacks, and runs only when that carrier finally exits.
	 */
	if (pthread_key_create(&current_cpu_key, retire_cpu_carrier) != 0 ||
	    pthread_key_create(&current_cpu_number_key, NULL) != 0)
		panic("Darwin: unable to create current CPU key");
	__atomic_store_n(&current_cpu_key_ready, 1, __ATOMIC_RELEASE);
}

static noinline int current_cpu_from_key(void)
{
	/* cpu_relax() reaches this on every spin iteration, so the read path
	 * carries no pthread_once.  Every carrier creates the key before it runs
	 * any Linux code, and a thread which reads before that has no carrier at
	 * all, for which CPU0 is already the answer the key would have given.
	 */
	if (__atomic_load_n(&current_cpu_key_ready, __ATOMIC_ACQUIRE) == 0)
		return 0;
	return (int)(uintptr_t)pthread_getspecific(current_cpu_number_key);
}

int uml_curr_cpu(void)
{
	long slot = __atomic_load_n(&current_cpu_slot, __ATOMIC_RELAXED);
	uintptr_t base;

	/*
	 * `current` asks for the CPU on every use, and pthread_getspecific() is
	 * a call into the host, which iOS pays an order of magnitude more for
	 * than macOS.  Read the key's word directly instead: TPIDRRO_EL0 holds
	 * the thread's TSD base, and the word lies current_cpu_slot bytes into
	 * it.  That layout is Darwin's own, not an interface, so each carrier
	 * checks it against pthread_getspecific() as it comes up, and any
	 * mismatch sends every reader back to the call.
	 */
	if (__builtin_expect(slot <= 0, 0))
		return current_cpu_from_key();
	__asm__ volatile("mrs %0, tpidrro_el0" : "=r" (base));
	return (int)*(const uintptr_t *)((base & ~(uintptr_t)7) +
					 (unsigned long)slot);
}

/* The boot thread owns the kernel until it hands CPU0 to a carrier, and each
 * carrier owns its own vCPU afterwards.  Any other host thread in this process
 * belongs to the emulator, not to UML.
 */
static uintptr_t boot_thread;

void darwin_adopt_boot_thread(void)
{
	__atomic_store_n(&boot_thread, (uintptr_t)pthread_self(),
			 __ATOMIC_RELEASE);
}

void darwin_release_boot_thread(void)
{
	__atomic_store_n(&boot_thread, 0, __ATOMIC_RELEASE);
}

int darwin_carrier_cpu(void)
{
	struct cpu_thread_data *carrier;
	uintptr_t owner;

	if (__atomic_load_n(&current_cpu_key_ready, __ATOMIC_ACQUIRE) != 0) {
		carrier = pthread_getspecific(current_cpu_key);
		if (carrier != NULL)
			return carrier->cpu;
	}
	owner = __atomic_load_n(&boot_thread, __ATOMIC_ACQUIRE);
	if (owner != 0 && pthread_equal(pthread_self(), (pthread_t)owner))
		return 0;
	return -1;
}

void darwin_publish_cpu_thread(int cpu, pthread_t thread)
{
	if (cpu < 0 || cpu >= CONFIG_NR_CPUS)
		panic("Darwin: invalid virtual CPU %d", cpu);
	__atomic_store_n(&cpu_threads[cpu], (uintptr_t)thread, __ATOMIC_RELEASE);
}

void darwin_retire_cpu_thread(pthread_t thread)
{
	uintptr_t retiring = (uintptr_t)thread;
	uintptr_t expected;
	int cpu;

	/* Stop new IPI senders from acquiring this pthread before waiting for a
	 * sender which already validated it.  A fixed carrier has no scheduler-time
	 * replacement; pthread_t stops being valid as soon as the detached Darwin
	 * pthread exits during whole-emulator shutdown.
	 */
	for (cpu = 0; cpu < uml_ncpus; cpu++) {
		expected = retiring;
		(void)__atomic_compare_exchange_n(&cpu_threads[cpu], &expected, 0, 0,
						  __ATOMIC_ACQ_REL,
						  __ATOMIC_ACQUIRE);
	}
	for (;;) {
		for (cpu = 0; cpu < uml_ncpus; cpu++)
			if (__atomic_load_n(&cpu_thread_hazards[cpu],
					    __ATOMIC_ACQUIRE) == retiring)
				break;
		if (cpu == uml_ncpus)
			return;
		sched_yield();
	}
}

static void name_cpu_carrier(int cpu)
{
	char digits[10];
	char name[32] = "uml-vcpu-";
	unsigned int value = (unsigned int)cpu;
	size_t digit_count = 0;
	size_t length = sizeof("uml-vcpu-") - 1;

	do {
		digits[digit_count++] = '0' + value % 10;
		value /= 10;
	} while (value != 0);
	while (digit_count != 0)
		name[length++] = digits[--digit_count];
	name[length++] = '-';
	name[length++] = 'c';
	name[length++] = 'a';
	name[length++] = 'r';
	name[length++] = 'r';
	name[length++] = 'i';
	name[length++] = 'e';
	name[length++] = 'r';
	name[length] = '\0';
	(void)pthread_setname_np(name);
}

/*
 * Whether this thread's TSD, at TPIDRRO_EL0, holds what pthread_getspecific()
 * returns for `key` at the key's slot.  The base must lie inside this
 * thread's own pthread structure, where Darwin keeps the TSD, and name the
 * thread in its first word, so nothing is read through a register whose
 * meaning has changed.
 */
static int current_cpu_key_matches(pthread_key_t key)
{
	unsigned long slot = (unsigned long)key * sizeof(void *);
	uintptr_t self = (uintptr_t)pthread_self();
	uintptr_t base;

	__asm__ volatile("mrs %0, tpidrro_el0" : "=r" (base));
	base &= ~(uintptr_t)7;
	if (base < self || base - self >= 4096 || slot == 0 || slot >= 8192 ||
	    *(const uintptr_t *)base != self)
		return 0;
	return *(void *const *)(base + slot) == pthread_getspecific(key);
}

static void check_current_cpu_slot(int cpu)
{
	long slot = (long)((unsigned long)current_cpu_number_key *
			   sizeof(void *));
	long expected = 0;

	/* The carrier key's value is never NULL here, which makes it the
	 * proof of the layout that a CPU0 number of NULL could not be. */
	if (!current_cpu_key_matches(current_cpu_key) ||
	    !current_cpu_key_matches(current_cpu_number_key)) {
		if (__atomic_exchange_n(&current_cpu_slot, -1L,
					__ATOMIC_RELAXED) >= 0)
			os_warn("Darwin: CPU%d's thread-specific data is not "
				"where expected; reading the CPU through "
				"pthread_getspecific()\n", cpu);
		return;
	}
	/* The first carrier enables the read; a refusal is never undone. */
	(void)__atomic_compare_exchange_n(&current_cpu_slot, &expected, slot, 0,
					  __ATOMIC_RELAXED, __ATOMIC_RELAXED);
}

void darwin_set_current_cpu(int cpu)
{
	struct cpu_thread_data *carrier;

	if (pthread_once(&current_cpu_once, create_current_cpu_key) != 0)
		panic("Darwin: unable to initialize current CPU key");
	carrier = pthread_getspecific(current_cpu_key);
	if (carrier == NULL || carrier->cpu != cpu)
		panic("Darwin: CPU%d is not running on its fixed carrier", cpu);
	check_current_cpu_slot(cpu);
	name_cpu_carrier(cpu);
	darwin_publish_cpu_thread(cpu, pthread_self());
}

void __attribute__((noreturn)) darwin_exit_cpu_carrier(void)
{
	struct cpu_thread_data *carrier;

	carrier = pthread_getspecific(current_cpu_key);
	if (carrier == NULL)
		panic("Darwin: shutdown requested outside a CPU carrier");
	/* Return to the host-managed native stack before pthread teardown.  Darwin
	 * libpthread never has to unwind from a Linux task stack in guest memory.
	 */
	UML_LONGJMP(&carrier->native_context, 1);
	panic("Darwin: native carrier context jump returned");
	__builtin_unreachable();
}

static void drain_ipis(int drain_pipe)
{
	int cpu = uml_curr_cpu();
	int previous;
	unsigned int pending;

	/*
	 * Linux hardirq/softirq exit leaves local IRQs disabled for the
	 * architecture entry code to restore.  Darwin can enter here either
	 * asynchronously from the pthread signal handler or cooperatively at a
	 * guest boundary, so provide that outer save/disable/restore pairing in
	 * both cases.
	 */
	previous = darwin_mask_irqs_trace();
	/*
	 * A sender leaves one pipe edge when the target is in host kernel or idle
	 * code.  Consume that edge whenever the corresponding pending mask is
	 * handled, not only after an idle wait.  Otherwise kernel-boundary delivery
	 * clears pending_ipis while stale bytes accumulate until the nonblocking
	 * pipe is full and can no longer wake a genuinely idle vCPU.  An idle exit
	 * which has just drained the pipe passes drain_pipe as 0.
	 */
	if (drain_pipe)
		darwin_ipi_idle_drain();
	pending = __atomic_exchange_n(&pending_ipis[cpu], 0, __ATOMIC_ACQUIRE);
	uml_ipi_handler_mask(pending);
	darwin_restore_irqs_trace(previous);
}

/*
 * A self-directed vector needs neither the wake pipe nor a Darwin signal: the
 * carrier publishing it is the carrier that will consume it, and it reaches an
 * IRQ-enabled boundary on its own.  Publishing the pending bit alone therefore
 * keeps this path safe to call with signals blocked.  It deliberately does not
 * bump guest_ipi_sequences: a local vector is always raised from kernel code,
 * never while this CPU executes a translated guest block, so forcing those
 * blocks to exit would only cost hot-path work with nothing to deliver.
 */
void os_raise_local_ipi(int vector)
{
	int cpu = uml_curr_cpu();

	if (cpu < 0 || cpu >= uml_ncpus || vector < 0 || vector >= 32)
		return;
	__atomic_fetch_or(&pending_ipis[cpu], 1U << vector, __ATOMIC_RELEASE);
}

static void poll_ipis(int pipe_handled)
{
	int cpu;

	if (darwin_task_shutdown_requested())
		darwin_exit_cpu_carrier();
	/* Finishing a reschedule batch may resume this task on another virtual
	 * CPU.  Recheck there before returning so callers never continue from an
	 * IPI boundary with a stale CPU identity or an already-pending local
	 * callback queue.  A pipe the caller dealt with is the first CPU's only.
	 */
	do {
		cpu = uml_curr_cpu();
		if (__atomic_load_n(&pending_ipis[cpu], __ATOMIC_ACQUIRE))
			drain_ipis(!pipe_handled);
		pipe_handled = 0;
	} while (cpu != uml_curr_cpu());
	if (darwin_task_shutdown_requested())
		darwin_exit_cpu_carrier();
}

void darwin_ipi_poll(void)
{
	poll_ipis(0);
}

/*
 * The poll of an idle exit which has just drained the wake pipe: it handles the
 * pending vectors without a second drain.  A byte which a sender writes after
 * that drain stays in the pipe and ends the next idle wait at once.
 */
void darwin_ipi_idle_poll(void)
{
	poll_ipis(1);
}

void darwin_cpu_relax(void)
{
	int cpu;

	asm volatile("yield" : : : "memory");
	/* Darwin signals are wake edges, not Linux interrupt frames.  A carrier
	 * waiting synchronously for remote kernel work must therefore service a
	 * pending call-function IPI itself; otherwise two vCPUs can wait on one
	 * another forever inside csd_lock_wait().  Cooperative per-CPU timers also
	 * need a kernel spin boundary: an rwsem optimistic spinner otherwise never
	 * receives the tick which sets need_resched(), can monopolize its carrier,
	 * and prevents an RCU grace period from completing.
	 *
	 * Only enter Linux interrupt code when local IRQs are enabled.  Throttle the
	 * timer check because every call reads the monotonic clock, while keeping IPI
	 * service immediate.  Each index has exactly one fixed carrier writer.
	 */
	if (!um_get_signals())
		return;
	cpu = uml_curr_cpu();
	if (__atomic_load_n(&pending_ipis[cpu], __ATOMIC_ACQUIRE) != 0)
		darwin_ipi_poll();
	/* IPI completion can migrate this task before it resumes. */
	cpu = uml_curr_cpu();
	if ((++spin_relax_counts[cpu] & 0xffU) == 0)
		darwin_timer_kernel_checkpoint();
}

int darwin_ipi_idle_fd(void)
{
	return ipi_wake_pipes[uml_curr_cpu()][0];
}

void darwin_ipi_idle_begin(void)
{
	__atomic_store_n(&ipi_idle_waiting[uml_curr_cpu()], 1, __ATOMIC_RELEASE);
}

/*
 * os_send_ipi() writes the wake pipe only when it makes the pending mask
 * non-zero, and sends no signal to a CPU it finds marked idle.  A bit which is
 * already set when the idle wait starts therefore has no pipe edge behind it:
 * os_raise_local_ipi() never writes one.  The tick's irq_work_tick() backstop
 * can run work raised earlier in the same timer interrupt, which leaves the
 * local bit set with nothing queued and so lets NO_HZ stop the tick.  Blocking
 * on top of such a bit absorbs every later remote vector without a wake: a
 * reschedule sent to this CPU then waits for an unrelated timer while its task
 * stays runnable.  The idle path reads the mask after publishing the idle state
 * and polls instead of blocking when anything is pending.
 */
int darwin_ipi_idle_pending(void)
{
	return __atomic_load_n(&pending_ipis[uml_curr_cpu()],
			       __ATOMIC_ACQUIRE) != 0;
}

void darwin_ipi_idle_end(void)
{
	__atomic_store_n(&ipi_idle_waiting[uml_curr_cpu()], 0, __ATOMIC_RELEASE);
}

/*
 * Write one byte to the wake pipe of `cpu', and count it once it is there, so
 * that the CPU's drain knows it is owed (see darwin_ipi_idle_drain()).
 * Returns what write() returns, with its errno.
 */
static ssize_t ipi_wake(int cpu)
{
	char wake = 1;
	ssize_t written = write(ipi_wake_pipes[cpu][1], &wake, sizeof(wake));

	if (written == 1)
		__atomic_fetch_add(&ipi_wake_written[cpu], 1, __ATOMIC_RELEASE);
	return written;
}

/*
 * Wake one secondary CPU that is in its idle wait, through the pipe that wait
 * already reads, so that its idle exit can dispatch host descriptor events
 * for a CPU0 that is late (see darwin_irq_dispatch()).  No vector is raised
 * and no signal is sent, so a CPU running guest code is never interrupted.
 * Only the IRQ notification thread calls it.  Returns 1 if a CPU was woken, 0
 * if none is idle, and -1 if there is no secondary CPU.
 */
int darwin_wake_idle_secondary(void)
{
	static unsigned int cursor;
	int ncpus = uml_ncpus;
	int step;

	if (ncpus < 2)
		return -1;
	for (step = 1; step < ncpus; step++) {
		int cpu = 1 + (int)((cursor + (unsigned int)step) %
				    (unsigned int)(ncpus - 1));

		if (!__atomic_load_n(&ipi_idle_waiting[cpu], __ATOMIC_ACQUIRE) ||
		    ipi_wake_pipes[cpu][1] < 0)
			continue;
		cursor = (unsigned int)cpu;
		/* A full pipe already holds a wake for it. */
		if (ipi_wake(cpu) == 1 || errno == EAGAIN)
			return 1;
	}
	return 0;
}

/*
 * Raise `vector' for a host worker's finished call (host_call.c).  The
 * worker is no carrier and has no hazard slot, so it never signals: it picks
 * a CPU that reaches the vector without one.  That is `preferred' (the CPU the
 * call was queued on) or another CPU in its idle wait, which wakes on its
 * pipe, else one that runs translated guest code, which leaves at its next
 * block, else `preferred', whose kernel code takes the vector at its next
 * interrupt boundary.  The vector's handler takes every finished call, so a
 * CPU that finds none left has lost nothing.
 */
static int host_call_cpu(int preferred)
{
	int ncpus = uml_ncpus;
	int cpu = preferred >= 0 && preferred < ncpus ? preferred : 0;
	int guest = -1;
	int step;

	for (step = 0; step < ncpus; step++) {
		int other = (cpu + step) % ncpus;

		if (__atomic_load_n(&ipi_idle_waiting[other], __ATOMIC_ACQUIRE))
			return other;
		if (guest < 0 &&
		    __atomic_load_n(&guest_executing[other], __ATOMIC_ACQUIRE))
			guest = other;
	}
	return guest >= 0 ? guest : cpu;
}

void os_send_host_call_ipi(int preferred, int vector)
{
	unsigned int previous;
	int cpu;

	if (vector < 0 || vector >= 32)
		return;
	cpu = host_call_cpu(preferred);
	__atomic_fetch_add(&guest_ipi_sequences[cpu], 1, __ATOMIC_RELEASE);
	previous = __atomic_fetch_or(&pending_ipis[cpu], 1U << vector,
				     __ATOMIC_RELEASE);
	/* As os_send_ipi(): a pipe byte for every transition to pending, unless
	 * the CPU runs guest code, which polls the sequence instead.
	 */
	if (previous == 0 &&
	    !__atomic_load_n(&guest_executing[cpu], __ATOMIC_ACQUIRE) &&
	    ipi_wake_pipes[cpu][1] >= 0)
		(void)ipi_wake(cpu);
}

unsigned int darwin_ipi_guest_snapshot(const unsigned int **sequence)
{
	int cpu = uml_curr_cpu();

	*sequence = &guest_ipi_sequences[cpu];
	return __atomic_load_n(*sequence, __ATOMIC_ACQUIRE);
}

void darwin_ipi_guest_begin(void)
{
	__atomic_store_n(&guest_executing[uml_curr_cpu()], 1, __ATOMIC_RELEASE);
}

void darwin_ipi_guest_end(void)
{
	__atomic_store_n(&guest_executing[uml_curr_cpu()], 0, __ATOMIC_RELEASE);
}

void darwin_wake_cpu_threads_for_shutdown(void)
{
	int current = uml_curr_cpu();
	int cpu;

	/* A sequence change makes every execution engine leave translated guest
	 * code at its next bounded block.  The pipe wakes an idle carrier.  No Linux
	 * IPI vector is queued: the normal STOP vector deliberately parks a CPU and
	 * would prevent the host pthread lifetime barrier from completing.
	 */
	for (cpu = 0; cpu < uml_ncpus; cpu++) {
		if (cpu == current)
			continue;
		__atomic_fetch_add(&guest_ipi_sequences[cpu], 1, __ATOMIC_RELEASE);
		if (ipi_wake_pipes[cpu][1] >= 0 && ipi_wake(cpu) < 0 &&
		    errno != EAGAIN)
			os_warn("Darwin: unable to wake CPU%d for shutdown: %d\n",
				cpu, errno);
	}
	/* CPUs parked in os_futex_wait() have no idle pipe to read. */
	pthread_mutex_lock(&futex_lock);
	pthread_cond_broadcast(&futex_condition);
	pthread_mutex_unlock(&futex_lock);
}

/*
 * Take the bytes an idle wait reported in the wake pipe, or a drain found
 * owed.  This CPU is the pipe's only reader and `bytes' of them are there, so
 * a read returns at once whatever the descriptor's status flags are.  The
 * first read asks for more than was counted, which takes a byte that landed
 * since the wait looked as well and so leaves none behind to end the next
 * wait; the reads that may follow take no more than what is still known to be
 * there.  Every byte read is counted, so one a writer has yet to count leaves
 * the read count ahead of the written one for a moment.
 */
void darwin_ipi_idle_consume(long bytes)
{
	char buffer[64];
	size_t size = sizeof(buffer);
	int cpu = uml_curr_cpu();
	int fd = ipi_wake_pipes[cpu][0];
	unsigned int taken = 0;
	int saved_errno = errno;

	if (fd < 0)
		return;
	while (bytes > 0) {
		ssize_t count = read(fd, buffer, size);

		if (count <= 0)
			break;
		taken += (unsigned int)count;
		bytes -= count;
		if (bytes > 0 && bytes < (long)sizeof(buffer))
			size = (size_t)bytes;
	}
	if (taken != 0)
		__atomic_store_n(&ipi_wake_read[cpu], ipi_wake_read[cpu] + taken,
				 __ATOMIC_RELAXED);
	errno = saved_errno;
}

/*
 * Take the bytes the wake pipe owes: those counted written and not yet read.
 * A drain usually owes none, for a sender writes a byte only when it makes the
 * pending mask non-zero for a CPU that is not running guest code, and a local
 * vector has none, so it costs no host call then.  A byte whose write has not
 * been counted yet is left like one written after the drain: a later drain
 * takes it, or it ends the next idle wait at once, whose exit takes it.  The
 * sender set its vector before it wrote, so whatever the drain takes, the
 * pending mask the caller reads next holds the vectors behind it.
 */
void darwin_ipi_idle_drain(void)
{
	int cpu = uml_curr_cpu();
	int owed = (int)(__atomic_load_n(&ipi_wake_written[cpu],
					 __ATOMIC_ACQUIRE) -
			 __atomic_load_n(&ipi_wake_read[cpu], __ATOMIC_RELAXED));

	if (owed > 0)
		darwin_ipi_idle_consume(owed);
}

static void ipi_signal_handler(int signal)
{
	int saved_errno = errno;

	(void)signal;
	/* pthread_kill() is only a wake edge.  Running Linux hardirq and scheduler
	 * code from an arbitrary Darwin signal frame can enter libpthread while
	 * the interrupted thread owns one of its locks.  The pending vector is
	 * drained at the next translated-guest, syscall, timer, or idle boundary.
	 */
	errno = saved_errno;
}

void os_local_ipi_enable(void)
{
	/* IPI signals only wake; logical IRQ state controls cooperative drain. */
}

void os_local_ipi_disable(void)
{
	/* IPI signals only wake; logical IRQ state controls cooperative drain. */
}

int os_send_ipi(int cpu, int vector)
{
	unsigned int previous_pending;
	int target_in_guest;
	int pipe_error = 0;
	int sender;
	uintptr_t target;
	int error;

	if (cpu < 0 || cpu >= uml_ncpus || vector < 0 || vector >= 32)
		return -EINVAL;
	/* Make a translated target leave at its next bounded block even if the
	 * Darwin signal is delayed or resumes the interrupted host instruction.
	 */
	__atomic_fetch_add(&guest_ipi_sequences[cpu], 1, __ATOMIC_RELEASE);
	previous_pending = __atomic_fetch_or(&pending_ipis[cpu], 1U << vector,
					    __ATOMIC_RELEASE);
	target_in_guest = __atomic_load_n(&guest_executing[cpu],
					  __ATOMIC_ACQUIRE);
	/* A pipe is the reliable idle wake transport.  Darwin can restart an
	 * interrupted pthread wait even when a signal handler is meant to be only
	 * a wake edge.  One byte is sufficient for every transition
	 * from no pending vectors to at least one; the pending bitmask coalesces
	 * later IPIs until the target drains it.  A target already executing guest
	 * code observes guest_ipi_sequences at every translated block and must not
	 * receive a pipe byte: there is no host wait to wake, and its boundary will
	 * consume the pending mask directly.
	 */
	if (previous_pending == 0 && !target_in_guest &&
	    ipi_wake_pipes[cpu][1] >= 0 && ipi_wake(cpu) < 0 &&
	    errno != EAGAIN)
		pipe_error = -errno;
	/* An idle target is waiting on the pipe above.  Avoid a Darwin signal for
	 * that common case: pthread_kill() is substantially more expensive than
	 * the coalesced pipe edge and was the dominant active cost in SMP wakeup
	 * profiles.  The idle flag is published before the idle wait, so an edge
	 * sent during the transition remains readable when the target starts
	 * waiting.
	 */
	if (pipe_error == 0 &&
	    __atomic_load_n(&ipi_idle_waiting[cpu], __ATOMIC_ACQUIRE))
		return 0;
	/* A translated target polls guest_ipi_sequences every block.  It needs
	 * neither the much slower pthread_kill() nor an asynchronous host frame;
	 * the normal interrupt boundary below will drain pending_ipis safely.
	 */
	if (pipe_error == 0 && target_in_guest)
		return 0;
	sender = uml_curr_cpu();
	/* Publish the target as a hazard before validating it.  A retiring target
	 * either observes the hazard and stays alive through pthread_kill(), or it
	 * publishes its replacement first and makes this sender retry.  This also
	 * removes an uncatchable Darwin libpthread hard-trap race under fork/I/O
	 * pressure without serializing every IPI on the scheduler mutex.
	 */
	for (;;) {
		target = __atomic_load_n(&cpu_threads[cpu], __ATOMIC_ACQUIRE);
		if (target == 0)
			return pipe_error;
		__atomic_store_n(&cpu_thread_hazards[sender], target,
				 __ATOMIC_RELEASE);
		if (__atomic_load_n(&cpu_threads[cpu], __ATOMIC_ACQUIRE) ==
		    target)
			break;
		__atomic_store_n(&cpu_thread_hazards[sender], 0,
				 __ATOMIC_RELEASE);
	}
	error = pthread_kill((pthread_t)target, DARWIN_IPI_SIGNAL);
	__atomic_store_n(&cpu_thread_hazards[sender], 0, __ATOMIC_RELEASE);
	if (error == 0 || error == ESRCH)
		return 0;
	return pipe_error != 0 ? pipe_error : -error;
}

/*
 * XNU delivers a signal to a thread in streaming mode without leaving it, and
 * the return loses the upper bits of the Z registers, so when the run
 * implements SME no asynchronous signal may reach a carrier while it can run
 * translated streaming code.  The IPI wake signal stays blocked on such a
 * carrier throughout, the idle wait included; it is only a wake edge, and the
 * idle wait ends on the wake pipe, which every sender writes before it would
 * signal.  Every other carrier wait polls the pending IPIs or does not rely
 * on its EINTR.  The process-directed signals stay blocked on carriers from
 * their creation, so the process takes them on a thread that runs no guest:
 * the launcher, or a thread of the embedding host.
 */
static int carriers_block_async_signals(void)
{
#ifdef CONFIG_UML_ARM64_SME
	return darwin_uml_guest_sme_vector_length() != 0;
#else
	return 0;
#endif
}

static void add_carrier_blocked_signals(sigset_t *set)
{
	static const int process_signals[] = {
		DARWIN_IPI_SIGNAL, SIGINT, SIGTERM, SIGHUP, SIGQUIT, SIGCHLD,
	};
	unsigned int index;

	if (!carriers_block_async_signals())
		return;
	for (index = 0; index < sizeof(process_signals) /
		     sizeof(process_signals[0]); index++)
		sigaddset(set, process_signals[index]);
}

static void *cpu_carrier(void *argument)
{
	struct cpu_thread_data *data = argument;
	void *stack;
	jmp_buf *switch_buffer;
	sigset_t timer;
	int primary;

	if (pthread_once(&current_cpu_once, create_current_cpu_key) != 0 ||
	    pthread_setspecific(current_cpu_key, data) != 0 ||
	    pthread_setspecific(current_cpu_number_key,
				(void *)(uintptr_t)data->cpu) != 0)
		panic("Darwin: unable to register fixed CPU carrier");
	darwin_set_current_cpu(data->cpu);
	if (setjmp(data->native_context) != 0)
		return NULL;
	primary = data->primary;
	if (primary) {
		stack = data->stack;
		switch_buffer = data->switch_buffer;

		/* Darwin signal stacks are pthread state, so install CPU0's on the
		 * actual carrier rather than on the launcher which supervises shutdown.
		 */
		set_sigstack(NULL, 0);
		new_thread(stack, switch_buffer, uml_finishsetup);
		/* Before SMP switches to cooperative timers, ITIMER_REAL belongs to
		 * CPU0.  The carrier was deliberately created with SIGALRM blocked.
		 */
		sigemptyset(&timer);
		sigaddset(&timer, SIGALRM);
		if (pthread_sigmask(SIG_UNBLOCK, &timer, NULL) != 0)
			panic("Darwin: unable to enable CPU0 timer signal");
		UML_LONGJMP(switch_buffer, 1);
		panic("Darwin: CPU0 carrier context jump returned");
		return NULL;
	}

	uml_start_secondary(data);
	panic("Darwin: CPU carrier returned unexpectedly");
	return NULL;
}

static int start_cpu_carrier(int cpu, int primary, void *stack,
			     jmp_buf *switch_buffer)
{
	struct cpu_thread_data *data;
	pthread_t thread;
	sigset_t block;
	sigset_t previous;
	int mask_set = 0;
	int error;

	data = malloc(sizeof(*data));
	if (data == NULL)
		return -ENOMEM;
	data->cpu = cpu;
	data->primary = primary;
	data->stack = stack;
	data->switch_buffer = switch_buffer;
	if (!darwin_reserve_embedded_thread()) {
		free(data);
		return -ESHUTDOWN;
	}
	sigemptyset(&block);
	sigaddset(&block, SIGALRM);
	add_carrier_blocked_signals(&block);
	error = pthread_sigmask(SIG_BLOCK, &block, &previous);
	if (error == 0) {
		mask_set = 1;
		error = pthread_create(&thread, NULL, cpu_carrier, data);
	}
	if (mask_set && pthread_sigmask(SIG_SETMASK, &previous, NULL) != 0)
		panic("Darwin: unable to restore CPU creator signal mask");
	if (error != 0) {
		darwin_release_embedded_thread();
		free(data);
		return -error;
	}
	/* The creator records the carrier before it can release its own
	 * reservation, so the run end finds every carrier recorded.
	 */
	carrier_threads[cpu] = thread;
	__atomic_store_n(&carrier_joinable[cpu], 1, __ATOMIC_RELEASE);
	return 0;
}

/*
 * A carrier releases its run reservation from its key destructor and then
 * still returns through this image and libpthread's exit.  After every carrier
 * has released, the run end joins them all, so none can execute the image once
 * the loader unmaps it.  Each join waits only for that short tail.
 */
int darwin_join_cpu_carriers(void)
{
	int cpu;
	int error;

	for (cpu = 0; cpu < CONFIG_NR_CPUS; cpu++) {
		if (!__atomic_load_n(&carrier_joinable[cpu], __ATOMIC_ACQUIRE))
			continue;
		error = pthread_join(carrier_threads[cpu], NULL);
		if (error != 0)
			return -error;
		carrier_joinable[cpu] = 0;
	}
	return 0;
}

int darwin_start_primary_cpu_carrier(void *stack, jmp_buf *switch_buffer)
{
	const int error = start_cpu_carrier(0, 1, stack, switch_buffer);

	/* CPU0's carrier registers itself before it runs any Linux code, so the
	 * boot thread stops owning the kernel as soon as that carrier exists.
	 */
	if (error == 0)
		darwin_release_boot_thread();
	return error;
}

int os_start_cpu_thread(int cpu)
{
	return start_cpu_carrier(cpu, 0, NULL, NULL);
}

void os_start_secondary(void *argument, jmp_buf *switch_buffer)
{
	(void)argument;
	UML_LONGJMP(switch_buffer, 1);
}

void __attribute__((noreturn)) os_restart_secondary(void *stack,
						     jmp_buf *switch_buffer)
{
	/* Hotplug restarts the idle task at the top of its Linux kernel stack while
	 * retaining the same permanent vCPU carrier and all of its host TLS.
	 */
	new_thread(stack, switch_buffer, new_thread_handler);
	UML_LONGJMP(switch_buffer, 1);
	panic("Darwin: secondary carrier context jump returned");
	__builtin_unreachable();
}

void os_init_smp(void)
{
	struct sigaction action = { };
	sigset_t unblock;
	int cpu;

	for (cpu = 0; cpu < uml_ncpus; cpu++) {
		if (pipe(ipi_wake_pipes[cpu]) < 0)
			panic("Darwin: unable to create CPU%d IPI wake pipe: %d",
			      cpu, errno);
		if (os_set_fd_block(ipi_wake_pipes[cpu][0], 0) < 0)
			panic("Darwin: unable to configure CPU%d IPI read pipe", cpu);
		if (os_set_fd_block(ipi_wake_pipes[cpu][1], 0) < 0)
			panic("Darwin: unable to configure CPU%d IPI write pipe", cpu);
		(void)os_set_exec_close(ipi_wake_pipes[cpu][0]);
		(void)os_set_exec_close(ipi_wake_pipes[cpu][1]);
	}

	action.sa_handler = ipi_signal_handler;
	/* The handler deliberately does not run Linux interrupt code.  Its only
	 * purpose is to make a target blocked in a host wait return to the idle
	 * boundary, where darwin_ipi_poll() can drain the pending vector safely.
	 * SA_RESTART defeats that contract on Darwin and can leave a reschedule
	 * IPI pending indefinitely while an idle vCPU remains asleep.
	 */
	action.sa_flags = SA_ONSTACK;
	sigfillset(&action.sa_mask);
	if (sigaction(DARWIN_IPI_SIGNAL, &action, NULL) < 0)
		panic("Darwin: unable to install IPI handler: %d", errno);
	sigemptyset(&unblock);
	sigaddset(&unblock, DARWIN_IPI_SIGNAL);
	/* CPU0's carrier runs this; later carriers inherit its mask. */
	if (pthread_sigmask(carriers_block_async_signals() ? SIG_BLOCK :
			    SIG_UNBLOCK, &unblock, NULL) != 0)
		panic("Darwin: unable to set the IPI wake signal mask");
	darwin_set_current_cpu(0);
}

void os_idle_prepare(void)
{
	darwin_ipi_poll();
}

int os_futex_wait(void *address, unsigned int value)
{
	int stopping;

	/* A CPU parked here before it is brought up, or after it went offline,
	 * reaches no IPI boundary.  Shutdown wakes it here instead, and its
	 * carrier retires like one that stopped at a boundary.
	 */
	pthread_mutex_lock(&futex_lock);
	while (!(stopping = darwin_task_shutdown_requested()) &&
	       __atomic_load_n((unsigned int *)address, __ATOMIC_ACQUIRE) == value)
		pthread_cond_wait(&futex_condition, &futex_lock);
	pthread_mutex_unlock(&futex_lock);
	if (stopping && __atomic_load_n(&current_cpu_key_ready, __ATOMIC_ACQUIRE) &&
	    pthread_getspecific(current_cpu_key) != NULL)
		darwin_exit_cpu_carrier();
	return 0;
}

int os_futex_wake(void *address)
{
	(void)address;
	pthread_mutex_lock(&futex_lock);
	pthread_cond_broadcast(&futex_condition);
	pthread_mutex_unlock(&futex_lock);
	return 0;
}
