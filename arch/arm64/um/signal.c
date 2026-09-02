// SPDX-License-Identifier: GPL-2.0

#include <linux/compat.h>
#include <linux/errno.h>
#include <linux/personality.h>
#include <linux/restart_block.h>
#include <linux/sched.h>
#include <linux/signal.h>
#include <linux/string.h>
#include <linux/syscalls.h>
#include <linux/uaccess.h>
#include <asm/elf.h>
#include <asm/ptrace.h>
#include <frame_kern.h>
#include "x86_syscall_abi.h"

/* Keep these layouts independent from the host architecture headers.  They
 * are the Linux x86-64 userspace signal and XSAVE ABIs implemented by the
 * Darwin x86 backend.
 */
struct uml_x86_64_sigcontext {
	unsigned long r8;
	unsigned long r9;
	unsigned long r10;
	unsigned long r11;
	unsigned long r12;
	unsigned long r13;
	unsigned long r14;
	unsigned long r15;
	unsigned long di;
	unsigned long si;
	unsigned long bp;
	unsigned long bx;
	unsigned long dx;
	unsigned long ax;
	unsigned long cx;
	unsigned long sp;
	unsigned long ip;
	unsigned long flags;
	unsigned short cs;
	unsigned short gs;
	unsigned short fs;
	unsigned short ss;
	unsigned long err;
	unsigned long trapno;
	unsigned long oldmask;
	unsigned long cr2;
	unsigned long fpstate;
	unsigned long reserved1[8];
};

struct uml_x86_64_ucontext {
	unsigned long uc_flags;
	unsigned long uc_link;
	stack_t uc_stack;
	struct uml_x86_64_sigcontext uc_mcontext;
	sigset_t uc_sigmask;
};

struct uml_x86_64_rt_sigframe {
	unsigned long pretcode;
	struct uml_x86_64_ucontext uc;
	struct siginfo info;
};

struct uml_x86_64_fpx_sw_bytes {
	unsigned int magic1;
	unsigned int extended_size;
	unsigned long xfeatures;
	unsigned int xstate_size;
	unsigned int padding[7];
};

struct uml_x86_64_fpstate {
	unsigned short cwd;
	unsigned short swd;
	unsigned short twd;
	unsigned short fop;
	unsigned long rip;
	unsigned long rdp;
	unsigned int mxcsr;
	unsigned int mxcsr_mask;
	unsigned int st_space[32];
	unsigned int xmm_space[64];
	unsigned int reserved2[12];
	union {
		unsigned int reserved3[12];
		struct uml_x86_64_fpx_sw_bytes sw_reserved;
	};
};

struct uml_x86_64_xstate_header {
	unsigned long xfeatures;
	unsigned long reserved[7];
};

struct uml_x86_64_xstate {
	struct uml_x86_64_fpstate fpstate;
	struct uml_x86_64_xstate_header header;
	unsigned int ymmh_space[64];
};

struct uml_x86_32_fpreg {
	u16 significand[4];
	u16 exponent;
};

struct uml_x86_32_fpstate_legacy {
	u32 control;
	u32 status;
	u32 tag;
	u32 instruction_pointer;
	u32 code_selector;
	u32 data_pointer;
	u32 data_selector;
	struct uml_x86_32_fpreg registers[8];
	u16 saved_status;
	u16 magic;
};

/* Linux places an i387 FSAVE header immediately before the ordinary
 * FXSAVE/XSAVE image for an i386 signal frame.
 */
struct uml_x86_32_fpstate {
	struct uml_x86_32_fpstate_legacy legacy;
	struct uml_x86_64_fpstate fxsave;
} __packed;

struct uml_x86_32_xstate {
	struct uml_x86_32_fpstate fpstate;
	struct uml_x86_64_xstate_header header;
	u32 ymmh_space[64];
};

struct uml_x86_32_sigcontext {
	u16 gs, gs_high;
	u16 fs, fs_high;
	u16 es, es_high;
	u16 ds, ds_high;
	u32 di;
	u32 si;
	u32 bp;
	u32 sp;
	u32 bx;
	u32 dx;
	u32 cx;
	u32 ax;
	u32 trapno;
	u32 error_code;
	u32 ip;
	u16 cs, cs_high;
	u32 flags;
	u32 sp_at_signal;
	u16 ss, ss_high;
	u32 fpstate;
	u32 oldmask;
	u32 cr2;
};

struct uml_x86_32_ucontext {
	u32 flags;
	u32 link;
	compat_stack_t stack;
	struct uml_x86_32_sigcontext mcontext;
	compat_sigset_t sigmask;
};

struct uml_x86_32_rt_sigframe {
	u32 pretcode;
	s32 signal;
	u32 siginfo_pointer;
	u32 ucontext_pointer;
	compat_siginfo_t info;
	struct uml_x86_32_ucontext context;
	u8 retcode[8];
};

struct uml_x86_32_sigframe {
	u32 pretcode;
	s32 signal;
	struct uml_x86_32_sigcontext context;
	struct uml_x86_32_fpstate fpstate_unused;
	u32 extra_mask;
	u8 retcode[8];
};

/* The Darwin bridge stores sixteen 256-bit x86 vectors in the same 512-byte
 * payload used by the arm64 FPSIMD register array.  The remaining words are
 * x86 control state when the marker is present.
 */
struct uml_x86_64_task_fpstate {
	unsigned char vectors[16][32];
	unsigned int mxcsr;
	unsigned int x87_control_status;
	unsigned int x87_tag_top;
	unsigned int marker;
};

