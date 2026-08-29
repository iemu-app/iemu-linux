// SPDX-License-Identifier: GPL-2.0

#include <linux/cache.h>
#include <linux/linkage.h>
#include <linux/sys.h>
#include <asm/syscall.h>
#include <asm/unistd.h>

extern asmlinkage long sys_ni_syscall(unsigned long, unsigned long,
		unsigned long, unsigned long, unsigned long, unsigned long);

/* UML cannot grant x86 I/O-port privilege, and arch_prctl is handled before
 * table dispatch because its state belongs to the translated register file.
 */
#define sys_iopl sys_ni_syscall
#define sys_ioperm sys_ni_syscall
#define sys_arch_prctl sys_ni_syscall

#define __SYSCALL_NORETURN __SYSCALL
#define __SYSCALL(nr, sym) \
	extern asmlinkage long sym(unsigned long, unsigned long, unsigned long, \
		unsigned long, unsigned long, unsigned long);
#include "x86_syscalls_64.h"
#undef __SYSCALL

#define __SYSCALL(nr, sym) [nr] = sym,
const sys_call_ptr_t
uml_x86_64_sys_call_table[UML_X86_64_NR_SYSCALLS] ____cacheline_aligned = {
#include "x86_syscalls_64.h"
};
#undef __SYSCALL
#undef __SYSCALL_NORETURN
