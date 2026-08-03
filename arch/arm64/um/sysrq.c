// SPDX-License-Identifier: GPL-2.0

#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/sched.h>
#include <asm/ptrace.h>

void show_regs(struct pt_regs *regs)
{
	int index;

	printk(KERN_INFO "PC: %016lx SP: %016lx PSTATE: %08lx\n",
	       PT_REGS_IP(regs), PT_REGS_SP(regs), PT_REGS_PSTATE(regs));
	for (index = 0; index < 31; index += 2)
		printk(KERN_INFO "X%-2d: %016lx X%-2d: %016lx\n",
		       index, PT_REGS_X(regs, index), index + 1,
		       index + 1 < 31 ? PT_REGS_X(regs, index + 1) : 0UL);
}
