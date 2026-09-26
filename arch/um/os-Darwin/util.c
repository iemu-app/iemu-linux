// SPDX-License-Identifier: GPL-2.0

#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/random.h>
#include <sys/utsname.h>
#include <termios.h>
#include <unistd.h>
#include <init.h>
#include <os.h>
#include "bridge.h"

int vscnprintf(char *buffer, size_t size, const char *format, va_list args);

void stack_protections(unsigned long address)
{
	if (mprotect((void *)address, UM_THREAD_SIZE,
		     PROT_READ | PROT_WRITE) < 0)
		panic("protecting stack failed, errno = %d", errno);
}

/* Find the host stack holding sp on this thread: its native pthread stack or
 * its signal stack.  A Linux task stack is guest memory, never a host stack.
 */
int os_host_stack_bounds(unsigned long sp, unsigned long *low,
			 unsigned long *high)
{
	pthread_t self = pthread_self();
	unsigned long top = (unsigned long)pthread_get_stackaddr_np(self);
	unsigned long bottom = top - pthread_get_stacksize_np(self);
	stack_t signal_stack;

	if (sp < bottom || sp >= top) {
		if (sigaltstack(NULL, &signal_stack) < 0 ||
		    (signal_stack.ss_flags & SS_DISABLE))
			return -1;
		bottom = (unsigned long)signal_stack.ss_sp;
		top = bottom + signal_stack.ss_size;
		if (sp < bottom || sp >= top)
			return -1;
	}
	*low = bottom;
	*high = top;
	return 0;
}

/*
 * A terminal applies output processing as each byte is written, so the mode
 * changes at once.  Draining first would hold the open of a line until its
 * host reader had read everything queued, and a signal without SA_RESTART,
 * such as an IPI, would end that wait with EINTR and fail the open.
 */
int raw(int fd)
{
	struct termios terminal;
	int err;

	CATCH_EINTR(err = tcgetattr(fd, &terminal));
	if (err < 0)
		return -errno;
	cfmakeraw(&terminal);
	CATCH_EINTR(err = tcsetattr(fd, TCSANOW, &terminal));
	if (err < 0)
		return -errno;
	return 0;
}

void setup_machinename(char *machine_out)
{
	memcpy(machine_out, "aarch64", sizeof("aarch64"));
}

void setup_hostinfo(char *buffer, int length)
{
	struct utsname host;
	int used;

	if (length <= 0)
		return;
	if (uname(&host) < 0) {
		buffer[0] = '\0';
		return;
	}
	used = strlcpy(buffer, host.sysname, (size_t)length);
	if (used < length - 1)
		used += strlcpy(buffer + used, " ", (size_t)(length - used));
	if (used < length - 1)
		strlcpy(buffer + used, host.release, (size_t)(length - used));
}

ssize_t os_getrandom(void *buffer, size_t length, unsigned int flags)
{
	(void)flags;
	if (getentropy(buffer, length) == 0)
		return (ssize_t)length;
	return -1;
}

void os_dump_core(void)
{
	darwin_uml_abort();
}

void um_early_printk(const char *string, unsigned int length)
{
	(void)write(STDERR_FILENO, string, length);
}

static int quiet_info;

static int quiet_cmd_param(char *string, int *add)
{
	(void)string;
	(void)add;
	quiet_info = 1;
	return 0;
}

__uml_setup("quiet", quiet_cmd_param,
"quiet\n"
"    Turns off host information messages during boot.\n\n");

static void host_message(int fd, const char *format, va_list args)
{
	char buffer[512];
	int length = vscnprintf(buffer, sizeof(buffer), format, args);

	if (length > 0)
		(void)write(fd, buffer, (size_t)length);
}

void os_info(const char *format, ...)
{
	va_list args;

	if (quiet_info)
		return;
	va_start(args, format);
	host_message(STDERR_FILENO, format, args);
	va_end(args);
}

void os_warn(const char *format, ...)
{
	va_list args;

	va_start(args, format);
	host_message(STDERR_FILENO, format, args);
	va_end(args);
}
