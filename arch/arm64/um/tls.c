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
#ifdef CONFIG_UML_ARM64_AARCH32
	/* CLONE_SETTLS of an AArch32 task sets TPIDRURO, like arch/arm's. */
	if (test_tsk_thread_flag(task, TIF_32BIT)) {
		task->thread.regs.regs.tpidrro = (u32)tls;
		return 0;
	}
#endif
	task->thread.arch.tpidr_el0 = tls;
	return 0;
}

void arch_switch_to(struct task_struct *task)
{
}
