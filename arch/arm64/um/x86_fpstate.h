/* SPDX-License-Identifier: GPL-2.0 */
#ifndef __UM_ARM64_X86_FPSTATE_H
#define __UM_ARM64_X86_FPSTATE_H

#include <linux/build_bug.h>
#include <linux/types.h>

struct uml_pt_regs;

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

#define UML_X86_64_FP_MARKER 0x58383634U
#define UML_X86_64_XFEATURE_X87 (1UL << 0)
#define UML_X86_64_XFEATURE_SSE (1UL << 1)
#define UML_X86_64_XFEATURE_AVX (1UL << 2)
#define UML_X86_64_XFEATURES (UML_X86_64_XFEATURE_X87 | \
	UML_X86_64_XFEATURE_SSE | UML_X86_64_XFEATURE_AVX)
#define UML_X86_64_XSTATE_SIZE sizeof(struct uml_x86_64_xstate)
#define UML_X86_64_MXCSR_MASK 0xffffU

static_assert(sizeof(struct uml_x86_64_fpstate) == 512);
static_assert(sizeof(struct uml_x86_64_xstate_header) == 64);
static_assert(sizeof(struct uml_x86_64_xstate) == 832);

/* Convert between the task's packed FP state and a standard-format XSAVE
 * image.  The signal frame and ptrace regsets share this conversion.
 */
void uml_x86_64_get_xstate(struct uml_pt_regs *guest,
			   struct uml_x86_64_xstate *state);
int uml_x86_64_set_xstate(struct uml_pt_regs *guest,
			  const struct uml_x86_64_xstate *state,
			  unsigned long present);

/* The i387 FSAVE image of an i386 task: its NT_PRFPREG regset and
 * PTRACE_GETFPREGS, and the head of its signal frame's FP state.  Linux
 * fills the upper halves of the control, status and tag words and of the
 * operand selector with ones.
 */
struct uml_x86_32_fsave {
	u32 cwd;
	u32 swd;
	u32 twd;
	u32 fip;
	u32 fcs;
	u32 foo;
	u32 fos;
	u32 st_space[20];
};

static_assert(sizeof(struct uml_x86_32_fsave) == 108);

/* As Linux's convert_from_fxsr() and convert_to_fxsr(): the tag word is
 * derived from the registers, and a write keeps the SSE and AVX state.
 */
void uml_x86_32_get_fsave(struct uml_pt_regs *guest,
			  struct uml_x86_32_fsave *fsave);
void uml_x86_32_set_fsave(struct uml_pt_regs *guest,
			  const struct uml_x86_32_fsave *fsave);

#endif