#define UML_X86_64_USER_CS 0x33
#define UML_X86_64_USER_SS 0x2b
#define UML_X86_64_UC_FP_XSTATE 0x1
#define UML_X86_64_UC_SIGCONTEXT_SS 0x2
#define UML_X86_64_UC_STRICT_RESTORE_SS 0x4
#define UML_X86_64_FP_XSTATE_MAGIC1 0x46505853U
#define UML_X86_64_FP_XSTATE_MAGIC2 0x46505845U
#define UML_X86_64_FP_MARKER 0x58383634U
#define UML_X86_64_XFEATURE_X87 (1UL << 0)
#define UML_X86_64_XFEATURE_SSE (1UL << 1)
#define UML_X86_64_XFEATURE_AVX (1UL << 2)
#define UML_X86_64_XFEATURES (UML_X86_64_XFEATURE_X87 | \
	UML_X86_64_XFEATURE_SSE | UML_X86_64_XFEATURE_AVX)
#define UML_X86_64_XSTATE_SIZE sizeof(struct uml_x86_64_xstate)
#define UML_X86_64_XSTATE_FRAME_SIZE \
	(UML_X86_64_XSTATE_SIZE + sizeof(unsigned int))
#define UML_X86_32_FSAVE_HEADER_SIZE \
	sizeof(struct uml_x86_32_fpstate_legacy)
#define UML_X86_32_XSTATE_FRAME_SIZE \
	(sizeof(struct uml_x86_32_xstate) + sizeof(u32))
#define UML_X86_64_X87_SIGNIFICAND_SLOT 19
#define UML_X86_64_X87_EXPONENT_SLOT 27
#define UML_X86_64_X87_TOP_MASK (7U << 11)
#define UML_X86_64_MXCSR_MASK 0xffffU
#define UML_X86_64_RFLAGS_TF (1UL << 8)
#define UML_X86_64_RFLAGS_DF (1UL << 10)
#define UML_X86_64_RFLAGS_RF (1UL << 16)
#define UML_X86_32_USER_CS 0x23
#define UML_X86_32_USER_DS 0x2b
#define UML_X86_32_NR_SIGRETURN 119
#define UML_X86_32_NR_RT_SIGRETURN 173

static_assert(sizeof(struct uml_x86_64_fpstate) == 512);
static_assert(sizeof(struct uml_x86_64_xstate_header) == 64);
static_assert(sizeof(struct uml_x86_64_xstate) == 832);
static_assert(sizeof(struct uml_x86_32_fpstate_legacy) == 112);
static_assert(sizeof(struct uml_x86_32_fpstate) == 624);
static_assert(sizeof(struct uml_x86_32_xstate) == 944);
static_assert(sizeof(struct uml_x86_32_sigcontext) == 88);
static_assert(sizeof(struct uml_x86_32_ucontext) == 116);
static_assert(sizeof(struct uml_x86_32_rt_sigframe) == 268);
static_assert(sizeof(struct uml_x86_32_sigframe) == 732);
static_assert(sizeof(struct uml_x86_64_task_fpstate) ==
	      sizeof(elf_fpregset_t));

#ifdef UML_HOST_DARWIN
/* A handler without SA_RESTORER returns here, in the final guest page above
 * STACK_TOP, and the Darwin host runs the rt_sigreturn syscall itself when a
 * task reaches this address, so no executable guest stack is needed.
 */
#define UML_DARWIN_SIGRETURN_TRAMPOLINE \
	(UML_DARWIN_TASK_SIZE - 0x100UL)
#endif

static struct uml_x86_64_task_fpstate *
x86_64_task_fpstate(struct uml_pt_regs *guest)
{
	return (void *)guest->fp;
}

static unsigned short
x86_64_x87_exponent(const struct uml_pt_regs *guest, unsigned int index)
{
	unsigned long packed = UPT_X(guest,
		UML_X86_64_X87_EXPONENT_SLOT + index / 4);

	return packed >> ((index % 4) * 16);
}

static void x86_64_set_x87_exponent(struct uml_pt_regs *guest,
				    unsigned int index, unsigned short value)
{
	unsigned int shift = (index % 4) * 16;
	unsigned long *packed = &UPT_X(guest,
		UML_X86_64_X87_EXPONENT_SLOT + index / 4);

	*packed = (*packed & ~(0xffffUL << shift)) |
		((unsigned long)value << shift);
}

static unsigned short x86_64_x87_tag(unsigned long significand,
				     unsigned short sign_exponent)
{
	unsigned short exponent = sign_exponent & 0x7fff;

	if (!exponent && !significand)
		return 1;
	if (!exponent || exponent == 0x7fff || !(significand & (1UL << 63)))
		return 2;
	return 0;
}

static void clear_x86_64_fpstate(struct uml_pt_regs *guest)
{
	struct uml_x86_64_task_fpstate *fp = x86_64_task_fpstate(guest);
	unsigned int index;

	memset(fp, 0, sizeof(*fp));
	fp->mxcsr = 0x1f80;
	fp->x87_control_status = 0x037f;
	fp->x87_tag_top = 0xffff;
	fp->marker = UML_X86_64_FP_MARKER;
	for (index = 0; index < 8; index++) {
		UPT_X(guest, UML_X86_64_X87_SIGNIFICAND_SLOT + index) = 0;
		x86_64_set_x87_exponent(guest, index, 0);
	}
}

