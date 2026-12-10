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

/*
 * PSTATE.nRW: the task runs AArch32 code, whose R0-R14 are x0-x14 and whose
 * syscall number is r7 rather than x8 (asm/aarch32.h).  The stack pointer
 * that UPT_SP() names is the A64 one; an AArch32 task's is x13.
 */
#define UML_ARM64_PSTATE_NRW 0x10UL
#define UML_ARM64_PSTATE_T 0x20UL
#define UPT_AARCH32(regs) ((UPT_PSTATE(regs) & UML_ARM64_PSTATE_NRW) != 0)
#define UPT_USER_SP(regs) \
	(UPT_AARCH32(regs) ? UPT_X((regs), 13) : UPT_SP(regs))
#define UPT_SYSCALL_ARCH_NR(regs) \
	(UPT_AARCH32(regs) ? (unsigned int)UPT_X((regs), 7) : \
	 UPT_X((regs), 8))

/*
 * x0 is both the first argument and the return-value register, and, as on
 * native arm64, it is the argument until the call returns: a tracer reads it
 * at the entry stop, and what it writes there is what the call gets.  orig_x0
 * is the argument as the task passed it, which the Darwin host records at
 * every entry; the system call reports (syscall_get_arguments, audit) and a
 * restart use it.
 */
#define UPT_SYSCALL_ARG1(regs) UPT_X((regs), 0)
#define UPT_SYSCALL_ENTRY_ARG1(regs) ((regs)->orig_x0)
#define UPT_SYSCALL_ARG2(regs) UPT_X((regs), 1)
#define UPT_SYSCALL_ARG3(regs) UPT_X((regs), 2)
#define UPT_SYSCALL_ARG4(regs) UPT_X((regs), 3)
#define UPT_SYSCALL_ARG5(regs) UPT_X((regs), 4)
#define UPT_SYSCALL_ARG6(regs) UPT_X((regs), 5)
#define UPT_SYSCALL_ROLLBACK(regs) \
	(UPT_X((regs), 0) = (regs)->orig_x0)
/*
 * As in el0_svc_common(), the system call number is an int and -1
 * (NO_SYSCALL) is the one number handle_syscall() presets x0 for.  A tracer
 * or seccomp that sets it skips the call and leaves x0 as it wrote it; any
 * other number the kernel has no call for returns -ENOSYS.
 */
#define UPT_SYSCALL_PRESET_ENOSYS(regs) ((int)UPT_SYSCALL_NR(regs) == -1)
#define UPT_SYSCALL_REPORT_ENOSYS(regs, nr) ((nr) != -1)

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
	 * never writes; zero for every other task.
	 */
	unsigned long tpidrro;
	/* Generic PAuth key, inherited with the task register prefix. */
	unsigned long pacga_key[2];
	unsigned long fp[];
};

#define EMPTY_UML_PT_REGS { }
#define UPT_SYSCALL_NR(regs) ((regs)->syscall)
#define UPT_FAULTINFO(regs) (&(regs)->faultinfo)
#define UPT_IS_USER(regs) ((regs)->is_user)
#define UPT_RESTART_SYSCALL(regs) do { \
	/* AArch64 returns syscall results in x0, which is also argument 1. \
	 * Restore it before re-executing SVC; unlike x86, rewinding the PC \
	 * alone would retry with -ERESTART* as the first argument. \
	 * AArch32 rewinds its 16-bit Thumb SVC by 2 bytes and its ARM SVC \
	 * by 4 and, like arm64 Linux, leaves ITSTATE as the call left it. \
	 */ \
	UPT_X((regs), 0) = (regs)->orig_x0; \
	UPT_IP(regs) -= (UPT_AARCH32(regs) && \
			 (UPT_PSTATE(regs) & UML_ARM64_PSTATE_T)) ? 2 : 4; \
} while (0)

/*
 * A system call stop holds 0 (entry) or 1 (exit) in x7, in r12 of an AArch32
 * task, for as long as the tracer looks, as native arm64 does, so that a
 * tracer can tell the stops apart.  The task's own value comes back when the
 * stop ends, whatever the tracer wrote.
 */
static inline unsigned long upt_syscall_stop_begin(struct uml_pt_regs *regs,
						   unsigned long marker)
{
	unsigned long saved = UPT_X(regs, UPT_AARCH32(regs) ? 12 : 7);

	UPT_X(regs, UPT_AARCH32(regs) ? 12 : 7) = marker;
	return saved;
}

static inline void upt_syscall_stop_end(struct uml_pt_regs *regs,
					unsigned long saved)
{
	UPT_X(regs, UPT_AARCH32(regs) ? 12 : 7) = saved;
}

#define UPT_SYSCALL_STOP_BEGIN(regs, exit) \
	upt_syscall_stop_begin((regs), (exit))
#define UPT_SYSCALL_STOP_END(regs, saved) \
	upt_syscall_stop_end((regs), (saved))

/* Whether the undefined instruction at an AArch32 task's pc is one of the
 * encodings which stand for a breakpoint to a debugger (aarch32.c). */
extern int uml_arm64_aarch32_break(struct uml_pt_regs *regs);
/* Whether abi.cp15_barrier lets an AArch32 task execute CP15 barriers. */
extern int uml_arm64_cp15_barrier_enabled(void);

/*
 * What uml_arm64_aarch32_emulate() made of the undefined instruction at an
 * AArch32 task's pc (armv8_deprecated.c): it is not one the kernel emulates
 * here, so the task gets SIGILL; it was emulated and the pc is past it; or
 * it raised a signal itself and left the pc at the instruction.
 */
#define UML_ARM64_A32_UNDEFINED 0
#define UML_ARM64_A32_RETIRED 1
#define UML_ARM64_A32_SIGNALLED 2
extern int uml_arm64_aarch32_emulate(struct uml_pt_regs *regs);

extern unsigned long host_fp_size;
extern int arch_init_registers(int pid);

#endif
