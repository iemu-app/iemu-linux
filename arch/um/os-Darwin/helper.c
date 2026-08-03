// SPDX-License-Identifier: GPL-2.0

#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <stdlib.h>
#include <os.h>

struct os_helper_thread {
	pthread_t handle;
};

int os_run_helper_thread(struct os_helper_thread **thread_out,
			 void *(*routine)(void *), void *argument)
{
	struct os_helper_thread *thread = malloc(sizeof(*thread));
	int error;

	if (thread == NULL)
		return -ENOMEM;
	error = pthread_create(&thread->handle, NULL, routine, argument);
	if (error != 0) {
		free(thread);
		return -error;
	}
	*thread_out = thread;
	return 0;
}

void os_kill_helper_thread(struct os_helper_thread *thread)
{
	pthread_cancel(thread->handle);
	pthread_join(thread->handle, NULL);
	free(thread);
}

void os_fix_helper_thread_signals(void)
{
	sigset_t signals;

	sigfillset(&signals);
	pthread_sigmask(SIG_SETMASK, &signals, NULL);
}
