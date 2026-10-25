/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Stack protector support, with the global canary arm64 Linux used before it
 * had a per-task one.  The compiler reads the canary from __stack_chk_guard,
 * so every task and CPU shares one value.  `current` here is a table lookup
 * by the carrier's CPU number, not a register the compiler could address a
 * per-task canary through.
 */

#ifndef __UM_ARM64_STACKPROTECTOR_H
#define __UM_ARM64_STACKPROTECTOR_H

#include <linux/random.h>
#include <asm/current.h>

extern unsigned long __stack_chk_guard;

/*
 * Initialize the stack protector canary.
 * NOTE: this must only be called from functions that never return, and it
 * must always be inlined.
 */
static __always_inline void boot_init_stack_canary(void)
{
	unsigned long canary = get_random_canary();

	current->stack_canary = canary;
	__stack_chk_guard = canary;
}

#endif /* __UM_ARM64_STACKPROTECTOR_H */
