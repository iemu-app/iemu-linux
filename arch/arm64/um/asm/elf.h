/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_UM_ARM64_ELF_H
#define _ASM_UM_ARM64_ELF_H

#include <asm/user.h>
#include <asm/ptrace.h>
#include <uapi/asm/hwcap.h>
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
#define ELF_ARCH EM_X86_64
#define ELF_PLATFORM "x86_64"
/* CPUID is the authoritative x86 feature interface.  Keep the auxiliary
 * vector empty until every advertised bit is tied to the gadget feature
 * matrix.
 */
#define ELF_HWCAP 0
#define ELF_HWCAP2 0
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

#define elf_check_arch(header) ((header)->e_machine == EM_X86_64)

/* x86-64 starts a task with the flat 64-bit code and stack selectors and
 * with RFLAGS IF and bit 1, as Linux's start_thread(); the data selectors
 * stay null as flush_thread() left them.
 */
#define ELF_PLAT_INIT(regs, load_address) do { \
	UPT_X86_64(&(regs)->regs, UML_X86_64_RDX) = 0; \
	UPT_X86_64_RFLAGS(&(regs)->regs) = UML_X86_RFLAGS_INITIAL; \
	upt_x86_64_set_segment_selector(&(regs)->regs, 1, 0x33); \
	upt_x86_64_set_segment_selector(&(regs)->regs, 2, 0x2b); \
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
#define ELF_NGREG 27
typedef elf_greg_t elf_gregset_t[ELF_NGREG];

struct uml_arm64_fpsimd_state {
	unsigned __int128 vregs[32];
	unsigned int fpsr;
	unsigned int fpcr;
};
typedef struct uml_arm64_fpsimd_state elf_fpregset_t;

#define ELF_CORE_COPY_REGS(destination, source) do { \
	struct uml_pt_regs *guest = &(source)->regs; \
	(destination)[0] = UPT_X86_64(guest, UML_X86_64_R15); \
	(destination)[1] = UPT_X86_64(guest, UML_X86_64_R14); \
	(destination)[2] = UPT_X86_64(guest, UML_X86_64_R13); \
	(destination)[3] = UPT_X86_64(guest, UML_X86_64_R12); \
	(destination)[4] = UPT_X86_64(guest, UML_X86_64_RBP); \
	(destination)[5] = UPT_X86_64(guest, UML_X86_64_RBX); \
	(destination)[6] = UPT_X86_64(guest, UML_X86_64_R11); \
	(destination)[7] = UPT_X86_64(guest, UML_X86_64_R10); \
	(destination)[8] = UPT_X86_64(guest, UML_X86_64_R9); \
	(destination)[9] = UPT_X86_64(guest, UML_X86_64_R8); \
	(destination)[10] = UPT_X86_64(guest, UML_X86_64_RAX); \
	(destination)[11] = UPT_X86_64(guest, UML_X86_64_RCX); \
	(destination)[12] = UPT_X86_64(guest, UML_X86_64_RDX); \
	(destination)[13] = UPT_X86_64(guest, UML_X86_64_RSI); \
	(destination)[14] = UPT_X86_64(guest, UML_X86_64_RDI); \
	(destination)[15] = UPT_SYSCALL_NR(guest); \
	(destination)[16] = UPT_X86_64_RIP(guest); \
	(destination)[17] = upt_x86_64_segment_selector(guest, 1); \
	(destination)[18] = UPT_X86_64_RFLAGS(guest); \
	(destination)[19] = UPT_X86_64(guest, UML_X86_64_RSP); \
	(destination)[20] = upt_x86_64_segment_selector(guest, 2); \
	(destination)[21] = UPT_X86_64_FS_BASE(guest); \
	(destination)[22] = UPT_X86_64_GS_BASE(guest); \
	(destination)[23] = upt_x86_64_segment_selector(guest, 3); \
	(destination)[24] = upt_x86_64_segment_selector(guest, 0); \
	(destination)[25] = upt_x86_64_segment_selector(guest, 4); \
	(destination)[26] = upt_x86_64_segment_selector(guest, 5); \
} while (0);

#define FIXADDR_USER_START 0
#define FIXADDR_USER_END 0

#endif
