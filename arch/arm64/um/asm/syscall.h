/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_UM_ARM64_SYSCALL_H
#define _ASM_UM_ARM64_SYSCALL_H

#include <asm/syscall-generic.h>
#include <uapi/linux/audit.h>

typedef asmlinkage long (*sys_call_ptr_t)(unsigned long, unsigned long,
		unsigned long, unsigned long, unsigned long, unsigned long);

extern const sys_call_ptr_t sys_call_table[];

/*
 * The x86-64 slice has two ABIs: the x86-64 table and, for long-mode INT 0x80
 * and compat tasks, the i386 table. handle_syscall() picks them with these.
 */
#define UML_SYSCALL_TABLE(r) \
	(UPT_X86_64_COMPAT_SYSCALL(r) ? uml_x86_32_sys_call_table : \
	 uml_x86_64_sys_call_table)
#define UML_SYSCALL_COUNT(r) \
	(UPT_X86_64_COMPAT_SYSCALL(r) ? UML_X86_32_NR_SYSCALLS : \
	 UML_X86_64_NR_SYSCALLS)
#define UML_SYSCALL_SCHED_YIELD(r) \
	(UPT_X86_64_COMPAT_SYSCALL(r) ? 158 : 24)
#define UML_SYSCALL_OUT_OF_TABLE(r, nr) (-ENOSYS)

static inline int syscall_get_arch(struct task_struct *task)
{
	struct uml_pt_regs *regs = &task->thread.regs.regs;

	if (test_tsk_thread_flag(task, TIF_32BIT) ||
	    UPT_X86_64_COMPAT_SYSCALL(regs))
		return AUDIT_ARCH_I386;
	return AUDIT_ARCH_X86_64;
}

static inline bool arch_syscall_is_vdso_sigreturn(struct pt_regs *regs)
{
	return false;
}

extern const sys_call_ptr_t uml_x86_32_sys_call_table[];
extern const sys_call_ptr_t uml_x86_64_sys_call_table[];
int uml_x86_64_special_syscall(struct uml_pt_regs *regs, long *result);
long uml_x86_64_arch_prctl(struct uml_pt_regs *regs);
long uml_x86_64_fixup_uname(struct uml_pt_regs *regs, long result);

#endif
