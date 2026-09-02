// SPDX-License-Identifier: GPL-2.0

#include <linux/elf.h>
#include <linux/regset.h>
#include <linux/sched.h>
#include <linux/uaccess.h>
#include <asm/ptrace.h>
#include <asm/user.h>

static int register_index(int regno)
{
	if (regno < 0 || regno >= sizeof(struct user_regs_struct) ||
	    (regno & (sizeof(unsigned long) - 1)))
		return -EINVAL;
	return regno / sizeof(unsigned long);
}

static void get_user_regs(const struct uml_pt_regs *guest,
			  struct user_regs_struct *regs)
{
	regs->r15 = UPT_X86_64(guest, UML_X86_64_R15);
	regs->r14 = UPT_X86_64(guest, UML_X86_64_R14);
	regs->r13 = UPT_X86_64(guest, UML_X86_64_R13);
	regs->r12 = UPT_X86_64(guest, UML_X86_64_R12);
	regs->bp = UPT_X86_64(guest, UML_X86_64_RBP);
	regs->bx = UPT_X86_64(guest, UML_X86_64_RBX);
	regs->r11 = UPT_X86_64(guest, UML_X86_64_R11);
	regs->r10 = UPT_X86_64(guest, UML_X86_64_R10);
	regs->r9 = UPT_X86_64(guest, UML_X86_64_R9);
	regs->r8 = UPT_X86_64(guest, UML_X86_64_R8);
	regs->ax = UPT_X86_64(guest, UML_X86_64_RAX);
	regs->cx = UPT_X86_64(guest, UML_X86_64_RCX);
	regs->dx = UPT_X86_64(guest, UML_X86_64_RDX);
	regs->si = UPT_X86_64(guest, UML_X86_64_RSI);
	regs->di = UPT_X86_64(guest, UML_X86_64_RDI);
	/* The system call the task is in, or -1 at any other stop. */
	regs->orig_ax = UPT_SYSCALL_NR(guest);
	regs->ip = UPT_X86_64_RIP(guest);
	regs->cs = upt_x86_64_segment_selector(guest, 1);
	regs->flags = UPT_X86_64_RFLAGS(guest);
	regs->sp = UPT_X86_64(guest, UML_X86_64_RSP);
	regs->ss = upt_x86_64_segment_selector(guest, 2);
	regs->fs_base = UPT_X86_64_FS_BASE(guest);
	regs->gs_base = UPT_X86_64_GS_BASE(guest);
	regs->ds = upt_x86_64_segment_selector(guest, 3);
	regs->es = upt_x86_64_segment_selector(guest, 0);
	regs->fs = upt_x86_64_segment_selector(guest, 4);
	regs->gs = upt_x86_64_segment_selector(guest, 5);
}

static void set_user_regs(struct uml_pt_regs *guest,
			  const struct user_regs_struct *regs)
{
	UPT_X86_64(guest, UML_X86_64_R15) = regs->r15;
	UPT_X86_64(guest, UML_X86_64_R14) = regs->r14;
	UPT_X86_64(guest, UML_X86_64_R13) = regs->r13;
	UPT_X86_64(guest, UML_X86_64_R12) = regs->r12;
	UPT_X86_64(guest, UML_X86_64_RBP) = regs->bp;
	UPT_X86_64(guest, UML_X86_64_RBX) = regs->bx;
	UPT_X86_64(guest, UML_X86_64_R11) = regs->r11;
	UPT_X86_64(guest, UML_X86_64_R10) = regs->r10;
	UPT_X86_64(guest, UML_X86_64_R9) = regs->r9;
	UPT_X86_64(guest, UML_X86_64_R8) = regs->r8;
	UPT_X86_64(guest, UML_X86_64_RAX) = regs->ax;
	UPT_X86_64(guest, UML_X86_64_RCX) = regs->cx;
	UPT_X86_64(guest, UML_X86_64_RDX) = regs->dx;
	UPT_X86_64(guest, UML_X86_64_RSI) = regs->si;
	UPT_X86_64(guest, UML_X86_64_RDI) = regs->di;
	/* At a system call's entry this runs another call instead, or with -1
	 * none, as on x86. */
	UPT_SYSCALL_NR(guest) = regs->orig_ax;
	guest->orig_x0 = regs->orig_ax;
	UPT_X86_64_RIP(guest) = regs->ip;
	upt_x86_64_set_segment_selector(guest, 1, regs->cs);
	UPT_X86_64_RFLAGS(guest) =
		(UPT_X86_64_RFLAGS(guest) & ~UML_X86_RFLAGS_TRACER_MASK) |
		(regs->flags & UML_X86_RFLAGS_TRACER_MASK) | 2;
	UPT_X86_64(guest, UML_X86_64_RSP) = regs->sp;
	upt_x86_64_set_segment_selector(guest, 2, regs->ss);
	UPT_X86_64_FS_BASE(guest) = regs->fs_base;
	UPT_X86_64_GS_BASE(guest) = regs->gs_base;
	upt_x86_64_set_segment_selector(guest, 3, regs->ds);
	upt_x86_64_set_segment_selector(guest, 0, regs->es);
	upt_x86_64_set_segment_selector(guest, 4, regs->fs);
	upt_x86_64_set_segment_selector(guest, 5, regs->gs);
}

