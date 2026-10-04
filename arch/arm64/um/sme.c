// SPDX-License-Identifier: GPL-2.0
/*
 * SME task state for Darwin guests.
 *
 * When the Darwin host implements SME for the run,
 * darwin_uml_guest_sme_vector_length() reports its streaming vector length
 * (SVL), the only one a task can have, and the kernel gives each task what
 * arch/arm64/kernel/fpsimd.c gives it on a CPU whose only supported SME
 * vector length is that SVL.  Otherwise every function here leaves the task
 * alone and the kernel behaves as one without SME.
 *
 * A task's PSTATE.SM and PSTATE.ZA are uml_pt_regs.svcr.  TPIDR2_EL0 and the
 * task's SME storage live in the SME registers of its bridge tail.  The
 * storage is allocated, zeroed, the first time an instruction or the kernel
 * needs it, and an SVCR with either bit set implies that it exists.  The
 * host loads and stores it around each entry, so the kernel may touch it
 * only while the task is out of the guest.
 */

#include <linux/init.h>
#include <linux/log2.h>
#include <linux/prctl.h>
#include <linux/regset.h>
#include <linux/sched.h>
#include <linux/sched/signal.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/sysctl.h>
#include <asm/elf.h>
#include <asm/processor.h>
#include <asm/sigcontext.h>
#include <uapi/asm/ptrace.h>
#include "sme.h"

unsigned int uml_arm64_sme_vl __ro_after_init;
bool uml_arm64_sme2 __ro_after_init;

#ifdef UML_HOST_DARWIN
extern unsigned long darwin_uml_guest_sme_vector_length(void);
#define sme_host_vector_length() darwin_uml_guest_sme_vector_length()
#define sme_host_hwcap2() darwin_uml_guest_hwcap2()
#else
#define sme_host_vector_length() 0UL
#define sme_host_hwcap2() 0UL
#endif

static int __init uml_arm64_sme_init(void)
{
	unsigned long vl = sme_host_vector_length();

	BUILD_BUG_ON(sizeof(elf_fpregset_t) != UML_ARM64_FP_REGISTERS_SIZE);
	BUILD_BUG_ON(sizeof(struct uml_arm64_sme_registers) != 24);
	if (!vl)
		return 0;
	/* An SME implementation's vector length is a power of two from 16 to
	 * 256 bytes. */
	if (WARN(!is_power_of_2(vl) || vl < 16 || vl > 256,
		 "Darwin: invalid SME vector length %lu\n", vl))
		return 0;
	uml_arm64_sme_vl = vl;
	uml_arm64_sme2 = sme_host_hwcap2() & HWCAP2_SME2;
	return 0;
}
early_initcall(uml_arm64_sme_init);

int uml_arm64_sme_alloc(struct task_struct *task)
{
	struct uml_arm64_sme_registers *sme = uml_arm64_sme_registers(task);
	void *state;

	if (sme->state)
		return 0;
	state = kzalloc(UML_ARM64_SME_STATE_SIZE(uml_arm64_sme_vl), GFP_KERNEL);
	if (!state)
		return -ENOMEM;
	sme->state = (unsigned long)state;
	sme->svl = uml_arm64_sme_vl;
	return 0;
}

static void sme_free(struct task_struct *task)
{
	struct uml_arm64_sme_registers *sme = uml_arm64_sme_registers(task);

	kfree(uml_arm64_sme_state(task));
	sme->state = 0;
	sme->svl = 0;
}

/*
 * Native task_smstop_sm(): leaving streaming mode zeroes every vector
 * register and sets FPSR as ResetSVEState() does.  Z and P become dead, so
 * the storage keeps whatever it held.
 */
void uml_arm64_task_smstop_sm(struct task_struct *task)
{
	elf_fpregset_t *fp = uml_arm64_fp_registers(task);

	if (!(*uml_arm64_svcr(task) & UML_ARM64_SVCR_SM))
		return;
	memset(fp->vregs, 0, sizeof(fp->vregs));
	fp->fpsr = 0x0800009f;
	*uml_arm64_svcr(task) &= ~UML_ARM64_SVCR_SM;
}

/*
 * A system call leaves streaming mode and keeps ZA, as native
 * fpsimd_syscall_enter() does, before a tracer's syscall-entry stop can
 * look at the task.
 */
