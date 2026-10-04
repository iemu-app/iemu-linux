// SPDX-License-Identifier: GPL-2.0
/*
 * SME records of Darwin guest signal frames (see sme.c).
 */

#include <linux/errno.h>
#include <linux/init.h>
#include <linux/kernel.h>
#include <linux/sched.h>
#include <linux/signal.h>
#include <linux/sizes.h>
#include <linux/string.h>
#include <linux/uaccess.h>
#include <asm/elf.h>
#include <asm/ptrace.h>
#include <asm/sigcontext.h>
#include "signal_frame.h"
#include "sme.h"

/*
 * When the host implements SME, a signal frame takes native arm64's layout
 * (arch/arm64/kernel/signal.c): records after fpsimd_context, which fill
 * __reserved and continue behind an extra_context, then a terminator.  An
 * SME frame holds sve_context, with the streaming registers while SM is set
 * (there is no non-streaming SVE, so its VL is 0 otherwise), tpidr2_context,
 * za_context, with ZA while it is live, and, with SME2, zt_context while ZA
 * is live.  Like the FPSIMD-only frame it carries no esr_context.
 */
struct sme_sigframe_layout {
	unsigned long size;
	unsigned long limit;
	unsigned long sve_offset;
	unsigned long tpidr2_offset;
	unsigned long za_offset;
	unsigned long zt_offset;
	unsigned long extra_offset;
	unsigned long end_offset;
};

#define SME_TERMINATOR_SIZE round_up(sizeof(struct _aarch64_ctx), 16)
#define SME_EXTRA_CONTEXT_SIZE round_up(sizeof(struct extra_context), 16)
/* Native SIGFRAME_MAXSZ, the parser's bound on a frame. */
#define SME_SIGFRAME_MAXSZ SZ_256K

static void sme_init_layout(struct sme_sigframe_layout *user)
{
	memset(user, 0, sizeof(*user));
	user->size = offsetof(struct uml_arm64_rt_sigframe,
			      uc.uc_mcontext.__reserved);
	user->limit = user->size +
		sizeof(((struct sigcontext *)NULL)->__reserved) -
		SME_TERMINATOR_SIZE - SME_EXTRA_CONTEXT_SIZE;
}

static unsigned long sme_sigframe_size(const struct sme_sigframe_layout *user)
{
	return round_up(max_t(unsigned long, user->size,
			      sizeof(struct uml_arm64_rt_sigframe)), 16);
}

static int __sme_sigframe_alloc(struct sme_sigframe_layout *user,
				unsigned long *offset, size_t size, bool extend)
{
	size_t padded_size = round_up(size, 16);

	if (padded_size > user->limit - user->size && !user->extra_offset &&
	    extend) {
		int error;

		user->limit += SME_EXTRA_CONTEXT_SIZE;
		error = __sme_sigframe_alloc(user, &user->extra_offset,
					     sizeof(struct extra_context), false);
		if (error) {
			user->limit -= SME_EXTRA_CONTEXT_SIZE;
			return error;
		}
		/* The terminator of __reserved, then the extra space. */
		user->size += SME_TERMINATOR_SIZE;
		user->limit = SME_SIGFRAME_MAXSZ - SME_TERMINATOR_SIZE;
	}
	if (padded_size > user->limit - user->size)
		return -ENOMEM;
	*offset = user->size;
	user->size += padded_size;
	return 0;
}

static int sme_sigframe_alloc(struct sme_sigframe_layout *user,
			      unsigned long *offset, size_t size)
{
	return __sme_sigframe_alloc(user, offset, size, true);
}

/*
 * The layout of a frame for the current task, or with add_all the largest
 * one any task can need (native setup_sigframe_layout(); unlike native,
 * add_all includes ZA's data, so AT_MINSIGSTKSZ covers a frame with ZA
 * live).
 */
