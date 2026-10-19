// SPDX-License-Identifier: GPL-2.0
/*
 * Copyright (C) 2020 Intel Corporation
 * Author: Johannes Berg <johannes@sipsolutions.net>
 */
#include <stdbool.h>
#include <os.h>
#include <errno.h>
#include <sched.h>
#include <unistd.h>
#include <kern_util.h>
#include <sys/select.h>
#include <stdio.h>
#ifdef UML_HOST_DARWIN
#include <limits.h>
#include <pthread.h>
#include <signal.h>
#include <time.h>
#else
#include <sys/timerfd.h>
#endif
#include "rtc.h"

static int uml_rtc_irq_fds[2] = { -1, -1 };

#ifdef UML_HOST_DARWIN
static pthread_mutex_t uml_rtc_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t uml_rtc_condition = PTHREAD_COND_INITIALIZER;
static pthread_t uml_rtc_thread;
static struct timespec uml_rtc_deadline;
static bool uml_rtc_thread_running;
static bool uml_rtc_alarm_armed;

static void *uml_rtc_alarm_thread(void *unused)
{
	sigset_t blocked;

	(void)unused;
	os_set_thread_name("uml-rtc-alarm");
	/* The process-wide UML tick must never be delivered to this helper. */
	sigemptyset(&blocked);
	sigaddset(&blocked, SIGALRM);
	(void)pthread_sigmask(SIG_BLOCK, &blocked, NULL);

	pthread_mutex_lock(&uml_rtc_lock);
	while (uml_rtc_thread_running) {
		int error;

		while (uml_rtc_thread_running && !uml_rtc_alarm_armed)
			pthread_cond_wait(&uml_rtc_condition, &uml_rtc_lock);
		if (!uml_rtc_thread_running)
			break;
		error = pthread_cond_timedwait(&uml_rtc_condition,
			&uml_rtc_lock, &uml_rtc_deadline);
		if (error != ETIMEDOUT || !uml_rtc_alarm_armed)
			continue;
		uml_rtc_alarm_armed = false;
		pthread_mutex_unlock(&uml_rtc_lock);
		uml_rtc_send_timetravel_alarm();
		pthread_mutex_lock(&uml_rtc_lock);
	}
	pthread_mutex_unlock(&uml_rtc_lock);
	return NULL;
}
#endif

void uml_rtc_send_timetravel_alarm(void)
{
	unsigned long long c = 1;

	CATCH_EINTR(write(uml_rtc_irq_fds[1], &c, sizeof(c)));
}

int uml_rtc_start(bool timetravel)
{
	int err;

#ifdef UML_HOST_DARWIN
	err = os_pipe(uml_rtc_irq_fds, 1, 1);
	if (err)
		goto fail;
	if (!timetravel) {
		pthread_mutex_lock(&uml_rtc_lock);
		uml_rtc_alarm_armed = false;
		uml_rtc_thread_running = true;
		pthread_mutex_unlock(&uml_rtc_lock);
		err = pthread_create(&uml_rtc_thread, NULL,
				     uml_rtc_alarm_thread, NULL);
		if (err) {
			err = -err;
			pthread_mutex_lock(&uml_rtc_lock);
			uml_rtc_thread_running = false;
			pthread_mutex_unlock(&uml_rtc_lock);
			goto fail;
		}
	}
#else
	if (timetravel) {
		err = os_pipe(uml_rtc_irq_fds, 1, 1);
		if (err)
			goto fail;
	} else {
		uml_rtc_irq_fds[0] = timerfd_create(CLOCK_REALTIME, TFD_CLOEXEC);
		if (uml_rtc_irq_fds[0] < 0) {
			err = -errno;
			goto fail;
		}

		/* apparently timerfd won't send SIGIO, use workaround */
		sigio_broken();
		err = add_sigio_fd(uml_rtc_irq_fds[0]);
		if (err < 0) {
			close(uml_rtc_irq_fds[0]);
			goto fail;
		}
	}
#endif

	return uml_rtc_irq_fds[0];
fail:
	uml_rtc_stop(timetravel);
	return err;
}

int uml_rtc_enable_alarm(unsigned long long delta_seconds)
{
#ifdef UML_HOST_DARWIN
	struct timespec now;

	if (clock_gettime(CLOCK_REALTIME, &now) < 0)
		return -errno;
	if (delta_seconds > (unsigned long long)LLONG_MAX -
			    (unsigned long long)now.tv_sec)
		return -EINVAL;
	pthread_mutex_lock(&uml_rtc_lock);
	uml_rtc_alarm_armed = delta_seconds != 0;
	uml_rtc_deadline = now;
	uml_rtc_deadline.tv_sec += (time_t)delta_seconds;
	pthread_cond_signal(&uml_rtc_condition);
	pthread_mutex_unlock(&uml_rtc_lock);
	return 0;
#else
	struct itimerspec it = {
		.it_value = {
			.tv_sec = delta_seconds,
		},
	};

	if (timerfd_settime(uml_rtc_irq_fds[0], 0, &it, NULL))
		return -errno;
	return 0;
#endif
}

void uml_rtc_disable_alarm(void)
{
	uml_rtc_enable_alarm(0);
}

#ifdef UML_HOST_DARWIN
/*
 * Stops the alarm helper and waits until it has left this image.  The RTC
 * exitcall reaches this through uml_rtc_stop(); a run end the host stops
 * skips exitcalls and calls it directly, so a later call finds nothing to do.
 */
void uml_rtc_stop_alarm_thread(void)
{
	bool running;

	pthread_mutex_lock(&uml_rtc_lock);
	running = uml_rtc_thread_running;
	uml_rtc_alarm_armed = false;
	uml_rtc_thread_running = false;
	pthread_cond_signal(&uml_rtc_condition);
	pthread_mutex_unlock(&uml_rtc_lock);
	if (running)
		(void)pthread_join(uml_rtc_thread, NULL);
}
#endif

void uml_rtc_stop(bool timetravel)
{
#ifdef UML_HOST_DARWIN
	(void)timetravel;
	uml_rtc_stop_alarm_thread();
	if (uml_rtc_irq_fds[1] >= 0)
		os_close_file(uml_rtc_irq_fds[1]);
	if (uml_rtc_irq_fds[0] >= 0)
		os_close_file(uml_rtc_irq_fds[0]);
	uml_rtc_irq_fds[0] = -1;
	uml_rtc_irq_fds[1] = -1;
#else
	if (timetravel)
		os_close_file(uml_rtc_irq_fds[1]);
	else
		ignore_sigio_fd(uml_rtc_irq_fds[0]);
	os_close_file(uml_rtc_irq_fds[0]);
#endif
}
