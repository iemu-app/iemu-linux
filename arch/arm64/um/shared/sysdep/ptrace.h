/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _SYSDEP_UM_ARM64_PTRACE_H
#define _SYSDEP_UM_ARM64_PTRACE_H

#include <generated/user_constants.h>
#include <sysdep/faultinfo.h>

#define MAX_REG_OFFSET UM_FRAME_SIZE
#define MAX_REG_NR (MAX_REG_OFFSET / sizeof(unsigned long))

#define REGS_X(regs, n) ((regs)[HOST_X0 + (n)])
#define REGS_FP(regs) ((regs)[HOST_FP])
#define REGS_LR(regs) ((regs)[HOST_LR])
#define REGS_SP(regs) ((regs)[HOST_SP])
#define REGS_IP(regs) ((regs)[HOST_IP])
#define REGS_PSTATE(regs) ((regs)[HOST_PSTATE])

#define UPT_X(regs, n) REGS_X((regs)->gp, n)
#define UPT_FP(regs) REGS_FP((regs)->gp)
#define UPT_LR(regs) REGS_LR((regs)->gp)
#define UPT_SP(regs) REGS_SP((regs)->gp)
#define UPT_IP(regs) REGS_IP((regs)->gp)
#define UPT_PSTATE(regs) REGS_PSTATE((regs)->gp)

enum uml_x86_64_register {
	UML_X86_64_RAX,
	UML_X86_64_RCX,
	UML_X86_64_RDX,
	UML_X86_64_RBX,
	UML_X86_64_RSP,
	UML_X86_64_RBP,
	UML_X86_64_RSI,
	UML_X86_64_RDI,
	UML_X86_64_R8,
	UML_X86_64_R9,
	UML_X86_64_R10,
	UML_X86_64_R11,
	UML_X86_64_R12,
	UML_X86_64_R13,
	UML_X86_64_R14,
	UML_X86_64_R15,
	UML_X86_64_REGISTER_COUNT,
};

struct uml_pt_regs {
	unsigned long gp[MAX_REG_NR];
	unsigned long orig_x0;
	struct faultinfo faultinfo;
	long syscall;
	int is_user;
	unsigned int padding;
	/*
	 * FEAT_FPMR and the user-visible SVCR controls are not part of the
	 * fixed user_pt_regs/FPSIMD prefixes.  They still belong to the task,
	 * rather than a host vCPU, and must survive a Darwin backend boundary.
	 */
	unsigned long fpmr;
	unsigned long svcr;
	/*
	 * The i386 TLS descriptors of an x86_64-userspace kernel's compat task,
	 * one struct user_desc per pair; every other task leaves them zero.
	 * They are task state rather than host-vCPU state and therefore precede
	 * the flexible floating-point register tail.
	 */
	unsigned long compat_tls[3][2];
	/*
	 * TPIDRURO of an AArch32 task, in bits 31:0, which the host reads and
	 * never writes; zero for every other task, as in every kernel of this
	 * bridge ABI.
	 */
	unsigned long tpidrro;
	/* Generic PAuth key, inherited with the task register prefix. */
	unsigned long pacga_key[2];
	unsigned long fp[];
};

#define UPT_X86_64(regs, n) UPT_X((regs), (n))
#define UPT_X86_64_RIP(regs) UPT_IP(regs)
#define UPT_X86_64_RFLAGS(regs) UPT_X((regs), 16)
/*
 * The RFLAGS bits a task controls, as on Linux x86: a signal frame restores
 * FIX_EFLAGS (CF, PF, AF, ZF, SF, TF, DF, OF, RF and AC), and a tracer may
 * also change NT (ptrace's FLAG_MASK). IF, IOPL, VM, VIF, VIP and ID keep
 * the task's value. start_thread() starts a task with IF and reserved bit 1,
 * which the Darwin host also sets on every entry to the task.
 */
#define UML_X86_RFLAGS_RESTORE_MASK 0x50dd5UL
#define UML_X86_RFLAGS_TRACER_MASK (UML_X86_RFLAGS_RESTORE_MASK | (1UL << 14))
#define UML_X86_RFLAGS_INITIAL 0x202UL
#define UPT_X86_64_FS_BASE(regs) UPT_X((regs), 17)
#define UPT_X86_64_GS_BASE(regs) UPT_X((regs), 18)
#define UML_X86_64_COMPAT_SYSCALL (1UL << 32)
#define UML_X86_32_TASK_MODE (1UL << 33)
/* PR_SET_TSC(PR_TSC_SIGSEGV): RDTSC and RDTSCP raise #GP. */
#define UML_X86_64_TSC_SIGSEGV (1UL << 34)

static inline int upt_x86_64_compat_syscall(const struct uml_pt_regs *regs)
{
	return !!(regs->svcr & UML_X86_64_COMPAT_SYSCALL);
}