void uml_arm64_sme_syscall_enter(void)
{
	uml_arm64_task_smstop_sm(current);
}

/*
 * DARWIN_UML_EVENT_SME_ACCESS: an instruction needs SME storage the task
 * does not have yet; native do_sme_acc() allocates it, or kills the task.
 * The host re-enters at the same instruction.
 */
int uml_arm64_sme_access(void)
{
	if (WARN_ON_ONCE(!uml_arm64_sme_vl))
		return -EINVAL;
	if (uml_arm64_sme_alloc(current)) {
		force_sig(SIGKILL);
		return -ENOMEM;
	}
	return 0;
}

/*
 * arch_dup_task_struct() copied the parent's tail; drop its storage pointer
 * before anything can fail and free the child.
 */
void uml_arm64_sme_dup_task(struct task_struct *dst)
{
	struct uml_arm64_sme_registers *sme = uml_arm64_sme_registers(dst);

	sme->state = 0;
	sme->svl = 0;
}

/*
 * copy_thread() for a user task, after it copied the parent's registers:
 * the child starts outside streaming mode with ZA off, as native
 * arch_dup_task_struct() leaves it.  A child with its own mm then inherits
 * TPIDR2 and a copy of live ZA and ZT0, as copy_thread_za() gives it,
 * because a lazily saved ZA may be dormant behind TPIDR2.  A child sharing
 * the mm must not inherit TPIDR2, whose save block is on another task's
 * stack.
 */
int uml_arm64_sme_copy_thread(struct task_struct *p, unsigned long clone_flags)
{
	struct uml_arm64_sme_registers *sme = uml_arm64_sme_registers(p);
	void *state;

	uml_arm64_sme_dup_task(p);
	if (!uml_arm64_sme_vl)
		return 0;
	uml_arm64_task_smstop_sm(p);
	*uml_arm64_svcr(p) &= ~UML_ARM64_SVCR_ZA;
	if (clone_flags & CLONE_VM) {
		sme->tpidr2 = 0;
		return 0;
	}
	if (!(*uml_arm64_svcr(current) & UML_ARM64_SVCR_ZA) ||
	    WARN_ON_ONCE(!uml_arm64_sme_state(current)))
		return 0;
	state = kmemdup(uml_arm64_sme_state(current),
			UML_ARM64_SME_STATE_SIZE(uml_arm64_sme_vl), GFP_KERNEL);
	if (!state)
		return -ENOMEM;
	sme->state = (unsigned long)state;
	sme->svl = uml_arm64_sme_vl;
	*uml_arm64_svcr(p) |= UML_ARM64_SVCR_ZA;
	return 0;
}

/*
 * exec, before flush_thread() clears the registers: native
 * fpsimd_flush_thread() frees the storage and resets the vector length,
 * which here is always the SVL; only the inherit flag survives.
 */
void uml_arm64_sme_flush_thread(void)
{
	if (uml_arm64_sme_vl)
		sme_free(current);
}

void arch_release_task_struct(struct task_struct *task)
{
	if (uml_arm64_sme_vl)
		sme_free(task);
}

/*
 * vec_set_vector_length() for a CPU with one supported length: every valid
 * length resolves to the SVL, as find_supported_vector_length() resolves
 * it, so the live length never changes and an exec-time length always
 * equals it.  What remains is the inherit flag.
 */
int uml_arm64_sme_set_vector_length(struct task_struct *task, unsigned long vl,
				    unsigned long flags)
{
	if (flags & ~(unsigned long)(PR_SME_VL_INHERIT | PR_SME_SET_VL_ONEXEC))
		return -EINVAL;
	if (!sve_vl_valid(vl))
		return -EINVAL;
	task->thread.arch.sme_vl_inherit = !!(flags & PR_SME_VL_INHERIT);
	return 0;
}

static int sme_prctl_status(void)
{
	int status = uml_arm64_sme_vl;

	if (current->thread.arch.sme_vl_inherit)
		status |= PR_SME_VL_INHERIT;
	return status;
}

