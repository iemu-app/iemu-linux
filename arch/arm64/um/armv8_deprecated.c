// SPDX-License-Identifier: GPL-2.0-only
/*
 * The deprecated AArch32 instructions of arm64 Linux's armv8_deprecated.c
 * that this port has: the CP15 barrier operations and SWP and SWPB.
 *
 * CP15 barriers (mcr p15, 0, Rt, c7, c10, 4 and 5, and c7, c5, 4): arm64
 * Linux emulates them by default (abi.cp15_barrier is 1), or lets the
 * hardware execute them (2) when SCTLR_EL1.CP15BEN is set, or makes them
 * UNDEFINED (0).  The engines execute a barrier, so 1 and 2 behave alike;
 * the kernel passes whether the value is non-zero as
 * DARWIN_UML_DISPATCH_A32_CP15BEN, and a task which runs one with the
 * switch off gets SIGILL.
 *
 * SWP and SWPB: the engines raise the undefined-instruction event for the
 * word whatever its condition.  abi.swp is 0 (SIGILL) by default, as
 * natively, and 1 makes the kernel emulate them on that event with arm64
 * Linux's semantics.  The exchange is one atomic operation on the page the
 * task sees, so it is atomic against load-exclusive/store-exclusive pairs
 * and atomic instructions on other vCPUs.  An access that fails raises
 * SIGSEGV with the pc left at the instruction, an unaligned SWP included,
 * and a failing condition retires the instruction without touching anything.
 * A word that names the pc as Rt, Rt2 or Rn is UNPREDICTABLE, which this
 * port makes UNDEFINED: arm64 Linux uses an unrelated host register there.
 *
 * SETEND is UNDEFINED, which native arm64 Linux makes it on a CPU without
 * mixed-endian EL0: there is none.  It has no switch.
 */

#include <linux/init.h>
#include <linux/mm.h>
#include <linux/perf_event.h>
#include <linux/ratelimit.h>
#include <linux/sched.h>
#include <linux/sched/signal.h>
#include <linux/sysctl.h>
#include <linux/uaccess.h>
#include <asm/aarch32.h>
#include <asm/ptrace.h>

#define CREATE_TRACE_POINTS
#include "trace-events-emulation.h"

static int cp15_barrier = 1;
static int cp15_barrier_max = 2;
/* abi.swp: 0 leaves SWP and SWPB UNDEFINED, 1 emulates them. */
static int swp;

int uml_arm64_cp15_barrier_enabled(void)
{
	return READ_ONCE(cp15_barrier) != 0;
}

static const struct ctl_table abi_table[] = {
	{
		.procname	= "cp15_barrier",
		.data		= &cp15_barrier,
		.maxlen		= sizeof(int),
		.mode		= 0644,
		.proc_handler	= proc_dointvec_minmax,
		.extra1		= SYSCTL_ZERO,
		.extra2		= &cp15_barrier_max,
	},
	{
		.procname	= "swp",
		.data		= &swp,
		.maxlen		= sizeof(int),
		.mode		= 0644,
		.proc_handler	= proc_dointvec_minmax,
		.extra1		= SYSCTL_ZERO,
		.extra2		= SYSCTL_ONE,
	},
};

static int __init uml_arm64_deprecated_init(void)
{
	register_sysctl_init("abi", abi_table);
	return 0;
}
core_initcall(uml_arm64_deprecated_init);

/*
 * Whether the flags of an AArch32 pstate satisfy a condition field other
 * than 0xf: arm64 Linux's aarch32_opcode_cond_checks, which lives in
 * arch/arm64/kernel/traps.c, a file this port does not build.
 */
static bool aarch32_condition_passed(u32 cond, unsigned long pstate)
{
	bool n = pstate & PSR_AA32_N_BIT;
	bool z = pstate & PSR_AA32_Z_BIT;
	bool c = pstate & PSR_AA32_C_BIT;
	bool v = pstate & PSR_AA32_V_BIT;
	bool passed;

	switch (cond >> 1) {
	case 0:				/* EQ, NE */
		passed = z;
		break;
	case 1:				/* CS, CC */
		passed = c;
		break;
	case 2:				/* MI, PL */
		passed = n;
		break;
	case 3:				/* VS, VC */
		passed = v;
		break;
	case 4:				/* HI, LS */
		passed = c && !z;
		break;
	case 5:				/* GE, LT */
		passed = n == v;
		break;
	case 6:				/* GT, LE */
		passed = !z && n == v;
		break;
	default:			/* AL */
		return true;
	}
	return (cond & 1) ? !passed : passed;
}

