// SPDX-License-Identifier: GPL-2.0

#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <sys/mman.h>
#include <unistd.h>
#include <init.h>
#include <kern_util.h>
#include <os.h>
#include "bridge.h"
#include "internal.h"

int os_getpid(void)
{
	return getpid();
}

pid_t os_reap_child(void)
{
	return 0;
}

void os_alarm_process(int pid)
{
	(void)pid;
	/*
	 * Linux UML uses SIGALRM here to interrupt the separate ptraced
	 * userspace process.  Darwin UML enters guest code on the current
	 * kernel pthread, so timer_handler() is already running in the thread
	 * that must be interrupted.  Calling deliver_alarm() again would
	 * recurse through the clock IRQ and account every host deadline twice.
	 */
}

void os_kill_process(int pid, int reap_child)
{
	/* No helper process exists on Darwin. */
	(void)pid;
	(void)reap_child;
}

void os_kill_ptraced_process(int pid, int reap_child)
{
	(void)pid;
	(void)reap_child;
}

int os_map_memory(void *address, int fd, unsigned long long offset,
		  unsigned long length, int read, int write, int execute)
{
	int protection = (read ? PROT_READ : 0) |
		(write ? PROT_WRITE : 0) | ((execute & 1) ? PROT_EXEC : 0);
	int result = darwin_uml_vm_map(address, fd, offset, length, protection,
				       !!(execute & 2), !!(execute & 4));

	return result < 0 ? -errno : result;
}

int os_protect_memory(void *address, unsigned long length,
		      int read, int write, int execute)
{
	int protection = (read ? PROT_READ : 0) |
		(write ? PROT_WRITE : 0) | (execute ? PROT_EXEC : 0);
	int result = darwin_uml_vm_protect(address, length, protection);

	return result < 0 ? -errno : result;
}

int os_unmap_memory(void *address, int length)
{
	int result = darwin_uml_vm_unmap(address, (unsigned long)length);

	return result < 0 ? -errno : result;
}

int os_drop_memory(void *address, int length)
{
	int result = darwin_uml_vm_drop(address, (unsigned long)length);

	return result < 0 ? -errno : result;
}

int can_drop_memory(void)
{
	return 1;
}

void init_new_thread_signals(void)
{
	/* Signal dispositions are process-wide, so they also cover the
	 * emulator's own host threads.  Claim the boot thread before installing
	 * them so a synchronous fault can be attributed to its real owner.
	 */
	darwin_adopt_boot_thread();
	set_handler(SIGSEGV);
	set_handler(SIGTRAP);
	set_handler(SIGFPE);
	set_handler(SIGILL);
	set_handler(SIGBUS);
	set_handler(SIGALRM);
	signal(SIGPIPE, SIG_IGN);
	signal(SIGWINCH, SIG_IGN);
}

void os_set_pdeathsig(void)
{
}

void os_set_thread_name(const char *name)
{
	(void)pthread_setname_np(name);
}