/* PR_SME_SET_VL */
int uml_arm64_sme_set_current_vl(unsigned long arg)
{
	unsigned long vl = arg & PR_SME_VL_LEN_MASK;
	int error;

	if (!uml_arm64_sme_vl)
		return -EINVAL;
	error = uml_arm64_sme_set_vector_length(current, vl, arg & ~vl);
	return error ?: sme_prctl_status();
}

/* PR_SME_GET_VL */
int uml_arm64_sme_get_current_vl(void)
{
	return uml_arm64_sme_vl ? sme_prctl_status() : -EINVAL;
}

#ifdef CONFIG_SYSCTL
/* /proc/sys/abi/sme_default_vector_length reads the SVL and accepts, with
 * no effect, any valid length or -1, which natively select the SVL too. */
static int sme_proc_do_default_vl(const struct ctl_table *table, int write,
				  void *buffer, size_t *lenp, loff_t *ppos)
{
	int vl = uml_arm64_sme_vl;
	struct ctl_table value = {
		.data = &vl,
		.maxlen = sizeof(vl),
	};
	int error = proc_dointvec(&value, write, buffer, lenp, ppos);

	if (error || !write || vl == -1)
		return error;
	return sve_vl_valid(vl) ? 0 : -EINVAL;
}

static const struct ctl_table sme_default_vl_table[] = {
	{
		.procname = "sme_default_vector_length",
		.mode = 0644,
		.proc_handler = sme_proc_do_default_vl,
	},
};

static int __init sme_sysctl_init(void)
{
	if (uml_arm64_sme_vl && !register_sysctl("abi", sme_default_vl_table))
		return -EINVAL;
	return 0;
}
core_initcall(sme_sysctl_init);
#endif

/*
 * Regsets (native ptrace.c).  There is no NT_ARM_SVE: without non-streaming
 * SVE the streaming registers are NT_ARM_SSVE, present while SM is set.
 */

/* NT_ARM_TLS: TPIDR_EL0, then TPIDR2_EL0. */
int uml_arm64_tls_get(struct task_struct *target,
		      const struct user_regset *regset, struct membuf to)
{
	membuf_store(&to, target->thread.arch.tpidr_el0);
	return membuf_store(&to, uml_arm64_sme_registers(target)->tpidr2);
}

int uml_arm64_tls_set(struct task_struct *target,
		      const struct user_regset *regset, unsigned int pos,
		      unsigned int count, const void *kbuf,
		      const void __user *ubuf)
{
	unsigned long tls[2] = {
		target->thread.arch.tpidr_el0,
		uml_arm64_sme_registers(target)->tpidr2,
	};
	int error;

	error = user_regset_copyin(&pos, &count, &kbuf, &ubuf, tls, 0,
				   sizeof(tls));
	if (error)
		return error;
	target->thread.arch.tpidr_el0 = tls[0];
	uml_arm64_sme_registers(target)->tpidr2 = tls[1];
	return 0;
}

static unsigned int sme_vq(void)
{
	return sve_vq_from_vl(uml_arm64_sme_vl);
}

/* NT_ARM_SSVE (native sve_get_common() for ARM64_VEC_SME). */
int uml_arm64_ssve_get(struct task_struct *target,
		       const struct user_regset *regset, struct membuf to)
{
	const elf_fpregset_t *fp = uml_arm64_fp_registers(target);
	const u8 *state = uml_arm64_sme_state(target);
	unsigned int vl = uml_arm64_sme_vl;
	unsigned int vq = sme_vq();
	bool active = *uml_arm64_svcr(target) & UML_ARM64_SVCR_SM;
	struct user_sve_header header = {
		.vl = vl,
		.max_vl = vl,
		.flags = active ? SVE_PT_REGS_SVE : SVE_PT_REGS_FPSIMD,
		.max_size = SVE_PT_SIZE(vq, SVE_PT_REGS_SVE),
	};
	int index;

	if (target->thread.arch.sme_vl_inherit)
		header.flags |= SVE_PT_VL_INHERIT;
	header.size = active ? SVE_PT_SIZE(vq, header.flags) : sizeof(header);
	membuf_write(&to, &header, sizeof(header));
	if (!active)
		return to.left;
	/* Z with the FP registers' low 16 bytes, P, and a zero FFR. */
	for (index = 0; index < 32; index++) {
		membuf_write(&to, &fp->vregs[index], sizeof(fp->vregs[index]));
		membuf_write(&to, state + UML_ARM64_SME_Z_OFFSET(vl, index) +
			     sizeof(fp->vregs[index]),
			     vl - sizeof(fp->vregs[index]));
	}
	membuf_write(&to, state + UML_ARM64_SME_P_OFFSET(vl, 0), 2 * vl);
	membuf_zero(&to, SVE_PT_SVE_FPSR_OFFSET(vq) -
		    SVE_PT_SVE_FFR_OFFSET(vq));
	membuf_write(&to, &fp->fpsr, sizeof(fp->fpsr));
	membuf_write(&to, &fp->fpcr, sizeof(fp->fpcr));
	return membuf_zero(&to, ALIGN(header.size, SVE_VQ_BYTES) -
			   (SVE_PT_SVE_FPCR_OFFSET(vq) + SVE_PT_SVE_FPCR_SIZE));
}

