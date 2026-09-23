/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_UM_ARM64_PROCESSOR_H
#define _ASM_UM_ARM64_PROCESSOR_H

#define STACKSLOTS_PER_LINE 4

#include <linux/time-internal.h>
#include <sysdep/faultinfo.h>

#ifdef CONFIG_UML_X86_64_USERSPACE_ONLY
/*
 * The x86 debug registers a tracer sees.  UML arms no hardware breakpoint,
 * so they hold only what x86 Linux keeps without one: DR0 to DR3 addresses
 * staged for a disabled breakpoint, with the length and type its checks
 * apply to them, DR6 as the last #DB left it, and DR7 as last written.
 */
struct uml_x86_64_debugregs {
	unsigned long address[4];
	unsigned long dr6;
	unsigned long dr7;
	/* Slots holding a staged breakpoint, and each one's DR7 length
	 * and type field. */
	unsigned char staged;
	unsigned char control[4];
};
#endif

struct arch_thread {
	unsigned long tpidr_el0;
	void *darwin_task;
	struct faultinfo faultinfo;
#ifdef CONFIG_UML_ARM64_SME
	/* PR_SME_VL_INHERIT, which survives exec. */
	bool sme_vl_inherit;
#endif
#ifdef CONFIG_UML_X86_64_USERSPACE_ONLY
	struct uml_x86_64_debugregs debugregs;
#endif
};

#define INIT_ARCH_THREAD { .tpidr_el0 = 0, .darwin_task = NULL, \
	.faultinfo = { 0, 0, 0 } }

static inline void arch_flush_thread(struct arch_thread *thread)
{
	thread->tpidr_el0 = 0;
#ifdef CONFIG_UML_X86_64_USERSPACE_ONLY
	/* Like flush_ptrace_hw_breakpoint(): exec drops every breakpoint
	 * and clears DR6 and DR7. */
	thread->debugregs = (struct uml_x86_64_debugregs) { 0 };
#endif
}

static inline void arch_copy_thread(struct arch_thread *from,
			    struct arch_thread *to)
{
	to->tpidr_el0 = from->tpidr_el0;
#ifdef CONFIG_UML_ARM64_SME
	to->sme_vl_inherit = from->sme_vl_inherit;
#endif
#ifdef CONFIG_UML_X86_64_USERSPACE_ONLY
	/* Like x86 copy_thread(): a child inherits DR6 and DR7 but none of
	 * the parent's breakpoints. */
	to->debugregs = (struct uml_x86_64_debugregs) {
		.dr6 = from->debugregs.dr6,
		.dr7 = from->debugregs.dr7,
	};
#endif
}

#ifdef CONFIG_UML_ARM64_SME
/* SME task state (arch/arm64/um/sme.c), hooked into the common UML task
 * lifecycle and prctl(). */
struct task_struct;
extern void uml_arm64_sme_dup_task(struct task_struct *dst);
extern int uml_arm64_sme_copy_thread(struct task_struct *p,
				     unsigned long clone_flags);
extern void uml_arm64_sme_flush_thread(void);
extern int uml_arm64_sme_set_current_vl(unsigned long arg);
extern int uml_arm64_sme_get_current_vl(void);
#define SME_SET_VL(arg) uml_arm64_sme_set_current_vl(arg)
#define SME_GET_VL() uml_arm64_sme_get_current_vl()
#endif

#ifndef CONFIG_UML_X86_64_USERSPACE_ONLY
struct task_struct;
void uml_arm64_pacga_rekey(struct task_struct *task);
int uml_arm64_pac_reset_keys(struct task_struct *task, unsigned long keys);
int uml_arm64_pac_set_enabled_keys(struct task_struct *task, unsigned long keys,
				  unsigned long enabled);
int uml_arm64_pac_get_enabled_keys(struct task_struct *task);
#define PAC_RESET_KEYS(task, keys) uml_arm64_pac_reset_keys(task, keys)
#define PAC_SET_ENABLED_KEYS(task, keys, enabled) \
	uml_arm64_pac_set_enabled_keys(task, keys, enabled)
#define PAC_GET_ENABLED_KEYS(task) uml_arm64_pac_get_enabled_keys(task)
#endif

#ifdef CONFIG_UML_ARM64_TAGGED_ADDR_ABI
struct task_struct;
extern long set_tagged_addr_ctrl(struct task_struct *task, unsigned long arg);
extern long get_tagged_addr_ctrl(struct task_struct *task);
extern void uml_arm64_tagged_addr_flush_thread(void);
#define SET_TAGGED_ADDR_CTRL(arg)	set_tagged_addr_ctrl(current, arg)
#define GET_TAGGED_ADDR_CTRL()		get_tagged_addr_ctrl(current)
#endif

#define current_sp() ({ void *sp; asm("mov %0, sp" : "=r"(sp)); sp; })
#define current_bp() ({ unsigned long fp; asm("mov %0, x29" : "=r"(fp)); fp; })

/* Seccomp exposes KSTK_EIP as si_call_addr, so use the guest user PC. */
#define KSTK_EIP(task) UPT_IP(&(task)->thread.regs.regs)
#define KSTK_ESP(task) UPT_SP(&(task)->thread.regs.regs)
#define KSTK_EBP(task) \
	UPT_X86_64(&(task)->thread.regs.regs, UML_X86_64_RBP)

#ifdef UML_HOST_DARWIN
void darwin_cpu_relax(void);
#endif

static __always_inline void cpu_relax(void)
{
	if (time_travel_mode == TT_MODE_INFCPU ||
	    time_travel_mode == TT_MODE_EXTERNAL)
		time_travel_ndelay(1);
#ifdef UML_HOST_DARWIN
	else
		darwin_cpu_relax();
#else
	else
		asm volatile("yield" : : : "memory");
#endif
}

#define task_pt_regs(task) (&(task)->thread.regs)

#ifdef CONFIG_UML_ARM64_AARCH32
/*
 * An AArch32 task's address space, as arm64 Linux's: the last page of 4 GiB
 * is not the task's, its stack ends at the kuser helpers' page, and its
 * legacy mmap area starts a quarter of the way up.
 */
#define AARCH32_VECTORS_BASE		0xffff0000UL
#define UML_COMPAT_TASK_SIZE		(0x100000000UL - PAGE_SIZE)
#define UML_COMPAT_STACK_TOP		AARCH32_VECTORS_BASE
#define UML_COMPAT_TASK_UNMAPPED_BASE \
	PAGE_ALIGN(UML_COMPAT_TASK_SIZE / 4)
#endif

#ifdef CONFIG_UML_X86_64_USERSPACE_ONLY
/*
 * An i386 task's address space, as x86's: the top 8 KiB of 4 GiB belong to
 * the kernel, the stack ends two pages below that, and the legacy mmap area
 * starts a third of the way up.
 */
#define UML_X86_32_TASK_SIZE		0xffffe000UL
#define UML_COMPAT_TASK_SIZE		UML_X86_32_TASK_SIZE
#define UML_COMPAT_STACK_TOP		(UML_X86_32_TASK_SIZE - 2 * PAGE_SIZE)
#define UML_COMPAT_TASK_UNMAPPED_BASE \
	PAGE_ALIGN(UML_X86_32_TASK_SIZE / 3)

extern int uml_x86_64_get_tsc_mode(unsigned long address);
extern int uml_x86_64_set_tsc_mode(unsigned int mode);

#define GET_TSC_CTL(address) uml_x86_64_get_tsc_mode((address))
#define SET_TSC_CTL(mode) uml_x86_64_set_tsc_mode((mode))
#endif

#include <asm/processor-generic.h>

#endif
