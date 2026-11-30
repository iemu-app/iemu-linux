// SPDX-License-Identifier: GPL-2.0

/*
 * Host workers: host threads that make host calls for the kernel.
 *
 * A worker takes calls in the order the kernel queued them and runs each to
 * its end; calls queued together run concurrently, one per worker, and finish
 * in any order.  A finished call goes on the completion list, and the worker
 * raises the completion vector on a CPU (os_send_host_call_ipi()), whose
 * handler takes the whole list (os_host_calls_completed()) and runs each
 * call's ->done.
 *
 * A caller that spins for its call (OS_HOST_CALL_SPIN) takes the result
 * itself when the worker finishes in time, and the call raises nothing.
 *
 * The workers block every signal, never run kernel code and have the QoS of
 * the CPU that starts them.  A drain waits until every queued call has run and
 * no worker touches the kernel's memory, as a suspend that the host may hold
 * needs.  A stop lets the calls under way finish and abandons the ones still
 * queued: it comes after the kernel's last call, or when the host ends the
 * run, whose kernel waits for nothing any more.
 */

#include <errno.h>
#include <pthread.h>
#include <pthread/qos.h>
#include <os.h>

#define HOST_CALL_WORKERS_MAX 32

static pthread_mutex_t queue_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t queue_ready = PTHREAD_COND_INITIALIZER;
static pthread_cond_t queue_drained = PTHREAD_COND_INITIALIZER;
/* Calls queued or under way, under queue_lock. */
static int busy;
static struct os_host_call *queue_head;
static struct os_host_call **queue_tail = &queue_head;
static int stopping;
static pthread_t workers[HOST_CALL_WORKERS_MAX];
static int worker_count;
static int completion_vector;
/* Finished calls, last first; the interrupt takes them all at once. */
static struct os_host_call *completed;

static void finish(struct os_host_call *call)
{
	int spinning = OS_HOST_CALL_SPIN;
	struct os_host_call *head;
	int cpu = call->cpu;

	/* The releases publish the call's result, and what its host call
	 * wrote, to the caller or to the interrupt that takes the list.  The
	 * call may be gone once either has it.
	 */
	if (__atomic_compare_exchange_n(&call->state, &spinning,
					OS_HOST_CALL_FINISHED, 0,
					__ATOMIC_RELEASE, __ATOMIC_ACQUIRE))
		return;
	head = __atomic_load_n(&completed, __ATOMIC_RELAXED);
	do {
		call->next = head;
	} while (!__atomic_compare_exchange_n(&completed, &head, call, 1,
					      __ATOMIC_RELEASE,
					      __ATOMIC_RELAXED));
#if IS_ENABLED(CONFIG_SMP)
	os_send_host_call_ipi(cpu, completion_vector);
#else
	(void)cpu;
#endif
}

static void *host_worker(void *unused)
{
	(void)unused;
	os_fix_helper_thread_signals();
	os_set_thread_name("uml-host-call");
	pthread_mutex_lock(&queue_lock);
	for (;;) {
		struct os_host_call *call;

		while (queue_head == NULL && !stopping)
			pthread_cond_wait(&queue_ready, &queue_lock);
		if (stopping)
			break;
		call = queue_head;
		queue_head = call->next;
		if (queue_head == NULL)
			queue_tail = &queue_head;
		pthread_mutex_unlock(&queue_lock);
		call->result = call->run(call);
		finish(call);
		pthread_mutex_lock(&queue_lock);
		if (--busy == 0)
			pthread_cond_broadcast(&queue_drained);
	}
	pthread_mutex_unlock(&queue_lock);
	return NULL;
}

int os_host_calls_start(int count, int vector)
{
	qos_class_t qos = qos_class_self();
	pthread_attr_t attributes;
	int error = 0;

	if (count < 1 || count > HOST_CALL_WORKERS_MAX)
		return -EINVAL;
	error = pthread_attr_init(&attributes);
	if (error != 0)
		return -error;
	/* A worker runs the waits of the CPUs' tasks, at their QoS. */
	if (qos != QOS_CLASS_UNSPECIFIED)
		(void)pthread_attr_set_qos_class_np(&attributes, qos, 0);
	completion_vector = vector;
	pthread_mutex_lock(&queue_lock);
	stopping = 0;
	while (worker_count < count) {
		error = pthread_create(&workers[worker_count], &attributes,
				       host_worker, NULL);
		if (error != 0)
			break;
		worker_count++;
	}
	pthread_mutex_unlock(&queue_lock);
	pthread_attr_destroy(&attributes);
	if (error != 0 && worker_count == 0)
		return -error;
	return worker_count;
}

void os_host_calls_stop(void)
{
	int index;

	pthread_mutex_lock(&queue_lock);
	stopping = 1;
	pthread_cond_broadcast(&queue_ready);
	pthread_mutex_unlock(&queue_lock);
	for (index = 0; index < worker_count; index++)
		pthread_join(workers[index], NULL);
	pthread_mutex_lock(&queue_lock);
	worker_count = 0;
	busy = 0;
	queue_head = NULL;
	queue_tail = &queue_head;
	pthread_mutex_unlock(&queue_lock);
	__atomic_store_n(&completed, NULL, __ATOMIC_RELAXED);
}

void os_host_call_queue(struct os_host_call *call)
{
	call->next = NULL;
	pthread_mutex_lock(&queue_lock);
	*queue_tail = call;
	queue_tail = &call->next;
	busy++;
	pthread_cond_signal(&queue_ready);
	pthread_mutex_unlock(&queue_lock);
}

void os_host_calls_drain(void)
{
	pthread_mutex_lock(&queue_lock);
	while (busy != 0 && worker_count != 0 && !stopping)
		pthread_cond_wait(&queue_drained, &queue_lock);
	pthread_mutex_unlock(&queue_lock);
}

struct os_host_call *os_host_calls_completed(void)
{
	return __atomic_exchange_n(&completed, NULL, __ATOMIC_ACQUIRE);
}

long os_host_file_call_run(struct os_host_call *call)
{
	struct os_host_file_call *file = (struct os_host_file_call *)call;

	switch (file->op) {
	case OS_HOST_FILE_PREAD:
		return os_pread_file(file->fd, file->buffer, (int)file->length,
				     file->offset);
	case OS_HOST_FILE_PWRITE:
		return os_pwrite_file(file->fd, file->buffer,
				      (int)file->length, file->offset);
	case OS_HOST_FILE_PREADV:
		return os_preadv_file(file->fd, file->buffer,
				      (int)file->length, file->offset);
	case OS_HOST_FILE_PWRITEV:
		return os_pwritev_file(file->fd, file->buffer,
				       (int)file->length, file->offset);
	case OS_HOST_FILE_FSYNC:
		return os_sync_file(file->fd);
	case OS_HOST_FILE_PUNCH:
		return os_falloc_punch(file->fd, file->offset,
				       (int)file->length);
	case OS_HOST_FILE_ZEROES:
		return os_falloc_zeroes(file->fd, file->offset,
					(int)file->length);
	}
	return -EINVAL;
}