static void get_user_regs32(const struct uml_pt_regs *guest,
			    struct uml_x86_32_user_regs *regs)
{
	memset(regs, 0, sizeof(*regs));
	regs->ebx = UPT_X86_64(guest, UML_X86_64_RBX);
	regs->ecx = UPT_X86_64(guest, UML_X86_64_RCX);
	regs->edx = UPT_X86_64(guest, UML_X86_64_RDX);
	regs->esi = UPT_X86_64(guest, UML_X86_64_RSI);
	regs->edi = UPT_X86_64(guest, UML_X86_64_RDI);
	regs->ebp = UPT_X86_64(guest, UML_X86_64_RBP);
	regs->eax = UPT_X86_64(guest, UML_X86_64_RAX);
	regs->ds = upt_x86_64_segment_selector(guest, 3);
	regs->es = upt_x86_64_segment_selector(guest, 0);
	regs->fs = upt_x86_64_segment_selector(guest, 4);
	regs->gs = upt_x86_64_segment_selector(guest, 5);
	regs->orig_eax = UPT_SYSCALL_NR(guest);
	regs->eip = UPT_X86_64_RIP(guest);
	regs->cs = upt_x86_64_segment_selector(guest, 1);
	regs->eflags = UPT_X86_64_RFLAGS(guest);
	regs->esp = UPT_X86_64(guest, UML_X86_64_RSP);
	regs->ss = upt_x86_64_segment_selector(guest, 2);
}

static void set_user_regs32(struct uml_pt_regs *guest,
			    const struct uml_x86_32_user_regs *regs)
{
	UPT_X86_64(guest, UML_X86_64_RBX) = regs->ebx;
	UPT_X86_64(guest, UML_X86_64_RCX) = regs->ecx;
	UPT_X86_64(guest, UML_X86_64_RDX) = regs->edx;
	UPT_X86_64(guest, UML_X86_64_RSI) = regs->esi;
	UPT_X86_64(guest, UML_X86_64_RDI) = regs->edi;
	UPT_X86_64(guest, UML_X86_64_RBP) = regs->ebp;
	UPT_X86_64(guest, UML_X86_64_RAX) = regs->eax;
	upt_x86_64_set_segment_selector(guest, 3, regs->ds);
	upt_x86_64_set_segment_selector(guest, 0, regs->es);
	upt_x86_64_set_segment_selector(guest, 4, regs->fs);
	upt_x86_64_set_segment_selector(guest, 5, regs->gs);
	/* Sign-extended, so a 32-bit tracer's -1 skips the call, as on x86. */
	UPT_SYSCALL_NR(guest) = (s32)regs->orig_eax;
	guest->orig_x0 = regs->orig_eax;
	UPT_X86_64_RIP(guest) = regs->eip;
	upt_x86_64_set_segment_selector(guest, 1, regs->cs);
	UPT_X86_64_RFLAGS(guest) =
		(UPT_X86_64_RFLAGS(guest) & ~UML_X86_RFLAGS_TRACER_MASK) |
		(regs->eflags & UML_X86_RFLAGS_TRACER_MASK) | 2;
	UPT_X86_64(guest, UML_X86_64_RSP) = regs->esp;
	upt_x86_64_set_segment_selector(guest, 2, regs->ss);
}

