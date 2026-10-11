/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_UM_ARM64_AARCH32_H
#define _ASM_UM_ARM64_AARCH32_H

/*
 * The state of an AArch32 task, as the Darwin bridge hands it to the kernel.
 *
 * pstate holds SPSR_EL1's layout for an exception taken from AArch32 state:
 * PSTATE.nRW (PSR_MODE32_BIT) set and M[3:0] zero for user mode, T in bit 5,
 * E in bit 9, GE in 19:16, DIT in 24, IT in 26:25 and 15:10, Q in 27 and
 * NZCV in 31:28.  R0-R14 are x0-x14 with the upper halves zero: the stack
 * pointer is x13 and the link register x14.  x15-x28, fp, lr and sp of the
 * frame are not part of the task.  D0-D31 are V0-V15, and FPSCR is the
 * fpsr/fpcr pair.  TPIDRURW travels as the guest's tls and TPIDRURO as
 * tpidrro.  The constants and helpers are arm64 Linux's
 * (arch/arm64/include/asm/ptrace.h).
 */
#include <linux/bits.h>
#include <linux/types.h>

/* From uapi/asm/ptrace.h, which this early header cannot include. */
#ifndef PSR_MODE32_BIT
#define PSR_MODE32_BIT		0x00000010
#endif
#ifndef PSR_f
#define PSR_f			0xff000000
#endif

#define PSR_AA32_MODE_MASK	0x0000001f
#define PSR_AA32_MODE_USR	0x00000010
#define PSR_AA32_T_BIT		0x00000020
#define PSR_AA32_F_BIT		0x00000040
#define PSR_AA32_I_BIT		0x00000080
#define PSR_AA32_A_BIT		0x00000100
#define PSR_AA32_E_BIT		0x00000200
#define PSR_AA32_SSBS_BIT	0x00800000
#define PSR_AA32_DIT_BIT	0x01000000
#define PSR_AA32_Q_BIT		0x08000000
#define PSR_AA32_V_BIT		0x10000000
#define PSR_AA32_C_BIT		0x20000000
#define PSR_AA32_Z_BIT		0x40000000
#define PSR_AA32_N_BIT		0x80000000
#define PSR_AA32_IT_MASK	0x0600fc00
#define PSR_AA32_GE_MASK	0x000f0000
/* Little-endian only: SETEND is UNDEFINED. */
#define PSR_AA32_ENDSTATE	0

/* CPSR keeps DIT where SPSR does not. */
#define COMPAT_PSR_DIT_BIT	0x00200000

/* The SPSR bits an AArch32 task may not set: 63:32, PAN and IL. */
#define UML_AARCH32_PSTATE_RES0 \
	(GENMASK_ULL(63, 32) | BIT_ULL(22) | BIT_ULL(20))
/* PSTATE.SS is the entry's, not the task's (begin_guest_step()). */
#define UML_AARCH32_PSTATE_SS	BIT_ULL(21)

/* AArch32 FPSCR is the fpsr bits that are status and the fpcr bits that
 * are control; Len and Stride read as zero and ignore writes. */
#define VFP_FPSCR_STAT_MASK	0xf800009f
#define VFP_FPSCR_CTRL_MASK	0x07f79f00

/* The ptrace requests of arch/arm. */
#define COMPAT_PTRACE_GETREGS		12
#define COMPAT_PTRACE_SETREGS		13
#define COMPAT_PTRACE_GET_THREAD_AREA	22
#define COMPAT_PTRACE_SET_SYSCALL	23
#define COMPAT_PTRACE_GETVFPREGS	27
#define COMPAT_PTRACE_SETVFPREGS	28
#define COMPAT_PTRACE_GETHBPREGS	29
#define COMPAT_PTRACE_SETHBPREGS	30

/* Offsets of PTRACE_PEEKUSR and PTRACE_POKEUSR, in bytes. */
#define COMPAT_PT_TEXT_ADDR		0x10000
#define COMPAT_PT_DATA_ADDR		0x10004
#define COMPAT_PT_TEXT_END_ADDR		0x10008

/* r0-r15, CPSR and ORIG_r0, as arch/arm's struct pt_regs. */
#define COMPAT_ELF_NGREG		18

static inline unsigned long compat_psr_to_pstate(const unsigned long psr)
{
	unsigned long pstate = psr & ~COMPAT_PSR_DIT_BIT;

	if (psr & COMPAT_PSR_DIT_BIT)
		pstate |= PSR_AA32_DIT_BIT;
	return pstate;
}

static inline unsigned long pstate_to_compat_psr(const unsigned long pstate)
{
	unsigned long psr = pstate & ~PSR_AA32_DIT_BIT;

	if (pstate & PSR_AA32_DIT_BIT)
		psr |= COMPAT_PSR_DIT_BIT;
	return psr;
}

/* The ARM-private syscalls (asm/unistd.h) and the instructions that stand
 * for a breakpoint to a debugger, which native arm64 reports as SIGTRAP. */
#define UML_AARCH32_BREAK_ARM		0x07f001f0
#define UML_AARCH32_BREAK_THUMB		0xde01
#define UML_AARCH32_BREAK_THUMB2_LO	0xf7f0
#define UML_AARCH32_BREAK_THUMB2_HI	0xa000

struct task_struct;
struct uml_pt_regs;
struct user_regset_view;

/* arch/arm64/um/aarch32.c */
extern unsigned long uml_arm64_compat_hwcap;
extern unsigned long uml_arm64_compat_hwcap2;
extern bool uml_arm64_aarch32_supported(void);

/* arch/um/kernel/skas/uaccess.c */
extern int uml_xchg_user(void __user *uaddr, unsigned int size, u32 *value);

/* arch/arm64/um/ptrace32.c */
extern bool uml_arm64_valid_compat_pstate(unsigned long *pstate);
extern const struct user_regset_view *
uml_arm64_aarch32_regset_view(struct task_struct *task);

#endif
