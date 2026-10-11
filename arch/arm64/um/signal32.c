// SPDX-License-Identifier: GPL-2.0-only
/*
 * Signal frames of AArch32 tasks, from arch/arm64/kernel/signal32.c.
 *
 * Based on arch/arm/kernel/signal.c
 *
 * Copyright (C) 1995-2009 Russell King
 * Copyright (C) 2012 ARM Ltd.
 * Modified by Will Deacon <will.deacon@arm.com>
 *
 * The frames are arch/arm's.  A task's registers are in the bridge image
 * (asm/aarch32.h): r0-r12 are x0-x12, sp and lr are x13 and x14, the CPSR is
 * pstate, and D0-D31 are V0-V15.
 */

#include <linux/compat.h>
#include <linux/ptrace.h>
#include <linux/sched.h>
#include <linux/signal.h>
#include <linux/syscalls.h>
#include <linux/uaccess.h>

#include <asm/aarch32.h>
#include <asm/elf.h>
#include <asm/signal32.h>
#include <asm/unistd_compat_32.h>
#include "signal_frame.h"

struct compat_vfp_sigframe {
	compat_ulong_t	magic;
	compat_ulong_t	size;
	struct compat_user_vfp {
		compat_u64	fpregs[32];
		compat_ulong_t	fpscr;
	} ufp;
	struct compat_user_vfp_exc {
		compat_ulong_t	fpexc;
		compat_ulong_t	fpinst;
		compat_ulong_t	fpinst2;
	} ufp_exc;
} __attribute__((__aligned__(8)));

#define VFP_MAGIC		0x56465001
#define VFP_STORAGE_SIZE	sizeof(struct compat_vfp_sigframe)
/* FPEXC.EN, the only bit the frame sets. */
#define VFP_FPEXC_EN		(1 << 30)

#define FSR_WRITE_SHIFT		(11)

struct compat_aux_sigframe {
	struct compat_vfp_sigframe	vfp;

	/* Something that isn't a valid magic number for any coprocessor.  */
	unsigned long			end_magic;
} __attribute__((__aligned__(8)));

static inline int put_sigset_t(compat_sigset_t __user *uset, sigset_t *set)
{
	compat_sigset_t	cset;

	cset.sig[0] = set->sig[0] & 0xffffffffull;
	cset.sig[1] = set->sig[0] >> 32;

	return copy_to_user(uset, &cset, sizeof(*uset));
}

static inline int get_sigset_t(sigset_t *set,
			       const compat_sigset_t __user *uset)
{
	compat_sigset_t s32;

	if (copy_from_user(&s32, uset, sizeof(*uset)))
		return -EFAULT;

	set->sig[0] = s32.sig[0] | (((long)s32.sig[1]) << 32);
	return 0;
}

/*
 * VFP save/restore code.  D(2n) and D(2n+1) are the low and high halves of
 * Vn, and the registers V16-V31, which AArch32 does not see, are the task's
 * and stay as they are.
 */
union __fpsimd_vreg {
	__uint128_t	raw;
	struct {
		u64	lo;
		u64	hi;
	};
};

static int compat_preserve_vfp_context(struct pt_regs *regs,
				       struct compat_vfp_sigframe __user *frame)
{
	const elf_fpregset_t *fpsimd = (const void *)regs->regs.fp;
	compat_ulong_t magic = VFP_MAGIC;
	compat_ulong_t size = VFP_STORAGE_SIZE;
	compat_ulong_t fpscr;
	int i, err = 0;

	/* Place structure header on the stack */
	err |= put_user(magic, &frame->magic);
	err |= put_user(size, &frame->size);

	for (i = 0; i < ARRAY_SIZE(frame->ufp.fpregs); i += 2) {
		union __fpsimd_vreg vreg = {
			.raw = fpsimd->vregs[i >> 1],
		};

		err |= put_user(vreg.lo, &frame->ufp.fpregs[i]);
		err |= put_user(vreg.hi, &frame->ufp.fpregs[i + 1]);
	}

	/* Create an AArch32 fpscr from the fpsr and the fpcr. */
	fpscr = (fpsimd->fpsr & VFP_FPSCR_STAT_MASK) |
		(fpsimd->fpcr & VFP_FPSCR_CTRL_MASK);
	err |= put_user(fpscr, &frame->ufp.fpscr);

	/*
	 * The exception registers aren't available so we fake up a
	 * basic FPEXC and zero everything else.
	 */
	err |= put_user((compat_ulong_t)VFP_FPEXC_EN, &frame->ufp_exc.fpexc);
	err |= put_user(0, &frame->ufp_exc.fpinst);
	err |= put_user(0, &frame->ufp_exc.fpinst2);

