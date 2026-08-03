/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_UM_ARM64_USER_H
#define _ASM_UM_ARM64_USER_H

struct user_regs_struct {
	unsigned long regs[31];
	unsigned long sp;
	unsigned long pc;
	unsigned long pstate;
};

#endif
