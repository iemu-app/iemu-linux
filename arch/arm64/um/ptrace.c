// SPDX-License-Identifier: GPL-2.0

#include <linux/bits.h>
#include <linux/compat.h>
#include <linux/elf.h>
#include <linux/log2.h>
#include <linux/prctl.h>
#include <linux/regset.h>
#include <linux/sched.h>
#include <linux/uaccess.h>
#include <asm/ptrace.h>
#include <asm/user.h>
#include <uapi/asm/ptrace.h>
#ifdef CONFIG_UML_ARM64_SME
#include <asm/sigcontext.h>
#endif
#include "sme.h"

/* Native arm64's third and, here, fourth regsets, after the two
 * asm/ptrace.h names. */
enum {
	REGSET_TLS = REGSET_FP + 1,
	REGSET_SYSTEM_CALL,
#ifndef CONFIG_UML_X86_64_USERSPACE_ONLY
	REGSET_PAC_MASK,
	REGSET_PAC_ENABLED_KEYS,
#endif
#ifdef CONFIG_UML_ARM64_TAGGED_ADDR_ABI
	REGSET_TAGGED_ADDR_CTRL,
#endif
	REGSET_BASE_COUNT,
};

static int register_index(int regno)
{
	if (regno < 0 || regno >= UM_FRAME_SIZE ||
	    (regno & (sizeof(unsigned long) - 1)))
		return -EINVAL;
	return regno / sizeof(unsigned long);
}

unsigned long getreg(struct task_struct *child, int regno)
{
	int index = register_index(regno);

	if (index < 0)
		return 0;
	return child->thread.regs.regs.gp[index];
}

/*
 * Native arm64 clears these bits from a PSTATE that a signal frame or a tracer
 * supplies (SPSR_EL1_AARCH64_RES0_BITS).  SS is not the task's either:
 * begin_guest_step() sets it for the one entry that PTRACE_SINGLESTEP asks
 * for, and the engine steps on it whenever it is set.
 */
#define UML_ARM64_PSTATE_RES0 \
	(GENMASK_ULL(63, 32) | GENMASK_ULL(27, 26) | GENMASK_ULL(23, 22) | \
	 GENMASK_ULL(20, 13) | BIT_ULL(5))
#define UML_ARM64_PSTATE_SS		BIT_ULL(21)
#define UML_ARM64_PSTATE_NZCV		GENMASK_ULL(31, 28)
/* EL0t in AArch64 state has M[4:0] zero, and EL0 cannot mask D, A, I or F. */
#define UML_ARM64_PSTATE_MODE_DAIF	(GENMASK_ULL(9, 6) | GENMASK_ULL(4, 0))

/*
 * Keep the bits of a user-supplied PSTATE that userspace owns: NZCV, TCO, DIT,
 * SSBS and BTYPE.  A mode or DAIF bit makes it invalid; like native
 * valid_user_regs(), reduce it to NZCV and report that, so rt_sigreturn raises
 * SIGSEGV and a tracer's register write fails with -EINVAL.
 */
bool uml_arm64_valid_user_pstate(struct task_struct *task,
				 unsigned long *pstate)
{
#ifdef CONFIG_UML_ARM64_AARCH32
	/* The task's ABI, not the value, decides: a tracer cannot switch
	 * the execution state. */
	if (test_tsk_thread_flag(task, TIF_32BIT))
		return uml_arm64_valid_compat_pstate(pstate);
#endif
	*pstate &= ~(UML_ARM64_PSTATE_RES0 | UML_ARM64_PSTATE_SS);
	if (!(*pstate & UML_ARM64_PSTATE_MODE_DAIF))
		return true;
	*pstate &= UML_ARM64_PSTATE_NZCV;
	return false;
}

int putreg(struct task_struct *child, int regno, unsigned long value)
{
	int index = register_index(regno);

	if (index < 0)
		return index;
	if (index == HOST_PSTATE && !uml_arm64_valid_user_pstate(child, &value))
		return -EINVAL;
	child->thread.regs.regs.gp[index] = value;
	return 0;
}