static int save_x86_64_fpstate(struct uml_x86_64_xstate __user *user_state,
			       struct pt_regs *regs,
			       unsigned int extended_size)
{
	struct uml_x86_64_xstate state = { };
	struct uml_pt_regs *guest = &regs->regs;
	struct uml_x86_64_task_fpstate *task = x86_64_task_fpstate(guest);
	unsigned short control = 0x037f;
	unsigned short status = 0;
	unsigned short tag = 0xffff;
	unsigned int top = 0;
	unsigned int index;
	unsigned int magic2 = UML_X86_64_FP_XSTATE_MAGIC2;
	unsigned int mxcsr = 0x1f80;

	if (task->marker == UML_X86_64_FP_MARKER) {
		control = task->x87_control_status;
		status = task->x87_control_status >> 16;
		tag = task->x87_tag_top;
		top = (task->x87_tag_top >> 16) & 7;
		mxcsr = task->mxcsr;
	}

	state.fpstate.cwd = control;
	state.fpstate.swd = (status & ~UML_X86_64_X87_TOP_MASK) |
		(top << 11);
	state.fpstate.mxcsr = mxcsr;
	state.fpstate.mxcsr_mask = UML_X86_64_MXCSR_MASK;
	for (index = 0; index < 8; index++) {
		unsigned int physical = (top + index) & 7;
		unsigned long significand = UPT_X(guest,
			UML_X86_64_X87_SIGNIFICAND_SLOT + physical);
		unsigned short exponent = x86_64_x87_exponent(guest, physical);
		unsigned char *slot = (void *)&state.fpstate.st_space[index * 4];

		if (((tag >> (physical * 2)) & 3) != 3)
			state.fpstate.twd |= 1U << physical;
		memcpy(slot, &significand, sizeof(significand));
		memcpy(slot + sizeof(significand), &exponent, sizeof(exponent));
	}
	if (task->marker == UML_X86_64_FP_MARKER) {
		for (index = 0; index < 16; index++) {
			memcpy(&state.fpstate.xmm_space[index * 4],
			       task->vectors[index], 16);
			memcpy(&state.ymmh_space[index * 4],
			       task->vectors[index] + 16, 16);
		}
	}
	state.fpstate.sw_reserved.magic1 = UML_X86_64_FP_XSTATE_MAGIC1;
	state.fpstate.sw_reserved.extended_size = extended_size;
	state.fpstate.sw_reserved.xfeatures = UML_X86_64_XFEATURES;
	state.fpstate.sw_reserved.xstate_size = UML_X86_64_XSTATE_SIZE;
	state.header.xfeatures = UML_X86_64_XFEATURES;

	if (copy_to_user(user_state, &state, sizeof(state)))
		return 1;
	return put_user(magic2, (unsigned int __user *)
		((unsigned long)user_state + sizeof(state)));
}

static int restore_x86_64_fpstate(struct pt_regs *regs,
				  unsigned long user_address,
				  unsigned int extended_size)
{
	struct uml_x86_64_xstate state = { };
	struct uml_pt_regs *guest = &regs->regs;
	struct uml_x86_64_task_fpstate *task = x86_64_task_fpstate(guest);
	struct uml_x86_64_xstate __user *user_state =
		(void __user *)user_address;
	unsigned long present = UML_X86_64_XFEATURE_X87 |
		UML_X86_64_XFEATURE_SSE;
	unsigned int magic2;
	unsigned int top;
	unsigned int index;
	unsigned short tag = 0xffff;
	bool extended = false;

	if (!user_address) {
		clear_x86_64_fpstate(guest);
		return 0;
	}
	if (!access_ok(user_state, sizeof(state.fpstate)) ||
	    copy_from_user(&state.fpstate, user_state,
			   sizeof(state.fpstate)))
		return 1;

	if (state.fpstate.sw_reserved.magic1 ==
		    UML_X86_64_FP_XSTATE_MAGIC1 &&
	    state.fpstate.sw_reserved.extended_size ==
		    extended_size &&
	    state.fpstate.sw_reserved.xstate_size == UML_X86_64_XSTATE_SIZE) {
		if (get_user(magic2, (unsigned int __user *)
		    (user_address + UML_X86_64_XSTATE_SIZE)))
			return 1;
		if (magic2 == UML_X86_64_FP_XSTATE_MAGIC2) {
			if (copy_from_user(&state.header, &user_state->header,
					   sizeof(state) - sizeof(state.fpstate)))
				return 1;
			extended = true;
		}
	}

	if (extended) {
		if ((state.fpstate.sw_reserved.xfeatures &
		     ~UML_X86_64_XFEATURES) ||
		    (state.header.xfeatures &
		     ~state.fpstate.sw_reserved.xfeatures))
			return 1;
		for (index = 0; index < ARRAY_SIZE(state.header.reserved);
		     index++)
			if (state.header.reserved[index])
				return 1;
		present = state.header.xfeatures;
		if ((present & UML_X86_64_XFEATURE_AVX) &&
		    !(present & UML_X86_64_XFEATURE_SSE))
			return 1;
	}
	if ((present & UML_X86_64_XFEATURE_SSE) &&
	    (state.fpstate.mxcsr & ~UML_X86_64_MXCSR_MASK))
		return 1;

	clear_x86_64_fpstate(guest);
	if (present & UML_X86_64_XFEATURE_X87) {
		top = (state.fpstate.swd >> 11) & 7;
		for (index = 0; index < 8; index++) {
			unsigned int physical = (top + index) & 7;
			unsigned long significand;
			unsigned short exponent;
			unsigned char *slot =
				(void *)&state.fpstate.st_space[index * 4];

			memcpy(&significand, slot, sizeof(significand));
			memcpy(&exponent, slot + sizeof(significand),
			       sizeof(exponent));
			UPT_X(guest, UML_X86_64_X87_SIGNIFICAND_SLOT + physical) =
				significand;
			x86_64_set_x87_exponent(guest, physical, exponent);
			if (state.fpstate.twd & (1U << physical)) {
				unsigned int shift = physical * 2;
				unsigned short value;

				value = x86_64_x87_tag(significand, exponent);

				tag = (tag & ~(3U << shift)) | (value << shift);
			}
		}
		task->x87_control_status = state.fpstate.cwd |
			((unsigned int)(state.fpstate.swd &
			  ~UML_X86_64_X87_TOP_MASK) << 16);
		task->x87_tag_top = tag | (top << 16);
	}
	if (present & UML_X86_64_XFEATURE_SSE) {
		task->mxcsr = state.fpstate.mxcsr;
		for (index = 0; index < 16; index++)
			memcpy(task->vectors[index],
			       &state.fpstate.xmm_space[index * 4], 16);
	}
	if (present & UML_X86_64_XFEATURE_AVX)
		for (index = 0; index < 16; index++)
			memcpy(task->vectors[index] + 16,
			       &state.ymmh_space[index * 4], 16);
	return 0;
}

