// SPDX-License-Identifier: GPL-2.0
/*
 * Copyright (C) 2000 - 2007 Jeff Dike (jdike@{addtoit,linux.intel}.com)
 */

#include <linux/stddef.h>
#include <linux/module.h>
#include <linux/fs.h>
#include <linux/ptrace.h>
#include <linux/sched/mm.h>
#include <linux/sched/task.h>
#include <linux/sched/task_stack.h>
#include <linux/slab.h>
#include <asm/current.h>
#include <asm/processor.h>
#include <linux/uaccess.h>
#include <as-layout.h>
#include <mem_user.h>
#include <registers.h>
#include <skas.h>
#include <os.h>

void flush_thread(void)
{
#ifdef CONFIG_UML_ARM64_SME
	/* Before the registers below, which hold the storage pointer. */
	uml_arm64_sme_flush_thread();
#endif
	arch_flush_thread(&current->thread.arch);
#ifdef CONFIG_UML_ARM64_TAGGED_ADDR_ABI
	uml_arm64_tagged_addr_flush_thread();
#endif

	get_safe_registers(current_pt_regs()->regs.gp,
			   current_pt_regs()->regs.fp);
#ifdef UML_HOST_DARWIN
	/* These emulator-only architectural slots are outside both fixed
	 * user_pt_regs and the FPSIMD image zeroed by get_safe_registers().
	 */
	current_pt_regs()->regs.fpmr = 0;
#ifdef CONFIG_UML_X86_64_USERSPACE_ONLY
	/* x86 keeps a task's PR_SET_TSC mode across execve. */
	current_pt_regs()->regs.svcr &= UML_X86_64_TSC_SIGSEGV;
#else
	current_pt_regs()->regs.svcr = 0;
#endif
	memset(current_pt_regs()->regs.compat_tls, 0,
	       sizeof(current_pt_regs()->regs.compat_tls));
	current_pt_regs()->regs.tpidrro = 0;
#ifndef CONFIG_UML_X86_64_USERSPACE_ONLY
	uml_arm64_pacga_rekey(current);
#endif
#endif
}

void start_thread(struct pt_regs *regs, unsigned long eip, unsigned long esp)
{
	PT_REGS_IP(regs) = eip;
	PT_REGS_SP(regs) = esp;
	clear_thread_flag(TIF_SINGLESTEP);
}
EXPORT_SYMBOL(start_thread);