int peek_user(struct task_struct *child, long addr, long data)
{
	unsigned long value;

	if (register_index(addr) < 0)
		return -EIO;
	value = getreg(child, addr);
	return put_user(value, (unsigned long __user *)data);
}

int poke_user(struct task_struct *child, long addr, long data)
{
	if (register_index(addr) < 0)
		return -EIO;
	return putreg(child, addr, data);
}

long subarch_ptrace(struct task_struct *child, long request,
		    unsigned long addr, unsigned long data)
{
	return -EIO;
}

static int genregs_get(struct task_struct *target,
		       const struct user_regset *regset, struct membuf to)
{
	membuf_write(&to, target->thread.regs.regs.gp,
		     sizeof(struct user_regs_struct));
	return 0;
}

static int genregs_set(struct task_struct *target,
		       const struct user_regset *regset,
		       unsigned int pos, unsigned int count,
		       const void *kbuf, const void __user *ubuf)
{
	unsigned long regs[sizeof(struct user_regs_struct) /
			   sizeof(unsigned long)];
	int ret;

	memcpy(regs, target->thread.regs.regs.gp, sizeof(regs));
	ret = user_regset_copyin(&pos, &count, &kbuf, &ubuf, regs, 0,
				 sizeof(regs));
	if (ret)
		return ret;
	if (!uml_arm64_valid_user_pstate(target, &regs[HOST_PSTATE]))
		return -EINVAL;
	memcpy(target->thread.regs.regs.gp, regs, sizeof(regs));
	return 0;
}

/* The FPSIMD registers only: the SME registers after them in the task's
 * tail are not the tracer's to read or write. */
static int fpregs_get(struct task_struct *target,
		      const struct user_regset *regset, struct membuf to)
{
	membuf_write(&to, target->thread.regs.regs.fp, sizeof(elf_fpregset_t));
	return 0;
}

static int fpregs_set(struct task_struct *target,
		      const struct user_regset *regset,
		      unsigned int pos, unsigned int count,
		      const void *kbuf, const void __user *ubuf)
{
	return user_regset_copyin(&pos, &count, &kbuf, &ubuf,
		target->thread.regs.regs.fp, 0, sizeof(elf_fpregset_t));
}

/* NT_ARM_TLS, as native: TPIDR_EL0, then TPIDR2_EL0, which reads as zero
 * and ignores writes while the virtual CPU has no SME. */
static int tls_get(struct task_struct *target,
		   const struct user_regset *regset, struct membuf to)
{
	membuf_store(&to, target->thread.arch.tpidr_el0);
	if (uml_arm64_sme_vl)
		return membuf_store(&to,
				    uml_arm64_sme_registers(target)->tpidr2);
	return membuf_zero(&to, sizeof(u64));
}

static int tls_set(struct task_struct *target,
		   const struct user_regset *regset, unsigned int pos,
		   unsigned int count, const void *kbuf,
		   const void __user *ubuf)
{
	unsigned long tls[2] = { target->thread.arch.tpidr_el0 };
	int error;

	if (uml_arm64_sme_vl)
		tls[1] = uml_arm64_sme_registers(target)->tpidr2;
	error = user_regset_copyin(&pos, &count, &kbuf, &ubuf, tls, 0,
				   sizeof(tls));
	if (error)
		return error;
	target->thread.arch.tpidr_el0 = tls[0];
	if (uml_arm64_sme_vl)
		uml_arm64_sme_registers(target)->tpidr2 = tls[1];
	return 0;
}

/* NT_ARM_SYSTEM_CALL, as native: the number of the system call the task is
 * in, which a tracer changes at an entry stop to run another call, or to -1
 * to skip it and leave x0 as it stands. */
int uml_arm64_system_call_get(struct task_struct *target,
			      const struct user_regset *regset,
			      struct membuf to)
{
	return membuf_store(&to, (int)PT_REGS_SYSCALL_NR(task_pt_regs(target)));
}