static int save_x86_32_fpstate(struct uml_x86_32_xstate __user *user_state,
			       struct pt_regs *regs)
{
	struct uml_x86_32_fpstate_legacy legacy = { };
	struct uml_pt_regs *guest = &regs->regs;
	struct uml_x86_64_task_fpstate *task = x86_64_task_fpstate(guest);
	unsigned int top = 0;
	unsigned int index;

	legacy.control = 0x037f;
	legacy.tag = 0xffff;
	if (task->marker == UML_X86_64_FP_MARKER) {
		top = (task->x87_tag_top >> 16) & 7;
		legacy.control = (u16)task->x87_control_status;
		/* The task keeps TOP apart from its status word; sigreturn
		 * reads it back from the status word. */
		legacy.status = ((task->x87_control_status >> 16) &
				 ~UML_X86_64_X87_TOP_MASK) | (top << 11);
		legacy.saved_status = legacy.status;
		legacy.tag = (u16)task->x87_tag_top;
	}
	for (index = 0; index < 8; index++) {
		unsigned int physical = (top + index) & 7;
		u64 significand = UPT_X(guest,
			UML_X86_64_X87_SIGNIFICAND_SLOT + physical);

		memcpy(legacy.registers[index].significand, &significand,
		       sizeof(significand));
		legacy.registers[index].exponent =
			x86_64_x87_exponent(guest, physical);
	}
	if (copy_to_user(&user_state->fpstate.legacy, &legacy,
			 sizeof(legacy)))
		return 1;
	return save_x86_64_fpstate(
		(struct uml_x86_64_xstate __user *)((unsigned long)user_state +
			UML_X86_32_FSAVE_HEADER_SIZE),
		regs, UML_X86_32_XSTATE_FRAME_SIZE);
}

static int restore_x86_32_fpstate(struct pt_regs *regs,
				  unsigned long user_address)
{
	struct uml_x86_32_fpstate_legacy legacy;
	struct uml_pt_regs *guest = &regs->regs;
	struct uml_x86_64_task_fpstate *task = x86_64_task_fpstate(guest);
	unsigned int top;
	unsigned int index;

	if (!user_address) {
		clear_x86_64_fpstate(guest);
		return 0;
	}
	if (user_address > U32_MAX - UML_X86_32_XSTATE_FRAME_SIZE ||
	    copy_from_user(&legacy, (void __user *)user_address,
			   sizeof(legacy)))
		return 1;
	if (restore_x86_64_fpstate(regs,
		user_address + UML_X86_32_FSAVE_HEADER_SIZE,
		UML_X86_32_XSTATE_FRAME_SIZE))
		return 1;

	top = ((u16)legacy.status >> 11) & 7;
	for (index = 0; index < 8; index++) {
		unsigned int physical = (top + index) & 7;
		u64 significand;

		memcpy(&significand, legacy.registers[index].significand,
		       sizeof(significand));
		UPT_X(guest, UML_X86_64_X87_SIGNIFICAND_SLOT + physical) =
			significand;
		x86_64_set_x87_exponent(guest, physical,
			legacy.registers[index].exponent);
	}
	task->x87_control_status = (u16)legacy.control |
		((unsigned int)((u16)legacy.status &
		  ~UML_X86_64_X87_TOP_MASK) << 16);
	task->x87_tag_top = (u16)legacy.tag | (top << 16);
	return 0;
}

static int save_x86_32_mcontext(struct uml_x86_32_sigcontext __user *context,
				struct pt_regs *regs, u32 oldmask,
				unsigned long fpstate)
{
	struct uml_pt_regs *guest = &regs->regs;
	struct uml_x86_32_sigcontext state;

	if (fpstate > U32_MAX)
		return 1;
	state = (struct uml_x86_32_sigcontext) {
		.gs = upt_x86_64_segment_selector(guest, 5),
		.fs = upt_x86_64_segment_selector(guest, 4),
		.es = upt_x86_64_segment_selector(guest, 0),
		.ds = upt_x86_64_segment_selector(guest, 3),
		.di = UPT_X86_64(guest, UML_X86_64_RDI),
		.si = UPT_X86_64(guest, UML_X86_64_RSI),
		.bp = UPT_X86_64(guest, UML_X86_64_RBP),
		.sp = UPT_X86_64(guest, UML_X86_64_RSP),
		.bx = UPT_X86_64(guest, UML_X86_64_RBX),
		.dx = UPT_X86_64(guest, UML_X86_64_RDX),
		.cx = UPT_X86_64(guest, UML_X86_64_RCX),
		.ax = UPT_X86_64(guest, UML_X86_64_RAX),
		.trapno = guest->faultinfo.trap_no,
		.error_code = guest->faultinfo.error_code,
		.ip = UPT_X86_64_RIP(guest),
		.cs = upt_x86_64_segment_selector(guest, 1),
		.flags = UPT_X86_64_RFLAGS(guest),
		.sp_at_signal = UPT_X86_64(guest, UML_X86_64_RSP),
		.ss = upt_x86_64_segment_selector(guest, 2),
		.fpstate = fpstate,
		.oldmask = oldmask,
		.cr2 = guest->faultinfo.cr2,
	};
	return copy_to_user(context, &state, sizeof(state));
}

