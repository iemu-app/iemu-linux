/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_UM_ARM64_SYSCALL_H
#define _ASM_UM_ARM64_SYSCALL_H

#include <asm/syscall-generic.h>
#include <uapi/linux/audit.h>

typedef asmlinkage long (*sys_call_ptr_t)(unsigned long, unsigned long,
		unsigned long, unsigned long, unsigned long, unsigned long);

extern const sys_call_ptr_t sys_call_table[];

#ifdef CONFIG_UML_ARM64_AARCH32
#include <asm/unistd.h>
#include <asm/unistd_compat_32.h>

/* The AArch32 table, which asm/syscall_table_32.h generates, and ARM's
 * private calls just past it (cacheflush and set_tls). */
extern const sys_call_ptr_t compat_sys_call_table[];
extern long compat_arm_syscall(struct uml_pt_regs *regs, int scno);

#define UML_SYSCALL_TABLE(r) \
	(UPT_AARCH32(r) ? compat_sys_call_table : sys_call_table)
#define UML_SYSCALL_COUNT(r) \
	(UPT_AARCH32(r) ? __NR_compat32_syscalls : __NR_syscalls)
#define UML_SYSCALL_SCHED_YIELD(r) \
	(UPT_AARCH32(r) ? __NR_compat32_sched_yield : __NR_sched_yield)
#define UML_SYSCALL_OUT_OF_TABLE(r, nr) \
	(UPT_AARCH32(r) ? compat_arm_syscall((r), (nr)) : -ENOSYS)
#endif

static inline int syscall_get_arch(struct task_struct *task)
{
#ifdef CONFIG_UML_ARM64_AARCH32
	if (test_tsk_thread_flag(task, TIF_32BIT))
		return AUDIT_ARCH_ARM;
#endif
	return AUDIT_ARCH_AARCH64;
}

#endif