unsigned long getreg(struct task_struct *child, int regno)
{
	struct user_regs_struct regs;
	int index = register_index(regno);

	if (index < 0)
		return 0;
	get_user_regs(&child->thread.regs.regs, &regs);
	return ((unsigned long *)&regs)[index];
}

int putreg(struct task_struct *child, int regno, unsigned long value)
{
	struct user_regs_struct regs;
	int index = register_index(regno);

	if (index < 0)
		return index;
	get_user_regs(&child->thread.regs.regs, &regs);
	((unsigned long *)&regs)[index] = value;
	set_user_regs(&child->thread.regs.regs, &regs);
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
	struct user_regs_struct regs;

	get_user_regs(&target->thread.regs.regs, &regs);
	membuf_write(&to, &regs, sizeof(regs));
	return 0;
}

static int genregs_set(struct task_struct *target,
		       const struct user_regset *regset,
		       unsigned int pos, unsigned int count,
		       const void *kbuf, const void __user *ubuf)
{
	struct user_regs_struct regs;
	int error;

	get_user_regs(&target->thread.regs.regs, &regs);
	error = user_regset_copyin(&pos, &count, &kbuf, &ubuf,
				   &regs, 0, sizeof(regs));
	if (!error)
		set_user_regs(&target->thread.regs.regs, &regs);
	return error;
}

static int genregs32_get(struct task_struct *target,
			 const struct user_regset *regset, struct membuf to)
{
	struct uml_x86_32_user_regs regs;

	get_user_regs32(&target->thread.regs.regs, &regs);
	membuf_write(&to, &regs, sizeof(regs));
	return 0;
}

static int genregs32_set(struct task_struct *target,
			 const struct user_regset *regset,
			 unsigned int pos, unsigned int count,
			 const void *kbuf, const void __user *ubuf)
{
	struct uml_x86_32_user_regs regs;
	int error;

	get_user_regs32(&target->thread.regs.regs, &regs);
	error = user_regset_copyin(&pos, &count, &kbuf, &ubuf,
				   &regs, 0, sizeof(regs));
	if (!error)
		set_user_regs32(&target->thread.regs.regs, &regs);
	return error;
}

static int fpregs_get(struct task_struct *target,
		      const struct user_regset *regset, struct membuf to)
{
	membuf_write(&to, target->thread.regs.regs.fp, host_fp_size);
	return 0;
}

static int fpregs_set(struct task_struct *target,
		      const struct user_regset *regset,
		      unsigned int pos, unsigned int count,
		      const void *kbuf, const void __user *ubuf)
{
	return user_regset_copyin(&pos, &count, &kbuf, &ubuf,
		target->thread.regs.regs.fp, 0, host_fp_size);
}

static const struct user_regset uml_x86_64_regsets[] = {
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
};

static const struct user_regset_view uml_x86_64_view = {
	.name = "x86_64",
	.e_machine = EM_X86_64,
	.regsets = uml_x86_64_regsets,
	.n = ARRAY_SIZE(uml_x86_64_regsets),
};

static const struct user_regset uml_x86_32_regsets[] = {
	[REGSET_GENERAL] = {
		USER_REGSET_NOTE_TYPE(PRSTATUS),
		.n = sizeof(struct uml_x86_32_user_regs) / sizeof(u32),
		.size = sizeof(u32),
		.align = sizeof(u32),
		.regset_get = genregs32_get,
		.set = genregs32_set,
	},
};

static const struct user_regset_view uml_x86_32_view = {
	.name = "i386",
	.e_machine = EM_386,
	.regsets = uml_x86_32_regsets,
	.n = ARRAY_SIZE(uml_x86_32_regsets),
};

const struct user_regset_view *
task_user_regset_view(struct task_struct *task)
{
	if (test_tsk_thread_flag(task, TIF_32BIT) ||
	    upt_x86_32_task_mode(&task->thread.regs.regs))
		return &uml_x86_32_view;
	return &uml_x86_64_view;
}
