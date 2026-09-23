/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_UM_ARM64_PTRACE_H
#define _ASM_UM_ARM64_PTRACE_H

enum {
	REGSET_GENERAL,
	REGSET_FP,
};

#include <linux/errno.h>
#include <linux/types.h>
#include <asm/ptrace-generic.h>

#define user_mode(state) UPT_IS_USER(&(state)->regs)

#define PT_REGS_X(state, n) UPT_X(&(state)->regs, n)
#define PT_REGS_FP(state) UPT_FP(&(state)->regs)
/* UML's shared stack walker names the frame pointer BP, as on x86. */
#define PT_REGS_BP(state) PT_REGS_FP(state)
#define PT_REGS_LR(state) UPT_LR(&(state)->regs)
#define PT_REGS_PSTATE(state) UPT_PSTATE(&(state)->regs)
#define PT_REGS_ORIG_SYSCALL(state) ((state)->regs.orig_x0)
#define PT_REGS_SYSCALL_RET(state) UPT_SYSCALL_RETURN(&(state)->regs)

#ifdef CONFIG_UML_X86_64_USERSPACE_ONLY
/* restart_syscall is syscall 0 for i386 and 219 for x86-64. */
#define PT_REGS_RESTART_SYSCALL_NR(state) \
	(UPT_X86_64_COMPAT_SYSCALL(&(state)->regs) ? 0 : 219)
#endif

#define PT_REGS_SET_SYSCALL_RETURN(state, result) \
	(PT_REGS_SYSCALL_RET(state) = (result))

#define profile_pc(state) PT_REGS_IP(state)
#define user_stack_pointer(state) PT_REGS_SP(state)

static inline long regs_return_value(struct pt_regs *regs)
{
	return PT_REGS_SYSCALL_RET(regs);
}

#ifdef CONFIG_UML_X86_64_USERSPACE_ONLY
/* The task's i386 TLS descriptors, as on Linux x86. */
int ptrace_get_thread_area(struct task_struct *child, int index,
			   void __user *address);
int ptrace_set_thread_area(struct task_struct *child, int index,
			   void __user *address);
#else
static inline int ptrace_get_thread_area(struct task_struct *child, int index,
					 void __user *address)
{
	return -EIO;
}

static inline int ptrace_set_thread_area(struct task_struct *child, int index,
					 void __user *address)
{
	return -EIO;
}
#endif

extern void arch_switch_to(struct task_struct *to);

#endif
