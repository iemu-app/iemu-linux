/* SPDX-License-Identifier: GPL-2.0 */
#ifndef __ASM_UM_ARM64_LSE_H
#define __ASM_UM_ARM64_LSE_H

#include <asm/atomic_ll_sc.h>

/*
 * Darwin arm64 UML runs kernel code directly on the host CPU.  All supported
 * Apple-silicon hosts provide the Armv8.1 large-system atomic instructions,
 * and the frontend verifies that capability before launching the kernel.
 *
 * Prefer those single-instruction operations here.  LL/SC loops can lose
 * their reservation whenever a Darwin signal frame runs and can consequently
 * make no forward progress under highly contended SMP kernel workloads.  The
 * normal arm64 alternative patching machinery is not initialized by UML, so
 * select the already-provided LSE implementations at compile time instead.
 */
#ifdef UML_HOST_DARWIN

#define __LSE_PREAMBLE	".arch_extension lse\n"

#include <linux/compiler_types.h>
#include <asm/atomic_lse.h>

#ifndef __nops
#define __nops(n) ".rept " #n "\nnop\n.endr\n"
#endif

#define __lse_ll_sc_body(op, ...) __lse_##op(__VA_ARGS__)
#define ARM64_LSE_ATOMIC_INSN(llsc, lse) __LSE_PREAMBLE lse

#elif defined(CONFIG_ARM64_LSE_ATOMICS)

#define __LSE_PREAMBLE	".arch_extension lse\n"

#include <linux/compiler_types.h>
#include <linux/export.h>
#include <linux/stringify.h>
#include <asm/alternative.h>
#include <asm/alternative-macros.h>
#include <asm/atomic_lse.h>
#include <asm/cpucaps.h>

#define __lse_ll_sc_body(op, ...)					\
({									\
	alternative_has_cap_likely(ARM64_HAS_LSE_ATOMICS) ?		\
		__lse_##op(__VA_ARGS__) :				\
		__ll_sc_##op(__VA_ARGS__);				\
})

#define ARM64_LSE_ATOMIC_INSN(llsc, lse)				\
	ALTERNATIVE(llsc, __LSE_PREAMBLE lse, ARM64_HAS_LSE_ATOMICS)

#else

#define __lse_ll_sc_body(op, ...) __ll_sc_##op(__VA_ARGS__)
#define ARM64_LSE_ATOMIC_INSN(llsc, lse) llsc

#endif

#endif /* __ASM_UM_ARM64_LSE_H */