static unsigned short x86_32_fixup_rpl(unsigned short selector)
{
	return selector <= 3 ? selector : selector | 3;
}

static int restore_x86_32_mcontext(struct pt_regs *regs,
				   struct uml_x86_32_sigcontext __user *context)
{
	struct uml_x86_32_sigcontext state;
	struct uml_pt_regs *guest = &regs->regs;
	unsigned long flags = UPT_X86_64_RFLAGS(guest);

	current->restart_block.fn = do_no_restart_syscall;
	if (copy_from_user(&state, context, sizeof(state)))
		return 1;
	if (!(state.cs & ~3U) || !(state.ss & ~3U))
		return 1;
	UPT_X86_64(guest, UML_X86_64_RDI) = state.di;
	UPT_X86_64(guest, UML_X86_64_RSI) = state.si;
	UPT_X86_64(guest, UML_X86_64_RBP) = state.bp;
	UPT_X86_64(guest, UML_X86_64_RSP) = state.sp;
	UPT_X86_64(guest, UML_X86_64_RBX) = state.bx;
	UPT_X86_64(guest, UML_X86_64_RDX) = state.dx;
	UPT_X86_64(guest, UML_X86_64_RCX) = state.cx;
	UPT_X86_64(guest, UML_X86_64_RAX) = state.ax;
	UPT_X86_64_RIP(guest) = state.ip;
	UPT_X86_64_RFLAGS(guest) =
		(flags & ~UML_X86_RFLAGS_RESTORE_MASK) |
		(state.flags & UML_X86_RFLAGS_RESTORE_MASK) | 2;
	upt_x86_64_set_segment_selector(guest, 5, x86_32_fixup_rpl(state.gs));
	upt_x86_64_set_segment_selector(guest, 4, x86_32_fixup_rpl(state.fs));
	upt_x86_64_set_segment_selector(guest, 0, x86_32_fixup_rpl(state.es));
	upt_x86_64_set_segment_selector(guest, 3, x86_32_fixup_rpl(state.ds));
	upt_x86_64_set_segment_selector(guest, 1, state.cs | 3);
	upt_x86_64_set_segment_selector(guest, 2, state.ss | 3);
	if (restore_x86_32_fpstate(regs, state.fpstate))
		return 1;
	guest->svcr &= ~UML_X86_64_COMPAT_SYSCALL;
	PT_REGS_SYSCALL_NR(regs) = -1;
	return 0;
}

static int allocate_x86_32_signal_frame(unsigned long stack_top,
					 size_t frame_size,
					 void __user **frame_out,
					 struct uml_x86_32_xstate __user **fpstate_out)
{
	unsigned long frame_address;
	unsigned long frame_end;
	unsigned long fpstate_address;
	unsigned long fxsave_address;

	if (stack_top < frame_size + UML_X86_32_XSTATE_FRAME_SIZE + 64)
		return 1;
	fxsave_address = round_down(stack_top -
		UML_X86_64_XSTATE_FRAME_SIZE, 64);
	if (fxsave_address < UML_X86_32_FSAVE_HEADER_SIZE)
		return 1;
	fpstate_address = fxsave_address - UML_X86_32_FSAVE_HEADER_SIZE;
	if (fpstate_address < frame_size + 16)
		return 1;
	frame_address = fpstate_address - frame_size;
	frame_address = ((frame_address + 4) & ~15UL) - 4;
	frame_end = fxsave_address + UML_X86_64_XSTATE_FRAME_SIZE;
	if (frame_end < frame_address ||
	    !access_ok((void __user *)frame_address,
		       frame_end - frame_address))
		return 1;
	*frame_out = (void __user *)frame_address;
	*fpstate_out = (void __user *)fpstate_address;
	return 0;
}

static int x86_32_signal_restorer(struct ksignal *ksig,
				  unsigned long fallback,
				  u32 *restorer_out)
{
	unsigned long restorer = fallback;

	if (ksig->ka.sa.sa_flags & SA_RESTORER)
		restorer = (unsigned long)ksig->ka.sa.sa_restorer;
	if (restorer > U32_MAX)
		return 1;
	*restorer_out = restorer;
	return 0;
}

static void enter_x86_32_signal_handler(struct ksignal *ksig,
					struct pt_regs *regs,
					unsigned long frame,
					unsigned long info,
					unsigned long context)
{
	struct uml_pt_regs *guest = &regs->regs;

	clear_x86_64_fpstate(guest);
	upt_x86_32_set_task_mode(guest, 1);
	upt_x86_64_set_segment_selector(guest, 0, UML_X86_32_USER_DS);
	upt_x86_64_set_segment_selector(guest, 1, UML_X86_32_USER_CS);
	upt_x86_64_set_segment_selector(guest, 2, UML_X86_32_USER_DS);
	upt_x86_64_set_segment_selector(guest, 3, UML_X86_32_USER_DS);
	guest->svcr &= ~UML_X86_64_COMPAT_SYSCALL;
	UPT_X86_64(guest, UML_X86_64_RSP) = frame;
	UPT_X86_64_RIP(guest) = (unsigned long)ksig->ka.sa.sa_handler;
	UPT_X86_64(guest, UML_X86_64_RAX) = ksig->sig;
	UPT_X86_64(guest, UML_X86_64_RDX) = info;
	UPT_X86_64(guest, UML_X86_64_RCX) = context;
	UPT_X86_64_RFLAGS(guest) &=
		~(UML_X86_64_RFLAGS_TF | UML_X86_64_RFLAGS_DF |
		  UML_X86_64_RFLAGS_RF);
}