/*
 * Native sve_set_common() for ARM64_VEC_SME: the task enters streaming mode
 * with zeroed Z, P, V, FPSR and FPCR, then takes what the tracer supplies;
 * ZA is kept.
 */
int uml_arm64_ssve_set(struct task_struct *target,
		       const struct user_regset *regset, unsigned int pos,
		       unsigned int count, const void *kbuf,
		       const void __user *ubuf)
{
	elf_fpregset_t *fp = uml_arm64_fp_registers(target);
	unsigned int vl = uml_arm64_sme_vl;
	unsigned int vq = sme_vq();
	struct user_sve_header header;
	u8 *state;
	int index;
	int error;

	if (count < sizeof(header))
		return -EINVAL;
	error = user_regset_copyin(&pos, &count, &kbuf, &ubuf, &header, 0,
				   sizeof(header));
	if (error)
		return error;
	/* Streaming registers exist only in SVE format. */
	if ((header.flags & SVE_PT_REGS_MASK) == SVE_PT_REGS_FPSIMD)
		return -EINVAL;
	error = uml_arm64_sme_set_vector_length(target, header.vl,
		((unsigned long)header.flags & ~SVE_PT_REGS_MASK) << 16);
	if (error)
		return error;
	error = uml_arm64_sme_alloc(target);
	if (error)
		return error;
	state = uml_arm64_sme_state(target);
	memset(state, 0, UML_ARM64_SME_ZA_OFFSET(vl, 0));
	*uml_arm64_svcr(target) |= UML_ARM64_SVCR_SM;
	memset(fp, 0, sizeof(*fp));
	if (count && vq != sve_vq_from_vl(header.vl))
		return -EIO;
	error = user_regset_copyin(&pos, &count, &kbuf, &ubuf, state,
				   SVE_PT_SVE_OFFSET, SVE_PT_SVE_FFR_OFFSET(vq));
	if (!error) {
		user_regset_copyin_ignore(&pos, &count, &kbuf, &ubuf,
					  SVE_PT_SVE_FFR_OFFSET(vq),
					  SVE_PT_SVE_FPSR_OFFSET(vq));
		error = user_regset_copyin(&pos, &count, &kbuf, &ubuf,
					   &fp->fpsr, SVE_PT_SVE_FPSR_OFFSET(vq),
					   SVE_PT_SVE_FPCR_OFFSET(vq) +
					   SVE_PT_SVE_FPCR_SIZE);
	}
	/* The FP registers own V, the low 16 bytes of each Z. */
	for (index = 0; index < 32; index++)
		memcpy(&fp->vregs[index],
		       state + UML_ARM64_SME_Z_OFFSET(vl, index),
		       sizeof(fp->vregs[index]));
	return error;
}

/* NT_ARM_ZA (native za_get()). */
int uml_arm64_za_get(struct task_struct *target,
		     const struct user_regset *regset, struct membuf to)
{
	unsigned int vl = uml_arm64_sme_vl;
	unsigned int vq = sme_vq();
	bool active = *uml_arm64_svcr(target) & UML_ARM64_SVCR_ZA;
	struct user_za_header header = {
		.vl = vl,
		.max_vl = vl,
		.max_size = ZA_PT_SIZE(vq),
		.size = active ? ZA_PT_SIZE(vq) : ZA_PT_ZA_OFFSET,
	};

	if (target->thread.arch.sme_vl_inherit)
		header.flags |= ZA_PT_VL_INHERIT;
	membuf_write(&to, &header, sizeof(header));
	if (active)
		membuf_write(&to, uml_arm64_sme_state(target) +
			     UML_ARM64_SME_ZA_OFFSET(vl, 0), ZA_PT_ZA_SIZE(vq));
	return membuf_zero(&to, ALIGN(header.size, SVE_VQ_BYTES) - header.size);
}

