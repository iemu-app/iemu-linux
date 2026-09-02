// SPDX-License-Identifier: GPL-2.0
/*
 * Copyright (C) 2002 - 2007 Jeff Dike (jdike@{addtoit,linux.intel}.com)
 */

#include <linux/kernel.h>
#include <linux/ptrace.h>
#include <linux/seccomp.h>
#include <linux/syscall_user_dispatch.h>
#include <kern_util.h>
#include <sysdep/ptrace.h>
#include <sysdep/ptrace_user.h>
#include <linux/time-internal.h>
#include <asm/syscall.h>
#include <asm/unistd.h>
#include <asm/delay.h>

/*
 * A port with more than one syscall ABI defines these in asm/syscall.h:
 *
 *   UML_SYSCALL_TABLE(r)		the table of the task's current ABI
 *   UML_SYSCALL_COUNT(r)		its number of entries
 *   UML_SYSCALL_SCHED_YIELD(r)		its sched_yield number
 *   UML_SYSCALL_OUT_OF_TABLE(r, nr)	the result for a number past the
 *					table (ARM's private syscalls)
 *
 * Each takes the task's struct uml_pt_regs.
 *
 * The number itself comes from UPT_SYSCALL_ARCH_NR().
 */
#ifndef UML_SYSCALL_TABLE
#define UML_SYSCALL_TABLE(r) sys_call_table
#define UML_SYSCALL_COUNT(r) __NR_syscalls
#define UML_SYSCALL_SCHED_YIELD(r) __NR_sched_yield
#define UML_SYSCALL_OUT_OF_TABLE(r, nr) (-ENOSYS)
#endif

#ifndef UPT_SYSCALL_ARCH_NR
#define UPT_SYSCALL_ARCH_NR(regs) PT_SYSCALL_NR((regs)->gp)
#endif

/*
 * A port whose first argument register is also its return register (arm64's
 * x0) defines these in sysdep/ptrace.h, so that the register holds the
 * argument for as long as the task is stopped at the system call's entry:
 * a tracer reads it there, and what it writes there is what the call gets.
 *
 *   UPT_SYSCALL_PRESET_ENOSYS(r)	whether the return register holds
 *					-ENOSYS until the call sets it, as it
 *					does on x86 (the default)
 *   UPT_SYSCALL_REPORT_ENOSYS(r, nr)	whether a number the kernel has no
 *					call for returns -ENOSYS here, because
 *					nothing preset it (the default is no)
 *
 * The number -1 is the one a tracer or seccomp sets to skip a call and leave
 * the return register as it is, so such a port presets it for -1 alone.
 */
#ifndef UPT_SYSCALL_PRESET_ENOSYS
#define UPT_SYSCALL_PRESET_ENOSYS(r) 1
#endif
#ifndef UPT_SYSCALL_REPORT_ENOSYS
#define UPT_SYSCALL_REPORT_ENOSYS(r, nr) 0
#endif

void handle_syscall(struct uml_pt_regs *r)
{
	struct pt_regs *regs = container_of(r, struct pt_regs, regs);
	int syscall;
	bool compat;

	/* Initialize the syscall number and default return value. */
	UPT_SYSCALL_NR(r) = UPT_SYSCALL_ARCH_NR(r);
	if (UPT_SYSCALL_PRESET_ENOSYS(r))
		PT_REGS_SET_SYSCALL_RETURN(regs, -ENOSYS);
	if (test_syscall_work(SYSCALL_USER_DISPATCH) &&
	    syscall_user_dispatch(regs)) {
		current->syscall_dispatch.on_dispatch = false;
		return;
	}

	if (syscall_trace_enter(regs))
		goto out;

	/* Do the seccomp check after ptrace; failures should be fast. */
	if (secure_computing() == -1)
		goto out;

	syscall = UPT_SYSCALL_NR(r);
	compat = UPT_X86_64_COMPAT_SYSCALL(r);
	if (!compat) {
		long result;

		if (uml_x86_64_special_syscall(r, &result)) {
			PT_REGS_SET_SYSCALL_RETURN(regs, result);
			goto out;
		}
	}
	if ((!compat && syscall == 158) || (compat && syscall == 384)) {
		PT_REGS_SET_SYSCALL_RETURN(regs, uml_x86_64_arch_prctl(r));
		goto out;
	}

	/*
	 * If no time passes, then sched_yield may not actually yield, causing
	 * broken spinlock implementations in userspace (ASAN) to hang for long
	 * periods of time. Advance the time-travel clock a bit so sched_yield()
	 * in a loop (like ping does for small intervals) also works correctly.
	 */
	if ((time_travel_mode == TT_MODE_INFCPU ||
	     time_travel_mode == TT_MODE_EXTERNAL) &&
	    syscall == UML_SYSCALL_SCHED_YIELD(r))
		time_travel_ndelay(1000);

	if (syscall >= UML_SYSCALL_COUNT(r)) {
		PT_REGS_SET_SYSCALL_RETURN(regs,
					   UML_SYSCALL_OUT_OF_TABLE(r, syscall));
	} else if (syscall >= 0) {
		unsigned long ret;
		const sys_call_ptr_t *table = UML_SYSCALL_TABLE(r);

		ret = (*table[syscall])(UPT_SYSCALL_ARG1(&regs->regs),
					UPT_SYSCALL_ARG2(&regs->regs),
					UPT_SYSCALL_ARG3(&regs->regs),
					UPT_SYSCALL_ARG4(&regs->regs),
					UPT_SYSCALL_ARG5(&regs->regs),
					UPT_SYSCALL_ARG6(&regs->regs));
		if ((!compat && UPT_SYSCALL_NR(r) == 63) ||
		    (compat && UPT_SYSCALL_NR(r) == 122))
			ret = uml_x86_64_fixup_uname(r, ret);

		PT_REGS_SET_SYSCALL_RETURN(regs, ret);

		/*
		 * An error value here can be some form of -ERESTARTSYS
		 * and then we'd just loop. Make any error syscalls take
		 * some time, so that it won't just loop if something is
		 * not ready, and hopefully other things will make some
		 * progress.
		 */
		if (IS_ERR_VALUE(ret) &&
		    (time_travel_mode == TT_MODE_INFCPU ||
		     time_travel_mode == TT_MODE_EXTERNAL)) {
			um_udelay(1);
			schedule();
		}
	} else if (UPT_SYSCALL_REPORT_ENOSYS(r, syscall)) {
		PT_REGS_SET_SYSCALL_RETURN(regs, -ENOSYS);
	}

out:
	syscall_trace_leave(regs);
}