int uml_arm64_system_call_set(struct task_struct *target,
			      const struct user_regset *regset,
			      unsigned int pos, unsigned int count,
			      const void *kbuf, const void __user *ubuf)
{
	int syscallno = PT_REGS_SYSCALL_NR(task_pt_regs(target));
	int error;

	error = user_regset_copyin(&pos, &count, &kbuf, &ubuf, &syscallno, 0,
				   -1);
	if (error)
		return error;
	PT_REGS_SYSCALL_NR(task_pt_regs(target)) = syscallno;
	return 0;
}

#ifdef CONFIG_UML_ARM64_TAGGED_ADDR_ABI
/* NT_ARM_TAGGED_ADDR_CTRL, as native arm64 on a CPU without MTE. */
static int tagged_addr_ctrl_get(struct task_struct *target,
				const struct user_regset *regset,
				struct membuf to)
{
	long ctrl = get_tagged_addr_ctrl(target);

	if (WARN_ON_ONCE(IS_ERR_VALUE(ctrl)))
		return ctrl;
	return membuf_write(&to, &ctrl, sizeof(ctrl));
}

static int tagged_addr_ctrl_set(struct task_struct *target,
				const struct user_regset *regset,
				unsigned int pos, unsigned int count,
				const void *kbuf, const void __user *ubuf)
{
	long ctrl = get_tagged_addr_ctrl(target);
	int ret;

	if (WARN_ON_ONCE(IS_ERR_VALUE(ctrl)))
		return ctrl;
	ret = user_regset_copyin(&pos, &count, &kbuf, &ubuf, &ctrl, 0, -1);
	if (ret)
		return ret;
	return set_tagged_addr_ctrl(target, ctrl);
}
#endif

#ifndef CONFIG_UML_X86_64_USERSPACE_ONLY
extern unsigned long darwin_uml_guest_top_byte_ignore(void);

static int pac_mask_get(struct task_struct *target,
			const struct user_regset *regset, struct membuf to)
{
	const u64 high = GENMASK_ULL(63, 56);
	const u64 low = GENMASK_ULL(54, ilog2(UML_DARWIN_GUEST_ADDRESS_LIMIT));
	struct user_pac_mask masks = {
		.data_mask = low,
		.insn_mask = high | low,
	};

	/* Bit 55 selects the address range. Only data accesses can ignore
	 * the top byte, which then contains a tag rather than PAC bits. */
	if (!darwin_uml_guest_top_byte_ignore())
		masks.data_mask |= high;
	return membuf_write(&to, &masks, sizeof(masks));
}

static int pac_enabled_keys_get(struct task_struct *target,
				const struct user_regset *regset,
				struct membuf to)
{
	return membuf_store(&to, 0UL);
}

static int pac_enabled_keys_set(struct task_struct *target,
				const struct user_regset *regset,
				unsigned int pos, unsigned int count,
				const void *kbuf, const void __user *ubuf)
{
	unsigned long enabled = 0;
	int ret = user_regset_copyin(&pos, &count, &kbuf, &ubuf, &enabled,
				    0, sizeof(enabled));

	if (ret)
		return ret;
	return uml_arm64_pac_set_enabled_keys(target, 0, enabled);
}
#endif