static int sme_setup_layout(struct sme_sigframe_layout *user, bool add_all)
{
	unsigned long svcr = add_all ? 0 : *uml_arm64_svcr(current);
	unsigned int vq = sve_vq_from_vl(uml_arm64_sme_vl);
	unsigned long fpsimd_offset;
	int error;

	error = sme_sigframe_alloc(user, &fpsimd_offset,
				   sizeof(struct fpsimd_context));
	if (!error)
		error = sme_sigframe_alloc(user, &user->sve_offset,
			SVE_SIG_CONTEXT_SIZE(add_all ||
				(svcr & UML_ARM64_SVCR_SM) ? vq : 0));
	if (!error)
		error = sme_sigframe_alloc(user, &user->tpidr2_offset,
					   sizeof(struct tpidr2_context));
	if (!error)
		error = sme_sigframe_alloc(user, &user->za_offset,
			ZA_SIG_CONTEXT_SIZE(add_all ||
				(svcr & UML_ARM64_SVCR_ZA) ? vq : 0));
	if (!error && uml_arm64_sme2 &&
	    (add_all || (svcr & UML_ARM64_SVCR_ZA)))
		error = sme_sigframe_alloc(user, &user->zt_offset,
					   ZT_SIG_CONTEXT_SIZE(1));
	if (error)
		return error;
	/* The terminator, and no allocation after it. */
	user->limit += SME_TERMINATOR_SIZE;
	error = sme_sigframe_alloc(user, &user->end_offset,
				   sizeof(struct _aarch64_ctx));
	user->limit = user->size;
	return error;
}

/* Native signal_minsigstksz, the auxiliary vector's AT_MINSIGSTKSZ. */
unsigned long uml_arm64_minsigstksz __ro_after_init;

static int __init uml_arm64_minsigstksz_setup(void)
{
	struct sme_sigframe_layout user;

	if (!uml_arm64_sme_vl)
		return 0;
	sme_init_layout(&user);
	if (WARN_ON(sme_setup_layout(&user, true)))
		return 0;
	uml_arm64_minsigstksz = sme_sigframe_size(&user) +
		round_up(sizeof(struct uml_arm64_frame_record), 16) +
		16; /* the frame record's alignment */
	return 0;
}
arch_initcall(uml_arm64_minsigstksz_setup);

/* A record's head; its size is padded to 16 bytes, as native's is. */
static int sme_put_head(struct _aarch64_ctx __user *head, u32 magic, u32 size)
{
	return put_user(magic, &head->magic) |
		put_user(round_up(size, 16), &head->size);
}

/*
 * The streaming Z and P registers in native sve_context layout, which is the
 * storage's.  The FP registers own the low 16 bytes of each Z.  FFR does not
 * exist in streaming mode without FA64 and reads as zero, as native
 * sve_save_state() stores it.
 */
static int sme_save_streaming(char __user *data, const elf_fpregset_t *fp,
			      const u8 *state)
{
	unsigned int vl = uml_arm64_sme_vl;
	int index;

	if (copy_to_user(data, state, UML_ARM64_SME_ZA_OFFSET(vl, 0)))
		return -EFAULT;
	for (index = 0; index < 32; index++)
		if (copy_to_user(data + UML_ARM64_SME_Z_OFFSET(vl, index),
				 &fp->vregs[index], sizeof(fp->vregs[index])))
			return -EFAULT;
	return clear_user(data + UML_ARM64_SME_ZA_OFFSET(vl, 0), vl / 8) ?
		-EFAULT : 0;
}

static int sme_save_records(const struct sme_sigframe_layout *user,
			    struct uml_arm64_rt_sigframe __user *frame,
			    struct pt_regs *regs)
{
	char __user *base = (char __user *)frame;
	const elf_fpregset_t *fp = (const void *)regs->regs.fp;
	const u8 *state = uml_arm64_sme_state(current);
	unsigned long svcr = *uml_arm64_svcr(current);
	unsigned int vl = uml_arm64_sme_vl;
	unsigned int vq = sve_vq_from_vl(vl);
	struct sve_context __user *sve = (void __user *)(base + user->sve_offset);
	struct tpidr2_context __user *tpidr2 =
		(void __user *)(base + user->tpidr2_offset);
	struct za_context __user *za = (void __user *)(base + user->za_offset);
	struct _aarch64_ctx __user *end =
		(void __user *)(base + user->end_offset);
	bool streaming = svcr & UML_ARM64_SVCR_SM;
	bool za_live = svcr & UML_ARM64_SVCR_ZA;
	int error;

	error = sme_put_head(&sve->head, SVE_MAGIC,
			     SVE_SIG_CONTEXT_SIZE(streaming ? vq : 0));
	error |= put_user(streaming ? vl : 0, &sve->vl);
	error |= put_user(streaming ? SVE_SIG_FLAG_SM : 0, &sve->flags);
	error |= clear_user(sve->__reserved, sizeof(sve->__reserved)) ?
		-EFAULT : 0;
	if (!error && streaming)
		error = sme_save_streaming((char __user *)sve +
					   SVE_SIG_REGS_OFFSET, fp, state);

