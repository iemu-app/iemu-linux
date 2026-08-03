// SPDX-License-Identifier: GPL-2.0

#include <linux/sched.h>

void clear_flushed_tls(struct task_struct *task)
{
	/* arm64 has no lazily flushed TLS descriptor table.  The value copied
	 * by arch_copy_thread() is the child's inherited TPIDR_EL0 and must
	 * survive clone/vfork when CLONE_SETTLS is not requested.
	 */
	(void)task;
}

int arch_set_tls(struct task_struct *task, unsigned long tls)
{
	task->thread.arch.tpidr_el0 = tls;
	return 0;
}

void arch_switch_to(struct task_struct *task)
{
}