/* SWP{<c>} Rt, Rt2, [Rn] and SWPB{<c>} Rt, Rt2, [Rn]; bits 11:8 are zero. */
#define A32_SWP_MASK		0x0fb00ff0
#define A32_SWP_VALUE		0x01000090
/* Bit 22 selects SWPB. */
#define A32_SWPB		(1U << 22)

/*
 * SIGSEGV for the access arm64_notify_segfault() refuses, with its code:
 * SEGV_ACCERR when any mapping lies at or above the address (find_vma() does
 * not mean "contains"), SEGV_MAPERR when none does.  The frame's fault
 * address and error code stay zero, as arm64_notify_die() leaves them, and
 * the pc stays at the instruction.
 */
static int swp_segfault(struct uml_pt_regs *regs, unsigned long address)
{
	struct mm_struct *mm = current->mm;
	int code;

	mmap_read_lock(mm);
	code = find_vma(mm, address) ? SEGV_ACCERR : SEGV_MAPERR;
	mmap_read_unlock(mm);

	memset(&regs->faultinfo, 0, sizeof(regs->faultinfo));
	current->thread.arch.faultinfo = regs->faultinfo;
	force_sig_fault(SIGSEGV, code, (void __user *)address);
	return UML_ARM64_A32_SIGNALLED;
}

/*
 * Exchange Rt2 with the word or byte at [Rn] in one atomic operation and
 * leave the old contents in Rt, as arm64 Linux's swp_handler() does.  One
 * atomic exchange cannot fail, so there is no retry loop and no way to retire
 * an exchange that did not happen.  Rt, Rt2 or Rn as the pc is UNPREDICTABLE
 * and made UNDEFINED, whatever the condition.  Rn equal to Rt or Rt2 is
 * UNPREDICTABLE too and runs as arm64 Linux runs it: the address and the data
 * are read before Rt is written.
 */
static int swp_emulate(struct uml_pt_regs *regs, u32 insn)
{
	u32 cond = insn >> 28;
	unsigned int rn = (insn >> 16) & 0xf;
	unsigned int rt = (insn >> 12) & 0xf;
	unsigned int rt2 = insn & 0xf;
	bool byte = insn & A32_SWPB;
	u32 address, data;

	if (cond == 0xf || rn == 15 || rt == 15 || rt2 == 15)
		return UML_ARM64_A32_UNDEFINED;

	perf_sw_event(PERF_COUNT_SW_EMULATION_FAULTS, 1,
		      container_of(regs, struct pt_regs, regs), UPT_IP(regs));

	if (aarch32_condition_passed(cond, UPT_PSTATE(regs))) {
		address = (u32)UPT_X(regs, rn);
		data = (u32)UPT_X(regs, rt2);

		/* An unaligned SWP is not permitted; SWPB has no alignment. */
		if ((!byte && (address & 3)) ||
		    uml_xchg_user((void __user *)(unsigned long)address,
				  byte ? 1 : 4, &data))
			return swp_segfault(regs, address);
		UPT_X(regs, rt) = data;
	}

	trace_instruction_emulation(byte ? "swpb" : "swp", UPT_IP(regs));
	pr_warn_ratelimited("\"%s\" (%ld) uses obsolete SWP{B} instruction at 0x%llx\n",
			    current->comm, (unsigned long)current->pid,
			    (unsigned long long)UPT_IP(regs));
	UPT_IP(regs) += 4;
	return UML_ARM64_A32_RETIRED;
}

int uml_arm64_aarch32_emulate(struct uml_pt_regs *regs)
{
	u32 insn;

	/* A write of the switch can race with an event; read it once. */
	if (!READ_ONCE(swp))
		return UML_ARM64_A32_UNDEFINED;
	/* SWP and SWPB exist in ARM state only. */
	if (UPT_PSTATE(regs) & PSR_AA32_T_BIT)
		return UML_ARM64_A32_UNDEFINED;
	if (get_user(insn, (u32 __user *)UPT_IP(regs)))
		return UML_ARM64_A32_UNDEFINED;
	if ((insn & A32_SWP_MASK) != A32_SWP_VALUE)
		return UML_ARM64_A32_UNDEFINED;
	return swp_emulate(regs, insn);
}