	return err ? -EFAULT : 0;
}

static int compat_restore_vfp_context(struct pt_regs *regs,
				      struct compat_vfp_sigframe __user *frame)
{
	elf_fpregset_t *fpsimd = (void *)regs->regs.fp;
	union __fpsimd_vreg vregs[16];
	compat_ulong_t magic, size, fpscr;
	int i, err = 0;

	err |= get_user(magic, &frame->magic);
	err |= get_user(size, &frame->size);

	if (err)
		return -EFAULT;
	if (magic != VFP_MAGIC || size != VFP_STORAGE_SIZE)
		return -EINVAL;

	for (i = 0; i < ARRAY_SIZE(frame->ufp.fpregs); i += 2) {
		err |= get_user(vregs[i >> 1].lo, &frame->ufp.fpregs[i]);
		err |= get_user(vregs[i >> 1].hi, &frame->ufp.fpregs[i + 1]);
	}

	/* Extract the fpsr and the fpcr from the fpscr */
	err |= get_user(fpscr, &frame->ufp.fpscr);
	if (err)
		return -EFAULT;

	for (i = 0; i < 16; i++)
		fpsimd->vregs[i] = vregs[i].raw;
	fpsimd->fpsr = fpscr & VFP_FPSCR_STAT_MASK;
	fpsimd->fpcr = fpscr & VFP_FPSCR_CTRL_MASK;

	return 0;
}

static int compat_restore_sigframe(struct pt_regs *regs,
				   struct compat_sigframe __user *sf)
{
	struct compat_sigcontext __user *mcontext = &sf->uc.uc_mcontext;
	struct compat_aux_sigframe __user *aux;
	unsigned long psr;
	sigset_t set;
	u32 value;
	int err, i;

	err = get_sigset_t(&set, &sf->uc.uc_sigmask);
	if (err == 0)
		set_current_blocked(&set);

	/* r0-r10, then fp (r11) and ip (r12). */
	for (i = 0; i < 13; i++) {
		err |= get_user(value, &mcontext->arm_r0 + i);
		PT_REGS_X(regs, i) = value;
	}
	err |= get_user(value, &mcontext->arm_sp);
	PT_REGS_X(regs, 13) = value;
	err |= get_user(value, &mcontext->arm_lr);
	PT_REGS_X(regs, 14) = value;
	err |= get_user(value, &mcontext->arm_pc);
	PT_REGS_IP(regs) = value & ~1UL;
	err |= get_user(psr, &mcontext->arm_cpsr);

	PT_REGS_PSTATE(regs) = compat_psr_to_pstate(psr);

	/*
	 * Avoid compat_sys_sigreturn() restarting.
	 */
	PT_REGS_SYSCALL_NR(regs) = -1;

	err |= !uml_arm64_valid_user_pstate(current, &PT_REGS_PSTATE(regs));

	aux = (struct compat_aux_sigframe __user *)sf->uc.uc_regspace;
	if (err == 0)
		err |= compat_restore_vfp_context(regs, &aux->vfp);

	return err;
}

COMPAT_SYSCALL_DEFINE0(sigreturn)
{
	struct pt_regs *regs = current_pt_regs();
	struct compat_sigframe __user *frame;

	/* Always make any pending restarted system calls return -EINTR */
	current->restart_block.fn = do_no_restart_syscall;

	/*
	 * Since we stacked the signal on a 64-bit boundary,
	 * then 'sp' should be word aligned here.  If it's
	 * not, then the user is trying to mess with us.
	 */
	if (PT_REGS_X(regs, 13) & 7)
		goto badframe;

	frame = (struct compat_sigframe __user *)PT_REGS_X(regs, 13);

	if (!access_ok(frame, sizeof(*frame)))
		goto badframe;

	if (compat_restore_sigframe(regs, frame))
		goto badframe;

	return PT_REGS_X(regs, 0);

badframe:
	force_sig(SIGSEGV);
	return 0;
}

COMPAT_SYSCALL_DEFINE0(rt_sigreturn)
{
	struct pt_regs *regs = current_pt_regs();
	struct compat_rt_sigframe __user *frame;

	/* Always make any pending restarted system calls return -EINTR */
	current->restart_block.fn = do_no_restart_syscall;

	/*
	 * Since we stacked the signal on a 64-bit boundary,
	 * then 'sp' should be word aligned here.  If it's
	 * not, then the user is trying to mess with us.
	 */
	if (PT_REGS_X(regs, 13) & 7)
		goto badframe;

	frame = (struct compat_rt_sigframe __user *)PT_REGS_X(regs, 13);

	if (!access_ok(frame, sizeof(*frame)))
		goto badframe;

	if (compat_restore_sigframe(regs, &frame->sig))
		goto badframe;

	if (compat_restore_altstack(&frame->sig.uc.uc_stack))
		goto badframe;

	return PT_REGS_X(regs, 0);

badframe:
	force_sig(SIGSEGV);
	return 0;
}

