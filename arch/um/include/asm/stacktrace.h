/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_UML_STACKTRACE_H
#define _ASM_UML_STACKTRACE_H

#include <linux/uaccess.h>
#include <linux/ptrace.h>

struct stack_frame {
	struct stack_frame *next_frame;
	unsigned long return_address;
};

struct stacktrace_ops {
	void (*address)(void *data, unsigned long address, int reliable);
};

#ifdef CONFIG_FRAME_POINTER
static inline unsigned long
get_frame_pointer(struct task_struct *task, struct pt_regs *segv_regs)
{
	if (!task || task == current)
		return segv_regs ? PT_REGS_BP(segv_regs) : current_bp();
	/*
	 * KSTK_EBP() reports the task's userspace frame pointer.  Following it
	 * would walk guest memory as if it held kernel frames, and on hosts
	 * that do not keep an idle task's userspace mapped it faults the
	 * kernel outright.  Those saved registers hold no kernel frame; the
	 * Darwin dump_trace() starts another task's trace from the context it
	 * saved when it switched away instead.
	 */
	return 0;
}
#else
static inline unsigned long
get_frame_pointer(struct task_struct *task, struct pt_regs *segv_regs)
{
	return 0;
}
#endif

static inline unsigned long
*get_stack_pointer(struct task_struct *task, struct pt_regs *segv_regs)
{
	if (!task || task == current)
		return segv_regs ? (unsigned long *)PT_REGS_SP(segv_regs) : current_sp();
	/*
	 * KSTK_ESP() likewise reports the task's userspace stack pointer, which
	 * never addresses kernel memory.  Report no stack rather than a guest
	 * one, so show_stack() prints no raw stack words for another task; its
	 * call trace still comes from dump_trace().
	 */
	return NULL;
}

void dump_trace(struct task_struct *tsk, const struct stacktrace_ops *ops, void *data);

#endif /* _ASM_UML_STACKTRACE_H */
