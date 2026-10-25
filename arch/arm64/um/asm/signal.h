/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_UM_ARM64_SIGNAL_H
#define _ASM_UM_ARM64_SIGNAL_H

#ifdef CONFIG_UML_ARM64_TAGGED_ADDR_ABI
#include <linux/bitops.h>
#include <asm/memory.h>
#endif
#include <uapi/asm/signal.h>
#include <uapi/asm/siginfo.h>

static inline void __user *arch_untagged_si_addr(void __user *address,
		unsigned long signal, unsigned long code)
{
#ifdef CONFIG_UML_ARM64_TAGGED_ADDR_ABI
	/* As arm64 Linux: a watchpoint keeps every address bit. */
	if (signal == SIGTRAP && code == TRAP_BRKPT)
		return address;
	return untagged_addr(address);
#else
	return address;
#endif
}
#define arch_untagged_si_addr arch_untagged_si_addr

#endif
