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
#ifdef CONFIG_UML_ARM64_AARCH32
/* 8 MiB of VA for an AArch32 task's stack, 1 GiB for an AArch64 one. */
#define STACK_RND_MASK \
	(test_thread_flag(TIF_32BIT) ? 0x7ff >> (PAGE_SHIFT - 12) : \
	 0x3ffff >> (PAGE_SHIFT - 12))
#else
#define STACK_RND_MASK (0x3ffff >> (PAGE_SHIFT - 12))
#endif

#define elf_check_arch(header) ((header)->e_machine == EM_AARCH64)

#define ELF_PLAT_INIT(regs, load_address) do { \
	PT_REGS_X((regs), 0) = 0; \
} while (0)

#ifdef CONFIG_COMPAT
#define SET_PERSONALITY(executable) do { \
	clear_thread_flag(TIF_32BIT); \
	current->personality &= ~READ_IMPLIES_EXEC; \
} while (0)
#else
#define SET_PERSONALITY(executable) do { \
	current->personality &= ~READ_IMPLIES_EXEC; \
} while (0)
#endif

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

#ifdef CONFIG_UML_ARM64_AARCH32
/*
 * AArch32 executables, which fs/compat_binfmt_elf.c loads with the compat_*
 * and COMPAT_* names below.  The auxiliary vector carries the compat HWCAPs
 * the run's engine reports (zero without AArch32, which makes compat exec
 * fail with ENOEXEC) and no AT_SYSINFO_EHDR or AT_MINSIGSTKSZ: there is no
 * 32-bit vDSO, and the 64-bit frame size is no 32-bit task's.
 */
#define COMPAT_ELF_PLATFORM		("v8l")
#undef COMPAT_ELF_HWCAP
#undef COMPAT_ELF_HWCAP2
#undef COMPAT_ELF_HWCAP3
#define COMPAT_ELF_HWCAP		(uml_arm64_compat_hwcap)
#define COMPAT_ELF_HWCAP2		(uml_arm64_compat_hwcap2)
/* PIE load location for compat arm. Must match ARM ELF_ET_DYN_BASE. */
#define COMPAT_ELF_ET_DYN_BASE		0x000400000UL
#define COMPAT_ARCH_DLINFO
#define EF_ARM_EABI_MASK		0xff000000

typedef unsigned int compat_elf_greg_t;
typedef compat_elf_greg_t compat_elf_gregset_t[COMPAT_ELF_NGREG];

struct elf32_hdr;
extern int compat_elf_check_arch(const struct elf32_hdr *hdr);
#define compat_elf_check_arch		compat_elf_check_arch

/*
 * Unlike the native SET_PERSONALITY macro, the compat version maintains
 * READ_IMPLIES_EXEC across an execve() since this is the behaviour on
 * arch/arm.
 */
#define COMPAT_SET_PERSONALITY(ex) set_thread_flag(TIF_32BIT)
#define compat_elf_read_implies_exec(ex, stk) ((stk) == EXSTACK_DEFAULT)
extern void compat_start_thread(struct pt_regs *regs, unsigned long pc,
				unsigned long sp);
#define compat_start_thread		compat_start_thread

/* The vectors page with the kuser helpers, and the signal-return page. */
#define compat_arch_setup_additional_pages aarch32_setup_additional_pages
struct linux_binprm;
extern int aarch32_setup_additional_pages(struct linux_binprm *bprm,
					  int uses_interp);
#endif

/*
 * What every configuration puts in the auxiliary vector beside the standard
 * entries: AT_SYSINFO_EHDR, the vDSO's address, where the task has one; and,
 * with SME, AT_MINSIGSTKSZ, which gives the stack the largest signal frame
 * needs, as on native arm64.  Without SME the vector stays as it was.
 */
#ifdef CONFIG_UML_ARM64_VDSO
#define UML_ARM64_VDSO_DLINFO do { \
	if (current->mm->context.vdso) \
		NEW_AUX_ENT(AT_SYSINFO_EHDR, current->mm->context.vdso); \
} while (0)
#else
#define UML_ARM64_VDSO_DLINFO do { } while (0)
#endif

#ifdef CONFIG_UML_ARM64_SME
extern unsigned long uml_arm64_minsigstksz;
#define UML_ARM64_SME_DLINFO do { \
	if (uml_arm64_minsigstksz) \
		NEW_AUX_ENT(AT_MINSIGSTKSZ, uml_arm64_minsigstksz); \
} while (0)
#else
#define UML_ARM64_SME_DLINFO do { } while (0)
#endif

#define ARCH_DLINFO do { \
	UML_ARM64_VDSO_DLINFO; \
	UML_ARM64_SME_DLINFO; \
} while (0)

#ifdef UML_HOST_DARWIN
/* Maps the page that holds the sigreturn trampoline (signal.c) and the vDSO. */
#define ARCH_HAS_SETUP_ADDITIONAL_PAGES 1
struct linux_binprm;
extern int arch_setup_additional_pages(struct linux_binprm *bprm,
				       int uses_interp);
#endif

#ifdef CONFIG_UML_ARM64_VDSO
/*
 * Maps the vDSO into the task being executed, which holds mm's mmap lock for
 * writing, and records its address in mm->context.vdso.  Leaves the task
 * with no vDSO if the kernel could not build the image.
 */
struct mm_struct;
extern int uml_arm64_vdso_map(struct mm_struct *mm);
#endif

#endif
