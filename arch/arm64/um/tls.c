// SPDX-License-Identifier: GPL-2.0

#include <linux/sched.h>
#include <asm/ptrace.h>
#include "x86_32.h"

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
	if (upt_x86_32_task_mode(&task->thread.regs.regs))
		return uml_x86_32_set_task_tls(task, tls);
	UPT_X86_64_FS_BASE(&task->thread.regs.regs) = tls;
	return 0;
}

void arch_switch_to(struct task_struct *task)
{
}