static void __user *compat_get_sigframe(unsigned long stack_top, int framesize)
{
	void __user *frame;

	/*
	 * ATPCS B01 mandates 8-byte alignment
	 */
	frame = compat_ptr((compat_uptr_t)((stack_top - framesize) & ~7));

	/*
	 * Check that we can actually write to the signal frame.
	 */
	if (!access_ok(frame, framesize))
		frame = NULL;

	return frame;
}

static void compat_setup_return(struct pt_regs *regs, struct k_sigaction *ka,
				compat_ulong_t __user *rc, void __user *frame,
				int usig)
{
	compat_ulong_t handler = ptr_to_compat(ka->sa.sa_handler);
	compat_ulong_t retcode;
	unsigned long spsr = PT_REGS_PSTATE(regs) & ~(PSR_f | PSR_AA32_E_BIT);
	int thumb;

	/* Check if the handler is written for ARM or Thumb */
	thumb = handler & 1;

	if (thumb)
		spsr |= PSR_AA32_T_BIT;
	else
		spsr &= ~PSR_AA32_T_BIT;

	/* The IT state must be cleared for both ARM and Thumb-2 */
	spsr &= ~PSR_AA32_IT_MASK;

	/* Restore the original endianness */
	spsr |= PSR_AA32_ENDSTATE;

	if (ka->sa.sa_flags & SA_RESTORER) {
		retcode = ptr_to_compat(ka->sa.sa_restorer);
	} else {
		/* Set up sigreturn pointer */
		unsigned int idx = thumb << 1;

		if (ka->sa.sa_flags & SA_SIGINFO)
			idx += 3;

		retcode = (unsigned long)current->mm->context.compat_sigpage +
			  (idx << 2) + thumb;
	}

	PT_REGS_X(regs, 0) = usig;
	PT_REGS_X(regs, 13) = ptr_to_compat(frame);
	PT_REGS_X(regs, 14) = retcode;
	PT_REGS_IP(regs) = handler & ~1UL;
	PT_REGS_PSTATE(regs) = spsr;
}

static int compat_setup_sigframe(struct compat_sigframe __user *sf,
				 struct pt_regs *regs, sigset_t *set)
{
	struct compat_sigcontext __user *mcontext = &sf->uc.uc_mcontext;
	struct compat_aux_sigframe __user *aux;
	unsigned long psr = pstate_to_compat_psr(PT_REGS_PSTATE(regs));
	struct faultinfo *fault = UPT_FAULTINFO(&regs->regs);
	int err = 0, i;

	for (i = 0; i < 13; i++)
		err |= put_user((u32)PT_REGS_X(regs, i), &mcontext->arm_r0 + i);
	err |= put_user((u32)PT_REGS_X(regs, 13), &mcontext->arm_sp);
	err |= put_user((u32)PT_REGS_X(regs, 14), &mcontext->arm_lr);
	err |= put_user((u32)PT_REGS_IP(regs), &mcontext->arm_pc);
	err |= put_user((u32)psr, &mcontext->arm_cpsr);

	err |= put_user((compat_ulong_t)0, &mcontext->trap_no);
	/* set the compat FSR WnR */
	err |= put_user(!!FAULT_WRITE(*fault) << FSR_WRITE_SHIFT,
			&mcontext->error_code);
	err |= put_user((u32)fault->cr2, &mcontext->fault_address);
	err |= put_user(set->sig[0], &mcontext->oldmask);

	err |= put_sigset_t(&sf->uc.uc_sigmask, set);

	aux = (struct compat_aux_sigframe __user *)sf->uc.uc_regspace;

	if (err == 0)
		err |= compat_preserve_vfp_context(regs, &aux->vfp);
	err |= put_user(0, &aux->end_magic);

	return err;
}

/*
 * 32-bit signal handling routines called from setup_signal_stack_si().
 */
static int aarch32_setup_rt_frame(unsigned long stack_top, int usig,
				 struct ksignal *ksig, sigset_t *set,
				 struct pt_regs *regs)
{
	struct compat_rt_sigframe __user *frame;
	int err = 0;

	frame = compat_get_sigframe(stack_top, sizeof(*frame));

	if (!frame)
		return 1;

