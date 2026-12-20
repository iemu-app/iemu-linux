/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef UML_DARWIN_CPU_ABI_H
#define UML_DARWIN_CPU_ABI_H

#include "uml_darwin_abi.h"

#ifdef __cplusplus
extern "C" {
#endif

int darwin_uml_enter_guest(void *registers, void *fp_registers,
			   unsigned long fp_size, unsigned long generation,
			   unsigned long *tls);
unsigned long darwin_uml_guest_hwcap(void);
unsigned long darwin_uml_guest_hwcap2(void);
/* The AT_HWCAP and AT_HWCAP2 words of an AArch32 task (arm64 Linux's
 * COMPAT_HWCAP_* and COMPAT_HWCAP2_* bits) of the run's engine, from bridge
 * ABI 22. Both are zero exactly when the engine does not execute AArch32 EL0
 * for this run: the kernel then refuses 32-bit ELF images and
 * personality(PER_LINUX32), and an AArch32 entry is
 * DARWIN_UML_EVENT_FATAL. The first word always names the architecture's
 * baseline, so it is non-zero exactly when AArch32 runs; no separate query
 * exists. Fixed for the life of the process. */
unsigned long darwin_uml_guest_compat_hwcap(void);
unsigned long darwin_uml_guest_compat_hwcap2(void);
/* Whether the run's engines ignore the top byte of a data address, as EL0
 * does with TCR_EL1.TBI0, from bridge ABI 25: 1 when they do, 0 when they
 * do not. Fixed for the life of the process. An arm64 kernel offers the
 * tagged-address ABI (PR_SET_TAGGED_ADDR_CTRL) only while it is 1, because a
 * tagged pointer faults on a host that keeps the tag. */
unsigned long darwin_uml_guest_top_byte_ignore(void);
/* The streaming vector length in bytes when the virtual CPU implements SME
 * for this run, else 0. Fixed for the life of the process. */
unsigned long darwin_uml_guest_sme_vector_length(void);
/* The virtual CPU's model name, for /proc/cpuinfo. Static storage owned by
 * the emulator, valid for the lifetime of the process, and identical for
 * every guest architecture the host presents. */
const char *darwin_uml_guest_cpu_model_name(void);
int darwin_uml_static_guest_interrupt_sequence(
	const unsigned int *sequence, unsigned int snapshot);
/* Names the kernel's answerer of quick system calls (struct
 * darwin_uml_quick_system_call), from bridge ABI 37; null stops the asking.
 * Returns 0.
 *
 * At an SVC of an AArch64 or AArch32 task the host calls the handler before
 * it ends the run, unless the run retires one instruction at a time or the
 * task is in streaming mode. The handler runs on the calling vCPU's thread,
 * inside the darwin_uml_enter_guest() of the task that made the call, between
 * that call and the next instruction: it must not block, enter the guest or
 * call darwin_uml_static_guest_interrupt_sequence(). When it returns 1 the
 * host makes the stores, all or none: if the task cannot write every byte of
 * them without a fault, it makes none and the call takes the ordinary path,
 * so an answer is only a proposal and the kernel's state must not change for
 * it. Otherwise it sets the return register (R0 to the low 32 bits of an
 * AArch32 task's result, zero above) and continues at the next instruction.
 * When it returns 0 the run ends with DARWIN_UML_EVENT_SYSCALL. */
int darwin_uml_static_guest_quick_system_calls(
	darwin_uml_quick_system_call_handler handler);

#ifdef __cplusplus
}
#endif

#endif
