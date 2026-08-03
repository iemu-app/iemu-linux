/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_UM_ARM64_SIGNAL_H
#define _ASM_UM_ARM64_SIGNAL_H

#include <uapi/asm/signal.h>
#include <uapi/asm/siginfo.h>

static inline void __user *arch_untagged_si_addr(void __user *address,
		unsigned long signal, unsigned long code)
{
	return address;
}
#define arch_untagged_si_addr arch_untagged_si_addr

#endif
