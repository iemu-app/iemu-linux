/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_UM_ARM64_ELF_H
#define _ASM_UM_ARM64_ELF_H

#include <asm/user.h>
#include <asm/ptrace.h>
/*
 * The native header, which uapi/asm/ptrace.h also includes, defines ELF_HWCAP
 * and friends for the native CPU feature code; including it first lets the
 * definitions below replace those in every file.
 */
#include <asm/hwcap.h>
#include <uapi/linux/elf.h>

#define CORE_DUMP_USE_REGSET

#define R_AARCH64_NONE 0
#define R_AARCH64_ABS64 257
#define R_AARCH64_ABS32 258
#define R_AARCH64_PREL64 260
#define R_AARCH64_PREL32 261
#define R_AARCH64_ADR_PREL_PG_HI21 275
#define R_AARCH64_ADD_ABS_LO12_NC 277
#define R_AARCH64_JUMP26 282
#define R_AARCH64_CALL26 283
#define R_AARCH64_RELATIVE 1027

#define ELF_CLASS ELFCLASS64
#define ELF_DATA ELFDATA2LSB
#define ELF_ARCH EM_AARCH64
#define ELF_PLATFORM "aarch64"
/*
 * Obtain the virtual CPU profile after the host CLI has selected an execution
 * engine.  The backend deliberately reports only extensions implemented by
 * every path selected for that engine; it never copies an unchecked host mask
 * into the guest auxiliary vector.
 */
#undef ELF_HWCAP
#undef ELF_HWCAP2
#undef ELF_HWCAP3
#ifdef UML_HOST_DARWIN
extern unsigned long darwin_uml_guest_hwcap(void);
extern unsigned long darwin_uml_guest_hwcap2(void);
#define ELF_HWCAP darwin_uml_guest_hwcap()
#define ELF_HWCAP2 darwin_uml_guest_hwcap2()
#else
#define ELF_HWCAP (HWCAP_FP | HWCAP_ASIMD)
#define ELF_HWCAP2 0
#endif
#define ELF_EXEC_PAGESIZE PAGE_SIZE
#define ELF_ET_DYN_BASE (TASK_SIZE * 2 / 3)
#define STACK_RND_MASK (0x3ffff >> (PAGE_SHIFT - 12))

#define elf_check_arch(header) ((header)->e_machine == EM_AARCH64)

#define ELF_PLAT_INIT(regs, load_address) do { \
	PT_REGS_X((regs), 0) = 0; \
} while (0)

#define SET_PERSONALITY(executable) do { \
	current->personality &= ~READ_IMPLIES_EXEC; \
} while (0)

typedef unsigned long elf_greg_t;
#define ELF_NGREG 34
typedef elf_greg_t elf_gregset_t[ELF_NGREG];

struct uml_arm64_fpsimd_state {
	unsigned __int128 vregs[32];
	unsigned int fpsr;
	unsigned int fpcr;
};
typedef struct uml_arm64_fpsimd_state elf_fpregset_t;

#define ELF_CORE_COPY_REGS(destination, source) do { \
	int register_index; \
	for (register_index = 0; register_index < 31; register_index++) \
		(destination)[register_index] = PT_REGS_X((source), register_index); \
	(destination)[31] = PT_REGS_SP(source); \
	(destination)[32] = PT_REGS_IP(source); \
	(destination)[33] = PT_REGS_PSTATE(source); \
} while (0);

#define FIXADDR_USER_START 0
#define FIXADDR_USER_END 0

#ifdef CONFIG_UML_ARM64_SME
/*
 * With SME, AT_MINSIGSTKSZ gives the stack the largest signal frame needs,
 * as on native arm64; without it the vector stays as it was.
 */
extern unsigned long uml_arm64_minsigstksz;
#define ARCH_DLINFO do { \
	if (uml_arm64_minsigstksz) \
		NEW_AUX_ENT(AT_MINSIGSTKSZ, uml_arm64_minsigstksz); \
} while (0)
#endif

#ifdef UML_HOST_DARWIN
/* Maps the page that holds the sigreturn trampoline (signal.c). */
#define ARCH_HAS_SETUP_ADDITIONAL_PAGES 1
struct linux_binprm;
extern int arch_setup_additional_pages(struct linux_binprm *bprm,
				       int uses_interp);
#endif

#endif
