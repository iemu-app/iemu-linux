/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_UM_ARM64_PERF_EVENT_H
#define _ASM_UM_ARM64_PERF_EVENT_H

#include <asm/ptrace.h>

/*
 * UML has no host PMU interrupt frame.  Software perf events still need a
 * minimal kernel frame for IP attribution and call-chain collection.  Keep
 * this in UML's pt_regs representation instead of including arm64's native
 * perf_event.h, whose pt_regs layout describes an EL1 exception frame.
 */
#define perf_arch_fetch_caller_regs(regs, __ip) do {                 \
	PT_REGS_IP(regs) = (__ip);                                    \
	PT_REGS_FP(regs) = (unsigned long)__builtin_frame_address(0);  \
	PT_REGS_SP(regs) = (unsigned long)__builtin_frame_address(0);  \
} while (0)

#endif /* _ASM_UM_ARM64_PERF_EVENT_H */
