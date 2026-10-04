/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _SYSDEP_UM_ARM64_SME_H
#define _SYSDEP_UM_ARM64_SME_H

/*
 * Every arm64 task's Darwin bridge tail holds its SME registers right after
 * its 528-byte FP registers, whether or not the host implements SME for the
 * run (struct darwin_uml_guest_sme_registers).  The Darwin side checks this
 * mirror against the bridge header, which the kernel side cannot include.
 */
struct uml_arm64_sme_registers {
	unsigned long long tpidr2;
	/* The task's SME storage, UML_ARM64_SME_STATE_SIZE(svl) bytes. */
	unsigned long long state;
	unsigned int svl;
	unsigned int reserved;
};

#define UML_ARM64_FP_REGISTERS_SIZE 528
#define UML_ARM64_TASK_TAIL_SIZE \
	(UML_ARM64_FP_REGISTERS_SIZE + sizeof(struct uml_arm64_sme_registers))
#define UML_ARM64_SME_REGISTERS(fp) ((struct uml_arm64_sme_registers *) \
	((char *)(fp) + UML_ARM64_FP_REGISTERS_SIZE))

/*
 * The storage holds Z0-Z31, P0-P15, ZA as svl horizontal vectors, then ZT0,
 * for a streaming vector length of svl bytes.  The low 16 bytes of each Z
 * are a copy of the matching V in the FP registers, which own them.
 */
#define UML_ARM64_SME_Z_OFFSET(svl, n) ((n) * (svl))
#define UML_ARM64_SME_P_OFFSET(svl, n) (32 * (svl) + (n) * ((svl) / 8))
#define UML_ARM64_SME_ZA_OFFSET(svl, row) (34 * (svl) + (row) * (svl))
#define UML_ARM64_SME_ZT0_OFFSET(svl) (34 * (svl) + (svl) * (svl))
#define UML_ARM64_SME_ZT0_SIZE 64
#define UML_ARM64_SME_STATE_SIZE(svl) \
	(UML_ARM64_SME_ZT0_OFFSET(svl) + UML_ARM64_SME_ZT0_SIZE)

/* uml_pt_regs.svcr: PSTATE.SM and PSTATE.ZA. */
#define UML_ARM64_SVCR_SM 0x1UL
#define UML_ARM64_SVCR_ZA 0x2UL

/* Kernel entry points of the Darwin user-mode return path. */
extern void uml_arm64_sme_syscall_enter(void);
extern int uml_arm64_sme_access(void);

#endif
