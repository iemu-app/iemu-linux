/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_UM_ARM64_PTRACE_H
#define _ASM_UM_ARM64_PTRACE_H

enum {
	REGSET_GENERAL,
	REGSET_FP,
};

#include <linux/errno.h>
#include <linux/types.h>
#include <asm/aarch32.h>

/*
 * An AArch32 task's stack pointer is x13 and its restart_syscall number is 0,
 * not the A64 sp and 128; PT_REGS_SP() stays the register image's sp.
 */
#define PT_REGS_USER_SP(state) \
	(*(UPT_AARCH32(&(state)->regs) ? &PT_REGS_X(state, 13) : \
	   &PT_REGS_SP(state)))
#define PT_REGS_SET_USER_SP(state, val) (PT_REGS_USER_SP(state) = (val))
#define PT_REGS_RESTART_SYSCALL_NR(state) \
	(UPT_AARCH32(&(state)->regs) ? 0 : __NR_restart_syscall)

#include <asm/ptrace-generic.h>

#define user_mode(state) UPT_IS_USER(&(state)->regs)

#define PT_REGS_X(state, n) UPT_X(&(state)->regs, n)
#define PT_REGS_FP(state) UPT_FP(&(state)->regs)
/* UML's shared stack walker names the frame pointer BP, as on x86. */
#define PT_REGS_BP(state) PT_REGS_FP(state)
#define PT_REGS_LR(state) UPT_LR(&(state)->regs)
#define PT_REGS_PSTATE(state) UPT_PSTATE(&(state)->regs)
#define PT_REGS_ORIG_SYSCALL(state) \
	PT_REGS_X(state, UPT_AARCH32(&(state)->regs) ? 7 : 8)
/*
 * A restarted call runs again as the register says, as on native arm64, so
 * a tracer that changed the number with NT_ARM_SYSTEM_CALL sees the original
 * call at the next entry stop.
 */
#define PT_REGS_RESTORE_SYSCALL_NR(state) ((void)0)
#define PT_REGS_SYSCALL_RET(state) PT_REGS_X(state, 0)

#define PT_REGS_SET_SYSCALL_RETURN(state, result) \
	(PT_REGS_SYSCALL_RET(state) = (result))

#define profile_pc(state) PT_REGS_IP(state)
#define user_stack_pointer(state) PT_REGS_USER_SP(state)

static inline long regs_return_value(struct pt_regs *regs)
{
	return PT_REGS_SYSCALL_RET(regs);
}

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

extern void arch_switch_to(struct task_struct *to);

extern bool uml_arm64_valid_user_pstate(struct task_struct *task,
					unsigned long *pstate);

struct user_regset;
struct membuf;
/* NT_ARM_SYSTEM_CALL of the AArch64 and AArch32 views (ptrace.c). */
extern int uml_arm64_system_call_get(struct task_struct *target,
				     const struct user_regset *regset,
				     struct membuf to);
extern int uml_arm64_system_call_set(struct task_struct *target,
				     const struct user_regset *regset,
				     unsigned int pos, unsigned int count,
				     const void *kbuf,
				     const void __user *ubuf);

#endif
