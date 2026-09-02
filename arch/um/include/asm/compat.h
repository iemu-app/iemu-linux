/* SPDX-License-Identifier: GPL-2.0 */
#ifndef __UM_COMPAT_H
#define __UM_COMPAT_H

#ifndef CONFIG_COMPAT
#include <asm-generic/compat.h>

struct thread_info;

static inline int is_compat_thread(struct thread_info *thread)
{
	return 0;
}
#else
/*
 * The port's 32-bit ABI types.  The header includes asm-generic/compat.h
 * itself, after the overrides its ABI needs, and defines COMPAT_UTS_MACHINE.
 */
#include <asm/compat-abi.h>

#include <linux/sched.h>
#include <linux/sched/task_stack.h>
#include <asm/processor.h>

#define compat_user_stack_pointer() \
	(user_stack_pointer(task_pt_regs(current)))
#define COMPAT_MINSIGSTKSZ 2048

static inline int is_compat_task(void)
{
	return test_thread_flag(TIF_32BIT);
}

static inline int is_compat_thread(struct thread_info *thread)
{
	return test_ti_thread_flag(thread, TIF_32BIT);
}

#ifdef CONFIG_UML_X86_64_USERSPACE_ONLY
bool uml_x86_in_compat_syscall(void);

static inline bool in_compat_syscall(void)
{
	return is_compat_task() || uml_x86_in_compat_syscall();
}
#define in_compat_syscall in_compat_syscall
#define compat_need_64bit_alignment_fixup in_compat_syscall
#endif
#endif

#endif
