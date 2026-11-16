/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * The entries of an arm64 UML guest's vDSO.  Each is the plain system call
 * and returns its result as the call does, a negative errno included, which
 * is how arm64 Linux's own vDSO returns the call's failure to glibc and
 * bionic.  The guest has no counter a user program may read, so none reads
 * the time itself.
 *
 * Each entry carries call frame information, so an unwinder that stops in it
 * (a signal handler's backtrace, a profiler's sample, a debugger) finds the
 * caller's frame through the link register.
 */

#include <asm/unistd.h>

	.text

	.macro	vdso_entry name, nr
	.globl	\name
	.type	\name, %function
	.p2align 2
\name:
	.cfi_startproc
	mov	x8, #\nr
	svc	#0
	ret
	.cfi_endproc
	.size	\name, . - \name
	.endm

	vdso_entry __kernel_clock_gettime, __NR_clock_gettime
	vdso_entry __kernel_gettimeofday, __NR_gettimeofday
	vdso_entry __kernel_clock_getres, __NR_clock_getres