/* ZA and ZT0 become zero whenever PSTATE.ZA turns on. */
static void sme_zero_za(u8 *state)
{
	unsigned int vl = uml_arm64_sme_vl;

	memset(state + UML_ARM64_SME_ZA_OFFSET(vl, 0), 0,
	       UML_ARM64_SME_STATE_SIZE(vl) - UML_ARM64_SME_ZA_OFFSET(vl, 0));
}

/* NT_ARM_ZA (native za_set()): no data turns ZA off. */
int uml_arm64_za_set(struct task_struct *target,
		     const struct user_regset *regset, unsigned int pos,
		     unsigned int count, const void *kbuf,
		     const void __user *ubuf)
{
	unsigned int vl = uml_arm64_sme_vl;
	unsigned int vq = sme_vq();
	struct user_za_header header;
	int error;

	if (count < sizeof(header))
		return -EINVAL;
	error = user_regset_copyin(&pos, &count, &kbuf, &ubuf, &header, 0,
				   sizeof(header));
	if (error)
		return error;
	error = uml_arm64_sme_set_vector_length(target, header.vl,
		(unsigned long)header.flags << 16);
	if (error)
		return error;
	error = uml_arm64_sme_alloc(target);
	if (error)
		return error;
	if (!(*uml_arm64_svcr(target) & UML_ARM64_SVCR_ZA))
		sme_zero_za(uml_arm64_sme_state(target));
	if (!count) {
		*uml_arm64_svcr(target) &= ~UML_ARM64_SVCR_ZA;
		return 0;
	}
	if (vq != sve_vq_from_vl(header.vl))
		return -EIO;
	error = user_regset_copyin(&pos, &count, &kbuf, &ubuf,
				   uml_arm64_sme_state(target) +
				   UML_ARM64_SME_ZA_OFFSET(vl, 0),
				   ZA_PT_ZA_OFFSET, ZA_PT_SIZE(vq));
	if (!error)
		*uml_arm64_svcr(target) |= UML_ARM64_SVCR_ZA;
	return error;
}

/* NT_ARM_ZT, with SME2: ZT0, which reads as zero while ZA is off. */
int uml_arm64_zt_get(struct task_struct *target,
		     const struct user_regset *regset, struct membuf to)
{
	if (!uml_arm64_sme2)
		return -EINVAL;
	if (*uml_arm64_svcr(target) & UML_ARM64_SVCR_ZA)
		return membuf_write(&to, uml_arm64_sme_state(target) +
				    UML_ARM64_SME_ZT0_OFFSET(uml_arm64_sme_vl),
				    ZT_SIG_REG_BYTES);
	return membuf_zero(&to, ZT_SIG_REG_BYTES);
}

/* Writing ZT0 turns ZA on, zeroing ZA if it was off. */
int uml_arm64_zt_set(struct task_struct *target,
		     const struct user_regset *regset, unsigned int pos,
		     unsigned int count, const void *kbuf,
		     const void __user *ubuf)
{
	int error;

	if (!uml_arm64_sme2)
		return -EINVAL;
	error = uml_arm64_sme_alloc(target);
	if (error)
		return error;
	if (!(*uml_arm64_svcr(target) & UML_ARM64_SVCR_ZA))
		sme_zero_za(uml_arm64_sme_state(target));
	error = user_regset_copyin(&pos, &count, &kbuf, &ubuf,
				   uml_arm64_sme_state(target) +
				   UML_ARM64_SME_ZT0_OFFSET(uml_arm64_sme_vl),
				   0, ZT_SIG_REG_BYTES);
	if (!error)
		*uml_arm64_svcr(target) |= UML_ARM64_SVCR_ZA;
	return error;
}