#define UPT_X86_64_COMPAT_SYSCALL(regs) \
	upt_x86_64_compat_syscall(regs)

static inline int upt_x86_32_task_mode(const struct uml_pt_regs *regs)
{
	return !!(regs->svcr & UML_X86_32_TASK_MODE);
}

static inline void upt_x86_32_set_task_mode(struct uml_pt_regs *regs,
					     int enabled)
{
	if (enabled)
		regs->svcr |= UML_X86_32_TASK_MODE;
	else
		regs->svcr &= ~UML_X86_32_TASK_MODE;
}

static inline unsigned short
upt_x86_64_segment_selector(const struct uml_pt_regs *regs, unsigned int index)
{
	if (index < 4)
		return regs->fpmr >> (index * 16);
	return regs->svcr >> ((index - 4) * 16);
}

static inline void
upt_x86_64_set_segment_selector(struct uml_pt_regs *regs, unsigned int index,
				unsigned short selector)
{
	unsigned int shift;
	unsigned long *packed;

	if (index < 4) {
		shift = index * 16;
		packed = &regs->fpmr;
	} else {
		shift = (index - 4) * 16;
		packed = &regs->svcr;
	}
	*packed = (*packed & ~(0xffffUL << shift)) |
		((unsigned long)selector << shift);
}

#undef UPT_SP
#define UPT_SP(regs) UPT_X86_64((regs), UML_X86_64_RSP)
#define UPT_SYSCALL_RETURN(regs) UPT_X86_64((regs), UML_X86_64_RAX)

static inline unsigned long
upt_syscall_arch_nr(const struct uml_pt_regs *regs)
{
	if (upt_x86_64_compat_syscall(regs))
		return (unsigned int)UPT_X86_64(regs, UML_X86_64_RAX);
	return UPT_X86_64(regs, UML_X86_64_RAX);
}

#define UPT_SYSCALL_ARCH_NR(regs) upt_syscall_arch_nr(regs)

static inline unsigned long *
upt_syscall_argument(struct uml_pt_regs *regs, unsigned int argument)
{
	static const unsigned char x86_registers[] = {
		UML_X86_64_RDI, UML_X86_64_RSI, UML_X86_64_RDX,
		UML_X86_64_R10, UML_X86_64_R8, UML_X86_64_R9,
	};
	static const unsigned char x86_compat_registers[] = {
		UML_X86_64_RBX, UML_X86_64_RCX, UML_X86_64_RDX,
		UML_X86_64_RSI, UML_X86_64_RDI, UML_X86_64_RBP,
	};

	if (upt_x86_64_compat_syscall(regs))
		return &UPT_X86_64(regs, x86_compat_registers[argument]);
	return &UPT_X86_64(regs, x86_registers[argument]);
}

#define UPT_SYSCALL_ARG1(regs) (*upt_syscall_argument((regs), 0))
#define UPT_SYSCALL_ARG2(regs) (*upt_syscall_argument((regs), 1))
#define UPT_SYSCALL_ARG3(regs) (*upt_syscall_argument((regs), 2))
#define UPT_SYSCALL_ARG4(regs) (*upt_syscall_argument((regs), 3))
#define UPT_SYSCALL_ARG5(regs) (*upt_syscall_argument((regs), 4))
#define UPT_SYSCALL_ARG6(regs) (*upt_syscall_argument((regs), 5))

static inline void upt_save_original_syscall(struct uml_pt_regs *regs)
{
	unsigned int argument;

	if (upt_x86_64_compat_syscall(regs)) {
		UPT_X86_64(regs, UML_X86_64_RAX) =
			(unsigned int)UPT_X86_64(regs, UML_X86_64_RAX);
		for (argument = 0; argument < 6; argument++)
			*upt_syscall_argument(regs, argument) =
				(unsigned int)*upt_syscall_argument(regs, argument);
	}
	regs->orig_x0 = UPT_X86_64(regs, UML_X86_64_RAX);
}

#define UPT_SAVE_ORIGINAL_SYSCALL(regs) upt_save_original_syscall(regs)

static inline void upt_syscall_rollback(struct uml_pt_regs *regs)
{
	UPT_X86_64(regs, UML_X86_64_RAX) = regs->orig_x0;
}

#define UPT_SYSCALL_ROLLBACK(regs) upt_syscall_rollback(regs)

#define EMPTY_UML_PT_REGS { }
#define UPT_SYSCALL_NR(regs) ((regs)->syscall)
#define UPT_FAULTINFO(regs) (&(regs)->faultinfo)
#define UPT_IS_USER(regs) ((regs)->is_user)
#define UPT_RESTART_SYSCALL(regs) do { \
	UPT_X86_64((regs), UML_X86_64_RAX) = (regs)->orig_x0; \
	UPT_IP(regs) -= 2; \
} while (0)

extern unsigned long host_fp_size;
extern int arch_init_registers(int pid);

#endif
