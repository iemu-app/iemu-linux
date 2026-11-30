/* SPDX-License-Identifier: GPL-2.0 */
#ifndef __UM_HOST_CALL_H
#define __UM_HOST_CALL_H

#include <os.h>

/*
 * Host calls made by host workers (Darwin hosts only).  A call that can block
 * the host thread, a disk read or a flush, is made by one of a fixed set of
 * host threads, so the vCPU of the task that needs it runs other tasks
 * meanwhile, and an interrupt ends it:
 *
 * - um_host_call() queues @call and returns @call->run's result once a worker
 *   has run it.  It spins for host_call.spin_us microseconds (a module
 *   parameter, 0 by default) and then sleeps, uninterruptibly, until the
 *   completion interrupt wakes it.  It may sleep and is for task context; it
 *   sets ->done, ->context and ->state.
 * - um_host_call_submit() queues @call and returns; the completion interrupt
 *   runs @call->done, in hard interrupt context, with @call->result set.
 *   @call stays the caller's, untouched by the kernel, until then.
 *
 * Calls run in the order they were queued, as many at once as there are
 * workers (um_host_call_workers()), and end in any order.  A call that has
 * started runs to its end; nothing cancels it, and the guest's end waits for
 * the calls under way and abandons the queued ones.  A system suspend first
 * waits until every queued call has run (um_host_calls_drain()), since the
 * host may hold the suspended guest and a worker still writes its memory.  @call->run is host code
 * (an os-Darwin function), never kernel code, and it should not wait without
 * bound, which would hold a worker that every other caller shares.  Its result
 * passes through unchanged; the os_* convention is a count or a negated host
 * errno.  Before the workers start, or without SMP, a call runs at once in
 * the caller, and ->done then runs before um_host_call_submit() returns.
 */
void um_host_call_submit(struct os_host_call *call);
long um_host_call(struct os_host_call *call);
int um_host_call_workers(void);
void um_host_calls_drain(void);
/* The completion vector's handler (arch/um/kernel/smp.c). */
void um_host_call_interrupt(void);

/* File calls, with the results of the os_*_file() functions they make. */
long um_host_pread(int fd, void *buffer, unsigned long length,
		   unsigned long long offset);
long um_host_pwrite(int fd, const void *buffer, unsigned long length,
		    unsigned long long offset);
long um_host_preadv(int fd, const struct os_iovec *vector, int count,
		    unsigned long long offset);
long um_host_pwritev(int fd, const struct os_iovec *vector, int count,
		     unsigned long long offset);
long um_host_fsync(int fd);
long um_host_falloc_punch(int fd, unsigned long long offset,
			  unsigned long length);
long um_host_falloc_zeroes(int fd, unsigned long long offset,
			   unsigned long length);

#endif
