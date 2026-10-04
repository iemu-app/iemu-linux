/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _UM_ARM64_SME_H
#define _UM_ARM64_SME_H

#include <linux/elf.h>
#include <linux/sched.h>
#include <sysdep/sme.h>

/* The largest streaming vector length an SME CPU can have, in quadwords. */
#define UML_ARM64_SME_VQ_MAX 16

#ifdef CONFIG_UML_ARM64_SME
/*
 * The streaming vector length in bytes when the Darwin host implements SME
 * for this run, the only one a task can have, else 0.  Every SME duty of the
 * kernel is active only while it is non-zero.
 */
extern unsigned int uml_arm64_sme_vl;
/* Whether the virtual CPU implements SME2, and with it ZT0. */
extern bool uml_arm64_sme2;
#else
#define uml_arm64_sme_vl 0U
#define uml_arm64_sme2 false
#endif

static inline elf_fpregset_t *uml_arm64_fp_registers(struct task_struct *task)
{
	return (elf_fpregset_t *)task->thread.regs.regs.fp;
}

static inline struct uml_arm64_sme_registers *
uml_arm64_sme_registers(struct task_struct *task)
{
	return UML_ARM64_SME_REGISTERS(task->thread.regs.regs.fp);
}

/* The task's SME storage, or NULL while it has none. */
static inline u8 *uml_arm64_sme_state(struct task_struct *task)
{
	return (u8 *)(unsigned long)uml_arm64_sme_registers(task)->state;
}

static inline unsigned long *uml_arm64_svcr(struct task_struct *task)
{
	return &task->thread.regs.regs.svcr;
}

struct membuf;
struct pt_regs;
struct uml_arm64_rt_sigframe;
struct user_regset;

int uml_arm64_sme_alloc(struct task_struct *task);
void uml_arm64_task_smstop_sm(struct task_struct *task);
int uml_arm64_sme_set_vector_length(struct task_struct *task, unsigned long vl,
				    unsigned long flags);

#define UML_ARM64_SME_REGSET_OPS(name) \
int uml_arm64_##name##_get(struct task_struct *target, \
			   const struct user_regset *regset, \
			   struct membuf to); \
int uml_arm64_##name##_set(struct task_struct *target, \
			   const struct user_regset *regset, \
			   unsigned int pos, unsigned int count, \
			   const void *kbuf, const void __user *ubuf)
UML_ARM64_SME_REGSET_OPS(tls);
UML_ARM64_SME_REGSET_OPS(ssve);
UML_ARM64_SME_REGSET_OPS(za);
UML_ARM64_SME_REGSET_OPS(zt);
#undef UML_ARM64_SME_REGSET_OPS

/*
 * Signal frames with SME records (sme_signal.c), for signal.c to call while
 * uml_arm64_sme_vl is non-zero: the size of the current task's frame or a
 * negative error, writing its SME records, sigreturn's parse and restore of
 * every record, and the state a handler starts in.
 */
long uml_arm64_sme_sigframe_size(void);
int uml_arm64_sme_save_sigframe(struct uml_arm64_rt_sigframe __user *frame,
				struct pt_regs *regs);
int uml_arm64_sme_restore_sigframe(struct pt_regs *regs,
				   struct uml_arm64_rt_sigframe __user *frame);
void uml_arm64_sme_enter_handler(void);

#endif