	error |= sme_put_head(&tpidr2->head, TPIDR2_MAGIC, sizeof(*tpidr2));
	error |= put_user(uml_arm64_sme_registers(current)->tpidr2,
			  &tpidr2->tpidr2);

	error |= sme_put_head(&za->head, ZA_MAGIC,
			      ZA_SIG_CONTEXT_SIZE(za_live ? vq : 0));
	error |= put_user(vl, &za->vl);
	error |= clear_user(za->__reserved, sizeof(za->__reserved)) ?
		-EFAULT : 0;
	if (!error && za_live &&
	    copy_to_user((char __user *)za + ZA_SIG_REGS_OFFSET,
			 state + UML_ARM64_SME_ZA_OFFSET(vl, 0),
			 ZA_SIG_REGS_SIZE(vq)))
		error = -EFAULT;

	if (!error && user->zt_offset) {
		struct zt_context __user *zt =
			(void __user *)(base + user->zt_offset);

		error = sme_put_head(&zt->head, ZT_MAGIC,
				     ZT_SIG_CONTEXT_SIZE(1));
		error |= put_user(1, &zt->nregs);
		error |= clear_user(zt->__reserved, sizeof(zt->__reserved)) ?
			-EFAULT : 0;
		if (!error && copy_to_user((char __user *)zt +
					   ZT_SIG_REGS_OFFSET,
					   state + UML_ARM64_SME_ZT0_OFFSET(vl),
					   ZT_SIG_REGS_SIZE(1)))
			error = -EFAULT;
	}

	if (!error && user->extra_offset) {
		struct extra_context __user *extra =
			(void __user *)(base + user->extra_offset);
		struct _aarch64_ctx __user *terminator =
			(void __user *)(base + user->extra_offset +
					SME_EXTRA_CONTEXT_SIZE);
		char __user *data = (char __user *)terminator +
			SME_TERMINATOR_SIZE;

		error = sme_put_head(&extra->head, EXTRA_MAGIC,
				     SME_EXTRA_CONTEXT_SIZE);
		error |= put_user((u64)(unsigned long)data, &extra->datap);
		error |= put_user((u32)(base + round_up(user->size, 16) - data),
				  &extra->size);
		error |= sme_put_head(terminator, 0, 0);
	}
	if (!error)
		error = sme_put_head(end, 0, 0);
	return error;
}

/*
 * Native setup_return(): a handler starts outside streaming mode, with ZA
 * off and TPIDR2 zero.
 */
void uml_arm64_sme_enter_handler(void)
{
	uml_arm64_task_smstop_sm(current);
	*uml_arm64_svcr(current) &= ~UML_ARM64_SVCR_ZA;
	uml_arm64_sme_registers(current)->tpidr2 = 0;
}

struct sme_user_contexts {
	struct fpsimd_context __user *fpsimd;
	u32 fpsimd_size;
	struct sve_context __user *sve;
	u32 sve_size;
	struct tpidr2_context __user *tpidr2;
	u32 tpidr2_size;
	struct za_context __user *za;
	u32 za_size;
	struct zt_context __user *zt;
	u32 zt_size;
};

/* Native parse_user_sigframe(), for the records this kernel writes. */
static int sme_parse_sigframe(struct sme_user_contexts *user,
			      struct uml_arm64_rt_sigframe __user *frame)
{
	struct sigcontext __user *const context = &frame->uc.uc_mcontext;
	char __user *base = (char __user *)&context->__reserved;
	const char __user *const frame_base = (const char __user *)frame;
	size_t limit = sizeof(context->__reserved);
	bool have_extra_context = false;
	size_t offset = 0;

	memset(user, 0, sizeof(*user));
	if (!IS_ALIGNED((unsigned long)base, 16))
		return -EINVAL;