static int setup_x86_32_legacy_signal_stack(unsigned long stack_top,
					    struct ksignal *ksig,
					    struct pt_regs *regs,
					    sigset_t *mask)
{
	static const u8 retcode[8] = {
		0x58, 0xb8, UML_X86_32_NR_SIGRETURN, 0, 0, 0, 0xcd, 0x80,
	};
	struct uml_x86_32_sigframe __user *frame;
	struct uml_x86_32_xstate __user *fpstate;
	void __user *frame_pointer;
	u32 restorer;
	int error = 0;

	if (allocate_x86_32_signal_frame(stack_top, sizeof(*frame),
					 &frame_pointer, &fpstate))
		return 1;
	frame = frame_pointer;
	if ((unsigned long)frame > U32_MAX ||
	    (unsigned long)ksig->ka.sa.sa_handler > U32_MAX ||
	    x86_32_signal_restorer(ksig,
		(unsigned long)&frame->retcode, &restorer))
		return 1;

	error |= put_user(restorer, &frame->pretcode);
	error |= put_user(ksig->sig, &frame->signal);
	error |= save_x86_32_fpstate(fpstate, regs);
	error |= save_x86_32_mcontext(&frame->context, regs,
		mask->sig[0], (unsigned long)fpstate);
	error |= put_user((u32)(mask->sig[0] >> 32), &frame->extra_mask);
	error |= copy_to_user(frame->retcode, retcode, sizeof(retcode));
	if (error)
		return error;

	enter_x86_32_signal_handler(ksig, regs, (unsigned long)frame, 0, 0);
	return 0;
}

static int setup_x86_32_rt_signal_stack(unsigned long stack_top,
					struct ksignal *ksig,
					struct pt_regs *regs,
					sigset_t *mask)
{
	static const u8 retcode[8] = {
		0xb8, UML_X86_32_NR_RT_SIGRETURN, 0, 0, 0, 0xcd, 0x80, 0,
	};
	struct uml_x86_32_rt_sigframe __user *frame;
	struct uml_x86_32_xstate __user *fpstate;
	void __user *frame_pointer;
	u32 restorer;
	int error = 0;

	if (allocate_x86_32_signal_frame(stack_top, sizeof(*frame),
					 &frame_pointer, &fpstate))
		return 1;
	frame = frame_pointer;
	if ((unsigned long)frame > U32_MAX ||
	    (unsigned long)ksig->ka.sa.sa_handler > U32_MAX ||
	    x86_32_signal_restorer(ksig,
		(unsigned long)&frame->retcode, &restorer))
		return 1;

	error |= put_user(restorer, &frame->pretcode);
	error |= put_user(ksig->sig, &frame->signal);
	error |= put_user((u32)(unsigned long)&frame->info,
			  &frame->siginfo_pointer);
	error |= put_user((u32)(unsigned long)&frame->context,
			  &frame->ucontext_pointer);
	error |= copy_siginfo_to_user32(&frame->info, &ksig->info);
	error |= put_user(UML_X86_64_UC_FP_XSTATE, &frame->context.flags);
	error |= put_user(0, &frame->context.link);
	error |= __compat_save_altstack(&frame->context.stack,
		UPT_X86_64(&regs->regs, UML_X86_64_RSP));
	error |= put_compat_sigset(&frame->context.sigmask, mask,
				   sizeof(frame->context.sigmask));
	error |= save_x86_32_fpstate(fpstate, regs);
	error |= save_x86_32_mcontext(&frame->context.mcontext, regs,
		mask->sig[0], (unsigned long)fpstate);
	error |= copy_to_user(frame->retcode, retcode, sizeof(retcode));
	if (error)
		return error;

	enter_x86_32_signal_handler(ksig, regs, (unsigned long)frame,
		(unsigned long)&frame->info, (unsigned long)&frame->context);
	return 0;
}

static int setup_x86_32_signal_stack(unsigned long stack_top,
				     struct ksignal *ksig,
				     struct pt_regs *regs, sigset_t *mask)
{
	if (ksig->ka.sa.sa_flags & SA_SIGINFO)
		return setup_x86_32_rt_signal_stack(stack_top, ksig, regs, mask);
	return setup_x86_32_legacy_signal_stack(stack_top, ksig, regs, mask);
}

