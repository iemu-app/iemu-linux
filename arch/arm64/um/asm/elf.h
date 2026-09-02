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
#ifdef CONFIG_COMPAT
/* 8 MiB of VA for a 32-bit task's stack, 1 GiB for a 64-bit one. */
#define STACK_RND_MASK \
	(test_thread_flag(TIF_32BIT) ? 0x7ff >> (PAGE_SHIFT - 12) : \
	 0x3ffff >> (PAGE_SHIFT - 12))
#else
#define STACK_RND_MASK (0x3ffff >> (PAGE_SHIFT - 12))
#endif

#define elf_check_arch(header) \
	((header)->e_machine == EM_X86_64 && \
	 (header)->e_ident[EI_CLASS] == ELFCLASS64 && \
	 (header)->e_ident[EI_DATA] == ELFDATA2LSB)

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

#ifdef CONFIG_COMPAT
#define COMPAT_ELF_PLATFORM "i686"
#define COMPAT_ELF_ET_DYN_BASE 0x00400000UL

extern void start_thread(struct pt_regs *regs, unsigned long entry,
			 unsigned long stack);

#define compat_elf_check_arch(header) \
	((header)->e_machine == EM_386 && \
	 (header)->e_ident[EI_CLASS] == ELFCLASS32 && \
	 (header)->e_ident[EI_DATA] == ELFDATA2LSB)

static inline void uml_x86_32_elf_init(struct pt_regs *regs)
{
	struct uml_pt_regs *guest = &regs->regs;
	unsigned int index;

	/* An i386 task starts with no TLS descriptors. */
	for (index = 0; index < sizeof(guest->compat_tls) /
			sizeof(guest->compat_tls[0]); ++index)
		guest->compat_tls[index][0] = guest->compat_tls[index][1] = 0;
	UPT_X86_64(guest, UML_X86_64_RBX) = 0;
	UPT_X86_64(guest, UML_X86_64_RCX) = 0;
	UPT_X86_64(guest, UML_X86_64_RDX) = 0;
	UPT_X86_64(guest, UML_X86_64_RSI) = 0;
	UPT_X86_64(guest, UML_X86_64_RDI) = 0;
	UPT_X86_64(guest, UML_X86_64_RBP) = 0;
	UPT_X86_64(guest, UML_X86_64_R8) = 0;
	UPT_X86_64(guest, UML_X86_64_R9) = 0;
	UPT_X86_64(guest, UML_X86_64_R10) = 0;
	UPT_X86_64(guest, UML_X86_64_R11) = 0;
	UPT_X86_64(guest, UML_X86_64_R12) = 0;
	UPT_X86_64(guest, UML_X86_64_R13) = 0;
	UPT_X86_64(guest, UML_X86_64_R14) = 0;
	UPT_X86_64(guest, UML_X86_64_R15) = 0;
	UPT_X86_64_FS_BASE(guest) = 0;
	UPT_X86_64_GS_BASE(guest) = 0;
	UPT_X86_64_RFLAGS(guest) = UML_X86_RFLAGS_INITIAL;
	upt_x86_64_set_segment_selector(guest, 0, 0x2b);
	upt_x86_64_set_segment_selector(guest, 1, 0x23);
	upt_x86_64_set_segment_selector(guest, 2, 0x2b);
	upt_x86_64_set_segment_selector(guest, 3, 0x2b);
	upt_x86_64_set_segment_selector(guest, 4, 0);
	upt_x86_64_set_segment_selector(guest, 5, 0);
}

#define COMPAT_ELF_PLAT_INIT(regs, load_address) \
	uml_x86_32_elf_init(regs)

static inline void uml_x86_32_start_thread(struct pt_regs *regs,
					    unsigned long entry,
					    unsigned long stack)
{
	start_thread(regs, (u32)entry, (u32)stack);
	upt_x86_64_set_segment_selector(&regs->regs, 1, 0x23);
	upt_x86_64_set_segment_selector(&regs->regs, 2, 0x2b);
}

#define COMPAT_START_THREAD(executable, regs, entry, stack) \
	uml_x86_32_start_thread(regs, entry, stack)

#define COMPAT_SET_PERSONALITY(executable) do { \
	set_thread_flag(TIF_32BIT); \
	current->personality &= ~READ_IMPLIES_EXEC; \
} while (0)

#define COMPAT_ELF_NGREG 17
typedef unsigned int compat_elf_greg_t;
typedef compat_elf_greg_t compat_elf_gregset_t[COMPAT_ELF_NGREG];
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