	for (;;) {
		struct _aarch64_ctx __user *head;
		const char __user *userp;
		struct extra_context __user *extra;
		struct _aarch64_ctx __user *end;
		u32 magic, size, end_magic, end_size, extra_size;
		u64 extra_datap;

		if (limit - offset < sizeof(*head) || !IS_ALIGNED(offset, 16))
			return -EINVAL;
		head = (struct _aarch64_ctx __user *)(base + offset);
		if (get_user(magic, &head->magic) || get_user(size, &head->size))
			return -EFAULT;
		if (limit - offset < size)
			return -EINVAL;

		switch (magic) {
		case 0:
			return size ? -EINVAL : 0;
		case FPSIMD_MAGIC:
			if (user->fpsimd)
				return -EINVAL;
			user->fpsimd = (struct fpsimd_context __user *)head;
			user->fpsimd_size = size;
			break;
		case ESR_MAGIC:
			break;
		case SVE_MAGIC:
			if (user->sve)
				return -EINVAL;
			user->sve = (struct sve_context __user *)head;
			user->sve_size = size;
			break;
		case TPIDR2_MAGIC:
			if (user->tpidr2)
				return -EINVAL;
			user->tpidr2 = (struct tpidr2_context __user *)head;
			user->tpidr2_size = size;
			break;
		case ZA_MAGIC:
			if (user->za)
				return -EINVAL;
			user->za = (struct za_context __user *)head;
			user->za_size = size;
			break;
		case ZT_MAGIC:
			if (!uml_arm64_sme2 || user->zt)
				return -EINVAL;
			user->zt = (struct zt_context __user *)head;
			user->zt_size = size;
			break;
		case EXTRA_MAGIC:
			if (have_extra_context || size < sizeof(*extra))
				return -EINVAL;
			userp = (const char __user *)head;
			extra = (struct extra_context __user *)head;
			userp += size;
			if (get_user(extra_datap, &extra->datap) ||
			    get_user(extra_size, &extra->size))
				return -EFAULT;
			/* The terminator of __reserved follows it. */
			if (limit - offset - size < SME_TERMINATOR_SIZE)
				return -EINVAL;
			end = (struct _aarch64_ctx __user *)userp;
			userp += SME_TERMINATOR_SIZE;
			if (get_user(end_magic, &end->magic) ||
			    get_user(end_size, &end->size))
				return -EFAULT;
			if (end_magic || end_size)
				return -EINVAL;
			have_extra_context = true;
			base = (char __user *)(unsigned long)extra_datap;
			if (!IS_ALIGNED((unsigned long)base, 16) ||
			    !IS_ALIGNED(extra_size, 16) || base != userp ||
			    extra_size > frame_base + SME_SIGFRAME_MAXSZ - userp)
				return -EINVAL;
			offset = 0;
			limit = extra_size;
			if (!access_ok(base, limit))
				return -EINVAL;
			continue;
		default:
			/* POE, FPMR and GCS records, which this CPU has none
			 * of, and anything unknown. */
			return -EINVAL;
		}
		if (size < sizeof(*head) || limit - offset < size)
			return -EINVAL;
		offset += size;
	}
}

static int sme_restore_fpsimd(struct pt_regs *regs,
			      const struct sme_user_contexts *user)
{
	elf_fpregset_t *state = (void *)regs->regs.fp;
	struct fpsimd_context fpsimd;

	if (user->fpsimd_size != sizeof(fpsimd) ||
	    copy_from_user(&fpsimd, user->fpsimd, sizeof(fpsimd)))
		return -EINVAL;
	memcpy(state->vregs, fpsimd.vregs, sizeof(state->vregs));
	state->fpsr = fpsimd.fpsr;
	state->fpcr = fpsimd.fpcr;
	return 0;
}

/*
 * Native restore_sve_fpsimd_context(): streaming registers, after which the
 * FPSIMD record supplies V (the low 16 bytes of each Z), FPSR and FPCR.
 */
static int sme_restore_sve(struct pt_regs *regs,
			   const struct sme_user_contexts *user)
{
	unsigned int vl = uml_arm64_sme_vl;
	unsigned int vq = sve_vq_from_vl(vl);
	elf_fpregset_t *fp = (void *)regs->regs.fp;
	u16 user_vl, flags;
	u8 *state;
	int index;
	int error;

	if (user->sve_size < sizeof(*user->sve))
		return -EINVAL;
	if (get_user(user_vl, &user->sve->vl) ||
	    get_user(flags, &user->sve->flags))
		return -EFAULT;
	if (!(flags & SVE_SIG_FLAG_SM)) {
		/* Without non-streaming SVE, only a bare header with VL 0. */
		if (user_vl || user->sve_size != sizeof(*user->sve))
			return -EINVAL;
		*uml_arm64_svcr(current) &= ~UML_ARM64_SVCR_SM;
		return sme_restore_fpsimd(regs, user);
	}
	if (user_vl != vl || user->sve_size < SVE_SIG_CONTEXT_SIZE(vq))
		return -EINVAL;
	error = uml_arm64_sme_alloc(current);
	if (error)
		return error;
	state = uml_arm64_sme_state(current);
	if (copy_from_user(state, (const char __user *)user->sve +
			   SVE_SIG_REGS_OFFSET, UML_ARM64_SME_ZA_OFFSET(vl, 0)))
		return -EFAULT;
	*uml_arm64_svcr(current) |= UML_ARM64_SVCR_SM;
	error = sme_restore_fpsimd(regs, user);
	if (error)
		return error;
	for (index = 0; index < 32; index++)
		memcpy(state + UML_ARM64_SME_Z_OFFSET(vl, index),
		       &fp->vregs[index], sizeof(fp->vregs[index]));
	return 0;
}

