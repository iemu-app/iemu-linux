// SPDX-License-Identifier: GPL-2.0
/*
 * The kernel's side of host calls made by host workers (asm/host_call.h);
 * os-Darwin/host_call.c is the host's.
 */

#include <linux/completion.h>
#include <linux/cpumask.h>
#include <linux/init.h>
#include <linux/minmax.h>
#include <linux/moduleparam.h>
#include <linux/printk.h>
#include <linux/sched/clock.h>
#include <linux/time64.h>
#include <linux/smp.h>
#include <asm/host_call.h>
#include <os.h>
#include <smp.h>

#undef MODULE_PARAM_PREFIX
#define MODULE_PARAM_PREFIX "host_call."

static int host_call_workers;

/*
 * How long um_host_call() spins for its call before it sleeps, for a caller
 * whose calls are often over sooner than a sleep's two wakes.  None by
 * default: on an Android boot a worker took longer to wake than 30 us of
 * spinning.
 */
static unsigned int host_call_spin_us;
module_param_named(spin_us, host_call_spin_us, uint, 0644);

int um_host_call_workers(void)
{
	return READ_ONCE(host_call_workers);
}

static void host_call_queue(struct os_host_call *call)
{
	call->cpu = raw_smp_processor_id();
	os_host_call_queue(call);
}

void um_host_call_submit(struct os_host_call *call)
{
	if (!READ_ONCE(host_call_workers)) {
		call->result = call->run(call);
		call->done(call);
		return;
	}
	call->state = OS_HOST_CALL_INTERRUPT;
	host_call_queue(call);
}

void um_host_calls_drain(void)
{
	os_host_calls_drain();
}

void um_host_call_interrupt(void)
{
	struct os_host_call *call = os_host_calls_completed();
	struct os_host_call *first = NULL;
	struct os_host_call *next;

	/* The list holds the last call first; end them in the order they
	 * finished.  A call may be gone once its ->done has run.
	 */
	for (; call; call = next) {
		next = call->next;
		call->next = first;
		first = call;
	}
	for (call = first; call; call = next) {
		next = call->next;
		call->done(call);
	}
}

static void host_call_wake(struct os_host_call *call)
{
	complete(call->context);
}

long um_host_call(struct os_host_call *call)
{
	DECLARE_COMPLETION_ONSTACK(done);
	u64 spin_ns = (u64)READ_ONCE(host_call_spin_us) * NSEC_PER_USEC;
	int spinning = OS_HOST_CALL_SPIN;
	u64 start;

	might_sleep();
	if (!READ_ONCE(host_call_workers))
		return call->run(call);
	call->done = host_call_wake;
	call->context = &done;
	call->state = OS_HOST_CALL_SPIN;
	host_call_queue(call);
	/* cpu_relax() serves this CPU's interrupts while it spins. */
	start = local_clock();
	while (local_clock() - start < spin_ns) {
		if (smp_load_acquire(&call->state) == OS_HOST_CALL_FINISHED)
			return call->result;
		cpu_relax();
	}
	/* The worker has finished in the meantime, or will interrupt.  A
	 * failed exchange orders nothing, so the result is read after an
	 * acquire of the state the worker released.
	 */
	if (!try_cmpxchg(&call->state, &spinning, OS_HOST_CALL_INTERRUPT)) {
		(void)smp_load_acquire(&call->state);
		return call->result;
	}
	wait_for_completion(&done);
	return call->result;
}

static long host_file_call(struct os_host_file_call *file)
{
	file->call.run = os_host_file_call_run;
	return um_host_call(&file->call);
}

long um_host_pread(int fd, void *buffer, unsigned long length,
		   unsigned long long offset)
{
	struct os_host_file_call file = {
		.op = OS_HOST_FILE_PREAD, .fd = fd, .buffer = buffer,
		.length = length, .offset = offset,
	};

	return host_file_call(&file);
}

long um_host_pwrite(int fd, const void *buffer, unsigned long length,
		    unsigned long long offset)
{
	struct os_host_file_call file = {
		.op = OS_HOST_FILE_PWRITE, .fd = fd, .buffer = (void *)buffer,
		.length = length, .offset = offset,
	};

	return host_file_call(&file);
}

long um_host_preadv(int fd, const struct os_iovec *vector, int count,
		    unsigned long long offset)
{
	struct os_host_file_call file = {
		.op = OS_HOST_FILE_PREADV, .fd = fd, .buffer = (void *)vector,
		.length = count, .offset = offset,
	};

	return host_file_call(&file);
}

long um_host_pwritev(int fd, const struct os_iovec *vector, int count,
		     unsigned long long offset)
{
	struct os_host_file_call file = {
		.op = OS_HOST_FILE_PWRITEV, .fd = fd, .buffer = (void *)vector,
		.length = count, .offset = offset,
	};

	return host_file_call(&file);
}

long um_host_fsync(int fd)
{
	struct os_host_file_call file = { .op = OS_HOST_FILE_FSYNC, .fd = fd };

	return host_file_call(&file);
}

long um_host_falloc_punch(int fd, unsigned long long offset,
			  unsigned long length)
{
	struct os_host_file_call file = {
		.op = OS_HOST_FILE_PUNCH, .fd = fd, .length = length,
		.offset = offset,
	};

	return host_file_call(&file);
}

long um_host_falloc_zeroes(int fd, unsigned long long offset,
			   unsigned long length)
{
	struct os_host_file_call file = {
		.op = OS_HOST_FILE_ZEROES, .fd = fd, .length = length,
		.offset = offset,
	};

	return host_file_call(&file);
}

/*
 * Two workers per CPU, at least four: a disk keeps at most one per CPU busy
 * (ubd), which leaves the rest to other callers.  The workers start once the
 * CPUs are up, before the drivers that use them.
 */
static int __init host_calls_init(void)
{
#ifdef CONFIG_SMP
	int count = clamp(2 * (int)num_online_cpus(), 4, 32);
	int started = os_host_calls_start(count, UML_IPI_HOST_CALL);

	if (started < 0) {
		pr_warn("host calls: no host worker started (%d); calls block their CPU\n",
			started);
		return 0;
	}
	WRITE_ONCE(host_call_workers, started);
#endif
	return 0;
}
core_initcall(host_calls_init);