static int
save_x86_64_mcontext(struct uml_x86_64_sigcontext __user *context,
		     struct pt_regs *regs, unsigned long oldmask,
		     unsigned long fpstate)
{
	struct uml_x86_64_sigcontext state = { };
	struct uml_pt_regs *guest = &regs->regs;

	state.r8 = UPT_X86_64(guest, UML_X86_64_R8);
	state.r9 = UPT_X86_64(guest, UML_X86_64_R9);
	state.r10 = UPT_X86_64(guest, UML_X86_64_R10);
	state.r11 = UPT_X86_64(guest, UML_X86_64_R11);
	state.r12 = UPT_X86_64(guest, UML_X86_64_R12);
	state.r13 = UPT_X86_64(guest, UML_X86_64_R13);
	state.r14 = UPT_X86_64(guest, UML_X86_64_R14);
	state.r15 = UPT_X86_64(guest, UML_X86_64_R15);
	state.di = UPT_X86_64(guest, UML_X86_64_RDI);
	state.si = UPT_X86_64(guest, UML_X86_64_RSI);
	state.bp = UPT_X86_64(guest, UML_X86_64_RBP);
	state.bx = UPT_X86_64(guest, UML_X86_64_RBX);
	state.dx = UPT_X86_64(guest, UML_X86_64_RDX);
	state.ax = UPT_X86_64(guest, UML_X86_64_RAX);
	state.cx = UPT_X86_64(guest, UML_X86_64_RCX);
	state.sp = UPT_X86_64(guest, UML_X86_64_RSP);
	state.ip = UPT_X86_64_RIP(guest);
	state.flags = UPT_X86_64_RFLAGS(guest);
	state.cs = UML_X86_64_USER_CS;
	state.ss = UML_X86_64_USER_SS;
	state.err = guest->faultinfo.error_code;
	state.trapno = guest->faultinfo.trap_no;
	state.oldmask = oldmask;
	state.cr2 = guest->faultinfo.cr2;
	state.fpstate = fpstate;
	return copy_to_user(context, &state, sizeof(state));
}

static int
restore_x86_64_mcontext(struct pt_regs *regs,
			struct uml_x86_64_sigcontext __user *context)
{
	struct uml_x86_64_sigcontext state;
	struct uml_pt_regs *guest = &regs->regs;
	unsigned long flags = UPT_X86_64_RFLAGS(guest);

	if (copy_from_user(&state, context, sizeof(state)))
		return 1;
	UPT_X86_64(guest, UML_X86_64_R8) = state.r8;
	UPT_X86_64(guest, UML_X86_64_R9) = state.r9;
	UPT_X86_64(guest, UML_X86_64_R10) = state.r10;
	UPT_X86_64(guest, UML_X86_64_R11) = state.r11;
	UPT_X86_64(guest, UML_X86_64_R12) = state.r12;
	UPT_X86_64(guest, UML_X86_64_R13) = state.r13;
	UPT_X86_64(guest, UML_X86_64_R14) = state.r14;
	UPT_X86_64(guest, UML_X86_64_R15) = state.r15;
	UPT_X86_64(guest, UML_X86_64_RDI) = state.di;
	UPT_X86_64(guest, UML_X86_64_RSI) = state.si;
	UPT_X86_64(guest, UML_X86_64_RBP) = state.bp;
	UPT_X86_64(guest, UML_X86_64_RBX) = state.bx;
	UPT_X86_64(guest, UML_X86_64_RDX) = state.dx;
	UPT_X86_64(guest, UML_X86_64_RAX) = state.ax;
	UPT_X86_64(guest, UML_X86_64_RCX) = state.cx;
	UPT_X86_64(guest, UML_X86_64_RSP) = state.sp;
	UPT_X86_64_RIP(guest) = state.ip;
	UPT_X86_64_RFLAGS(guest) =
		(flags & ~UML_X86_RFLAGS_RESTORE_MASK) |
		(state.flags & UML_X86_RFLAGS_RESTORE_MASK) | 2;
	if ((state.cs | 3) != UML_X86_64_USER_CS ||
	    (state.ss | 3) != UML_X86_64_USER_SS)
		return 1;
	upt_x86_64_set_segment_selector(guest, 1, state.cs | 3);
	upt_x86_64_set_segment_selector(guest, 2, state.ss | 3);
	if (restore_x86_64_fpstate(regs, state.fpstate,
				    UML_X86_64_XSTATE_FRAME_SIZE))
		return 1;
	guest->svcr &= ~UML_X86_64_COMPAT_SYSCALL;
	PT_REGS_SYSCALL_NR(regs) = -1;
	return 0;
}

static int setup_x86_64_signal_stack(unsigned long stack_top,
				     struct ksignal *ksig,
				     struct pt_regs *regs, sigset_t *mask)
{
	struct uml_x86_64_rt_sigframe __user *frame;
	struct uml_x86_64_xstate __user *fpstate;
	unsigned long frame_end;
	unsigned long restorer;
	int error = 0;

	if (stack_top < 128 + UML_X86_64_XSTATE_FRAME_SIZE)
		return 1;
	fpstate = (void __user *)round_down(stack_top - 128 -
		UML_X86_64_XSTATE_FRAME_SIZE, 64);
	frame = (void __user *)((unsigned long)fpstate - sizeof(*frame));
	frame = (void __user *)round_down((unsigned long)frame, 16);
	frame = (void __user *)((unsigned long)frame - 8);
	frame_end = (unsigned long)fpstate + UML_X86_64_XSTATE_FRAME_SIZE;
	if (frame_end < (unsigned long)frame ||
	    !access_ok(frame, frame_end - (unsigned long)frame))
		return 1;

	if (ksig->ka.sa.sa_flags & SA_RESTORER)
		restorer = (unsigned long)ksig->ka.sa.sa_restorer;
#ifdef UML_HOST_DARWIN
	else
		restorer = UML_DARWIN_SIGRETURN_TRAMPOLINE;
#else
	else
		return 1;
#endif