static const struct user_regset uml_arm64_regsets[] = {
	[REGSET_GENERAL] = {
		USER_REGSET_NOTE_TYPE(PRSTATUS),
		.n = sizeof(struct user_regs_struct) / sizeof(unsigned long),
		.size = sizeof(unsigned long),
		.align = sizeof(unsigned long),
		.regset_get = genregs_get,
		.set = genregs_set,
	},
	[REGSET_FP] = {
		USER_REGSET_NOTE_TYPE(PRFPREG),
		.n = sizeof(elf_fpregset_t) / sizeof(unsigned long),
		.size = sizeof(unsigned long),
		.align = sizeof(unsigned long),
		.regset_get = fpregs_get,
		.set = fpregs_set,
	},
	[REGSET_TLS] = {
		USER_REGSET_NOTE_TYPE(ARM_TLS),
		.n = 2,
		.size = sizeof(void *),
		.align = sizeof(void *),
		.regset_get = tls_get,
		.set = tls_set,
	},
	[REGSET_SYSTEM_CALL] = {
		USER_REGSET_NOTE_TYPE(ARM_SYSTEM_CALL),
		.n = 1,
		.size = sizeof(int),
		.align = sizeof(int),
		.regset_get = uml_arm64_system_call_get,
		.set = uml_arm64_system_call_set,
	},
#ifndef CONFIG_UML_X86_64_USERSPACE_ONLY
	[REGSET_PAC_MASK] = {
		USER_REGSET_NOTE_TYPE(ARM_PAC_MASK),
		.n = sizeof(struct user_pac_mask) / sizeof(u64),
		.size = sizeof(u64),
		.align = sizeof(u64),
		.regset_get = pac_mask_get,
	},
	[REGSET_PAC_ENABLED_KEYS] = {
		USER_REGSET_NOTE_TYPE(ARM_PAC_ENABLED_KEYS),
		.n = 1,
		.size = sizeof(unsigned long),
		.align = sizeof(unsigned long),
		.regset_get = pac_enabled_keys_get,
		.set = pac_enabled_keys_set,
	},
#endif
#ifdef CONFIG_UML_ARM64_TAGGED_ADDR_ABI
	[REGSET_TAGGED_ADDR_CTRL] = {
		USER_REGSET_NOTE_TYPE(ARM_TAGGED_ADDR_CTRL),
		.n = 1,
		.size = sizeof(long),
		.align = sizeof(long),
		.regset_get = tagged_addr_ctrl_get,
		.set = tagged_addr_ctrl_set,
	},
#endif
#ifdef CONFIG_UML_ARM64_SME
	/* Only the SME view below has these, as native arm64 with SME. */
	{
		USER_REGSET_NOTE_TYPE(ARM_SSVE),
		.n = DIV_ROUND_UP(SVE_PT_SIZE(UML_ARM64_SME_VQ_MAX,
					      SVE_PT_REGS_SVE), SVE_VQ_BYTES),
		.size = SVE_VQ_BYTES,
		.align = SVE_VQ_BYTES,
		.regset_get = uml_arm64_ssve_get,
		.set = uml_arm64_ssve_set,
	},
	{
		USER_REGSET_NOTE_TYPE(ARM_ZA),
		/* ZA is one variably sized register, reported in SVE_VQ_BYTES
		 * units as the regset core requires. */
		.n = DIV_ROUND_UP(ZA_PT_SIZE(UML_ARM64_SME_VQ_MAX),
				  SVE_VQ_BYTES),
		.size = SVE_VQ_BYTES,
		.align = SVE_VQ_BYTES,
		.regset_get = uml_arm64_za_get,
		.set = uml_arm64_za_set,
	},
	{
		USER_REGSET_NOTE_TYPE(ARM_ZT),
		.n = 1,
		.size = ZT_SIG_REG_BYTES,
		.align = sizeof(u64),
		.regset_get = uml_arm64_zt_get,
		.set = uml_arm64_zt_set,
	},
#endif
};

static const struct user_regset_view uml_arm64_view = {
	.name = "aarch64",
	.e_machine = EM_AARCH64,
	.regsets = uml_arm64_regsets,
	.n = REGSET_BASE_COUNT,
};

#ifdef CONFIG_UML_ARM64_SME
static const struct user_regset_view uml_arm64_sme_view = {
	.name = "aarch64",
	.e_machine = EM_AARCH64,
	.regsets = uml_arm64_regsets,
	.n = ARRAY_SIZE(uml_arm64_regsets),
};
#endif

const struct user_regset_view *
task_user_regset_view(struct task_struct *task)
{
#ifdef CONFIG_UML_ARM64_AARCH32
	if (test_tsk_thread_flag(task, TIF_32BIT) || is_compat_task())
		return uml_arm64_aarch32_regset_view(task);
#endif
#ifdef CONFIG_UML_ARM64_SME
	if (uml_arm64_sme_vl)
		return &uml_arm64_sme_view;
#endif
	return &uml_arm64_view;
}