	err |= copy_siginfo_to_user32(&frame->info, &ksig->info);

	err |= put_user(0, &frame->sig.uc.uc_flags);
	err |= put_user(0, &frame->sig.uc.uc_link);

	err |= __compat_save_altstack(&frame->sig.uc.uc_stack,
				      PT_REGS_X(regs, 13));

	err |= compat_setup_sigframe(&frame->sig, regs, set);

	if (err == 0) {
		compat_setup_return(regs, &ksig->ka, frame->sig.retcode, frame,
				    usig);
		PT_REGS_X(regs, 1) = (compat_ulong_t)(unsigned long)&frame->info;
		PT_REGS_X(regs, 2) = (compat_ulong_t)(unsigned long)&frame->sig.uc;
	}

	return err;
}

static int aarch32_setup_frame(unsigned long stack_top, int usig,
			      struct ksignal *ksig, sigset_t *set,
			      struct pt_regs *regs)
{
	struct compat_sigframe __user *frame;
	int err = 0;

	frame = compat_get_sigframe(stack_top, sizeof(*frame));

	if (!frame)
		return 1;

	err |= put_user(0x5ac3c35a, &frame->uc.uc_flags);

	err |= compat_setup_sigframe(frame, regs, set);
	if (err == 0)
		compat_setup_return(regs, &ksig->ka, frame->retcode, frame,
				    usig);

	return err;
}

int uml_arm64_compat_setup_signal_stack(unsigned long stack_top,
					struct ksignal *ksig,
					struct pt_regs *regs, sigset_t *mask)
{
	if (ksig->ka.sa.sa_flags & SA_SIGINFO)
		return aarch32_setup_rt_frame(stack_top, ksig->sig, ksig, mask,
					     regs);
	return aarch32_setup_frame(stack_top, ksig->sig, ksig, mask, regs);
}

/*
 * Compile-time assertions for siginfo_t offsets. Check NSIG* as well, as
 * changes likely come with new fields that should be added below.
 */
static_assert(NSIGILL	== 11);
static_assert(NSIGFPE	== 15);
static_assert(NSIGSEGV	== 10);
static_assert(NSIGBUS	== 5);
static_assert(NSIGTRAP	== 6);
static_assert(NSIGCHLD	== 6);
static_assert(NSIGSYS	== 2);
static_assert(sizeof(compat_siginfo_t) == 128);
static_assert(__alignof__(compat_siginfo_t) == 4);
static_assert(offsetof(compat_siginfo_t, si_signo)	== 0x00);
static_assert(offsetof(compat_siginfo_t, si_errno)	== 0x04);
static_assert(offsetof(compat_siginfo_t, si_code)	== 0x08);
static_assert(offsetof(compat_siginfo_t, si_pid)	== 0x0c);
static_assert(offsetof(compat_siginfo_t, si_uid)	== 0x10);
static_assert(offsetof(compat_siginfo_t, si_tid)	== 0x0c);
static_assert(offsetof(compat_siginfo_t, si_overrun)	== 0x10);
static_assert(offsetof(compat_siginfo_t, si_status)	== 0x14);
static_assert(offsetof(compat_siginfo_t, si_utime)	== 0x18);
static_assert(offsetof(compat_siginfo_t, si_stime)	== 0x1c);
static_assert(offsetof(compat_siginfo_t, si_value)	== 0x14);
static_assert(offsetof(compat_siginfo_t, si_int)	== 0x14);
static_assert(offsetof(compat_siginfo_t, si_ptr)	== 0x14);
static_assert(offsetof(compat_siginfo_t, si_addr)	== 0x0c);
static_assert(offsetof(compat_siginfo_t, si_addr_lsb)	== 0x10);
static_assert(offsetof(compat_siginfo_t, si_lower)	== 0x14);
static_assert(offsetof(compat_siginfo_t, si_upper)	== 0x18);
static_assert(offsetof(compat_siginfo_t, si_pkey)	== 0x14);
static_assert(offsetof(compat_siginfo_t, si_perf_data)	== 0x10);
static_assert(offsetof(compat_siginfo_t, si_perf_type)	== 0x14);
static_assert(offsetof(compat_siginfo_t, si_perf_flags)	== 0x18);
static_assert(offsetof(compat_siginfo_t, si_band)	== 0x0c);
static_assert(offsetof(compat_siginfo_t, si_fd)		== 0x10);
static_assert(offsetof(compat_siginfo_t, si_call_addr)	== 0x0c);
static_assert(offsetof(compat_siginfo_t, si_syscall)	== 0x10);
static_assert(offsetof(compat_siginfo_t, si_arch)	== 0x14);