	error |= put_user(restorer, &frame->pretcode);
	error |= put_user(UML_X86_64_UC_FP_XSTATE |
			  UML_X86_64_UC_SIGCONTEXT_SS |
			  UML_X86_64_UC_STRICT_RESTORE_SS,
			  &frame->uc.uc_flags);
	error |= put_user(0, &frame->uc.uc_link);
	error |= __save_altstack(&frame->uc.uc_stack,
		UPT_X86_64(&regs->regs, UML_X86_64_RSP));
	error |= __copy_to_user(&frame->uc.uc_sigmask, mask, sizeof(*mask));
	error |= save_x86_64_fpstate(fpstate, regs,
				  UML_X86_64_XSTATE_FRAME_SIZE);
	error |= save_x86_64_mcontext(&frame->uc.uc_mcontext, regs,
		mask->sig[0], (unsigned long)fpstate);
	if (ksig->ka.sa.sa_flags & SA_SIGINFO)
		error |= copy_siginfo_to_user(&frame->info, &ksig->info);
	if (error)
		return error;

	clear_x86_64_fpstate(&regs->regs);
	upt_x86_64_set_segment_selector(&regs->regs, 1, UML_X86_64_USER_CS);
	upt_x86_64_set_segment_selector(&regs->regs, 2, UML_X86_64_USER_SS);
	regs->regs.svcr &= ~UML_X86_64_COMPAT_SYSCALL;
	UPT_X86_64(&regs->regs, UML_X86_64_RDI) = ksig->sig;
	UPT_X86_64(&regs->regs, UML_X86_64_RSI) =
		(unsigned long)&frame->info;
	UPT_X86_64(&regs->regs, UML_X86_64_RDX) =
		(unsigned long)&frame->uc;
	UPT_X86_64(&regs->regs, UML_X86_64_RAX) = 0;
	UPT_X86_64(&regs->regs, UML_X86_64_RSP) = (unsigned long)frame;
	UPT_X86_64_RIP(&regs->regs) =
		(unsigned long)ksig->ka.sa.sa_handler;
	UPT_X86_64_RFLAGS(&regs->regs) &=
		~(UML_X86_64_RFLAGS_TF | UML_X86_64_RFLAGS_DF |
		  UML_X86_64_RFLAGS_RF);
	return 0;
}

int setup_signal_stack_si(unsigned long stack_top, struct ksignal *ksig,
			  struct pt_regs *regs, sigset_t *mask)
{
	if (test_thread_flag(TIF_32BIT))
		return setup_x86_32_signal_stack(stack_top, ksig, regs, mask);
	return setup_x86_64_signal_stack(stack_top, ksig, regs, mask);
}

SYSCALL_DEFINE0(rt_sigreturn)
{
	struct pt_regs *regs = current_pt_regs();
	struct uml_x86_64_rt_sigframe __user *frame;
	unsigned long sp = UPT_X86_64(&regs->regs, UML_X86_64_RSP);
	sigset_t set;

	frame = (void __user *)(sp - sizeof(unsigned long));
	if (!access_ok(frame, sizeof(*frame)))
		goto bad_frame;
	if (copy_from_user(&set, &frame->uc.uc_sigmask, sizeof(set)))
		goto bad_frame;
	set_current_blocked(&set);
	if (restore_x86_64_mcontext(regs, &frame->uc.uc_mcontext))
		goto bad_frame;
	if (restore_altstack(&frame->uc.uc_stack))
		goto bad_frame;

	return PT_REGS_SYSCALL_RET(regs);

bad_frame:
	force_sig(SIGSEGV);
	return 0;
}

asmlinkage long
uml_x86_32_rt_sigreturn(unsigned long unused0, unsigned long unused1,
			unsigned long unused2, unsigned long unused3,
			unsigned long unused4, unsigned long unused5)
{
	struct pt_regs *regs = current_pt_regs();
	unsigned long sp = UPT_X86_64(&regs->regs, UML_X86_64_RSP);
	struct uml_x86_32_rt_sigframe __user *frame;
	sigset_t set;

	(void)unused0;
	(void)unused1;
	(void)unused2;
	(void)unused3;
	(void)unused4;
	(void)unused5;
	if (sp < sizeof(u32))
		goto bad_frame;
	frame = (void __user *)(sp - sizeof(u32));
	if (!access_ok(frame, sizeof(*frame)) ||
	    get_compat_sigset(&set, &frame->context.sigmask))
		goto bad_frame;
	set_current_blocked(&set);
	if (restore_x86_32_mcontext(regs, &frame->context.mcontext) ||
	    compat_restore_altstack(&frame->context.stack))
		goto bad_frame;
	return PT_REGS_SYSCALL_RET(regs);

bad_frame:
	force_sig(SIGSEGV);
	return 0;
}

asmlinkage long
uml_x86_32_sigreturn(unsigned long unused0, unsigned long unused1,
		     unsigned long unused2, unsigned long unused3,
		     unsigned long unused4, unsigned long unused5)
{
	struct pt_regs *regs = current_pt_regs();
	unsigned long sp = UPT_X86_64(&regs->regs, UML_X86_64_RSP);
	struct uml_x86_32_sigframe __user *frame;
	sigset_t set;
	u32 low, high;

	(void)unused0;
	(void)unused1;
	(void)unused2;
	(void)unused3;
	(void)unused4;
	(void)unused5;
	if (sp < 2 * sizeof(u32))
		goto bad_frame;
	frame = (void __user *)(sp - 2 * sizeof(u32));
	if (!access_ok(frame, sizeof(*frame)) ||
	    get_user(low, &frame->context.oldmask) ||
	    get_user(high, &frame->extra_mask))
		goto bad_frame;
	sigemptyset(&set);
	set.sig[0] = ((u64)high << 32) | low;
	set_current_blocked(&set);
	if (restore_x86_32_mcontext(regs, &frame->context))
		goto bad_frame;
	return PT_REGS_SYSCALL_RET(regs);

bad_frame:
	force_sig(SIGSEGV);
	return 0;
}