static int sme_restore_za(const struct sme_user_contexts *user)
{
	unsigned int vl = uml_arm64_sme_vl;
	unsigned int vq = sve_vq_from_vl(vl);
	u16 user_vl;
	int error;

	if (user->za_size < sizeof(*user->za))
		return -EINVAL;
	if (get_user(user_vl, &user->za->vl))
		return -EFAULT;
	if (user_vl != vl)
		return -EINVAL;
	if (user->za_size == sizeof(*user->za)) {
		*uml_arm64_svcr(current) &= ~UML_ARM64_SVCR_ZA;
		return 0;
	}
	if (user->za_size < ZA_SIG_CONTEXT_SIZE(vq))
		return -EINVAL;
	error = uml_arm64_sme_alloc(current);
	if (error) {
		*uml_arm64_svcr(current) &= ~UML_ARM64_SVCR_ZA;
		return error;
	}
	if (copy_from_user(uml_arm64_sme_state(current) +
			   UML_ARM64_SME_ZA_OFFSET(vl, 0),
			   (const char __user *)user->za + ZA_SIG_REGS_OFFSET,
			   ZA_SIG_REGS_SIZE(vq)))
		return -EFAULT;
	*uml_arm64_svcr(current) |= UML_ARM64_SVCR_ZA;
	return 0;
}

static int sme_restore_zt(const struct sme_user_contexts *user)
{
	u16 nregs;

	/* ZA is restored first, so this sees the frame's ZA. */
	if (!(*uml_arm64_svcr(current) & UML_ARM64_SVCR_ZA) ||
	    user->zt_size != ZT_SIG_CONTEXT_SIZE(1))
		return -EINVAL;
	if (get_user(nregs, &user->zt->nregs))
		return -EFAULT;
	if (nregs != 1)
		return -EINVAL;
	if (copy_from_user(uml_arm64_sme_state(current) +
			   UML_ARM64_SME_ZT0_OFFSET(uml_arm64_sme_vl),
			   (const char __user *)user->zt + ZT_SIG_REGS_OFFSET,
			   ZT_SIG_REGS_SIZE(1)))
		return -EFAULT;
	return 0;
}

/* Native restore_sigframe()'s records, in its order. */
int uml_arm64_sme_restore_sigframe(struct pt_regs *regs,
				   struct uml_arm64_rt_sigframe __user *frame)
{
	struct sme_user_contexts user;
	u64 tpidr2;
	int error;

	error = sme_parse_sigframe(&user, frame);
	if (error)
		return error;
	if (!user.fpsimd)
		return -EINVAL;
	if (user.sve) {
		error = sme_restore_sve(regs, &user);
	} else {
		*uml_arm64_svcr(current) &= ~UML_ARM64_SVCR_SM;
		error = sme_restore_fpsimd(regs, &user);
	}
	if (!error && user.tpidr2) {
		if (user.tpidr2_size != sizeof(*user.tpidr2))
			return -EINVAL;
		if (get_user(tpidr2, &user.tpidr2->tpidr2))
			return -EFAULT;
		uml_arm64_sme_registers(current)->tpidr2 = tpidr2;
	}
	if (!error && user.za)
		error = sme_restore_za(&user);
	if (!error && user.zt)
		error = sme_restore_zt(&user);
	return error;
}

long uml_arm64_sme_sigframe_size(void)
{
	struct sme_sigframe_layout user;

	sme_init_layout(&user);
	if (sme_setup_layout(&user, false))
		return -ENOMEM;
	return sme_sigframe_size(&user);
}

/* The records after the FPSIMD one, which save_mcontext() wrote, in the
 * frame uml_arm64_sme_sigframe_size() sized. */
int uml_arm64_sme_save_sigframe(struct uml_arm64_rt_sigframe __user *frame,
				struct pt_regs *regs)
{
	struct sme_sigframe_layout user;

	sme_init_layout(&user);
	if (sme_setup_layout(&user, false))
		return -ENOMEM;
	return sme_save_records(&user, frame, regs);
}
