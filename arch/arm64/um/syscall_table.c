// SPDX-License-Identifier: GPL-2.0

#include <linux/cache.h>
#include <linux/linkage.h>
#include <linux/sys.h>
#include <asm/syscall.h>
#include <asm/unistd.h>

extern asmlinkage long sys_ni_syscall(unsigned long, unsigned long,
		unsigned long, unsigned long, unsigned long, unsigned long);

#ifdef CONFIG_UML_ARM64_AARCH32
/* personality(PER_LINUX32) needs AArch32 (syscalls.c). */
#define sys_personality sys_arm64_personality
#endif
#define __SYSCALL_WITH_COMPAT(number, native, compat) __SYSCALL(number, native)
#define __SYSCALL(number, symbol) \
	extern asmlinkage long symbol(unsigned long, unsigned long, \
		unsigned long, unsigned long, unsigned long, unsigned long);
#include <asm/syscall_table_64.h>
#undef __SYSCALL

#define __SYSCALL(number, symbol) [number] = symbol,
const sys_call_ptr_t sys_call_table[__NR_syscalls] ____cacheline_aligned = {
	[0 ... __NR_syscalls - 1] = sys_ni_syscall,
#include <asm/syscall_table_64.h>
};
#undef __SYSCALL
#undef __SYSCALL_WITH_COMPAT
#undef sys_personality

int syscall_table_size = sizeof(sys_call_table);

#ifdef CONFIG_UML_ARM64_AARCH32
/*
 * The AArch32 table.  Like arm64 Linux's, it takes the compat_sys_* name of
 * every call that has one; the arguments are r0-r5, zero-extended.
 */
#define __SYSCALL_WITH_COMPAT(number, native, compat) \
	__SYSCALL(number, compat)
#define __SYSCALL(number, symbol) \
	extern asmlinkage long symbol(unsigned long, unsigned long, \
		unsigned long, unsigned long, unsigned long, unsigned long);
#include <asm/syscall_table_32.h>
#undef __SYSCALL

#define __SYSCALL(number, symbol) [number] = symbol,
const sys_call_ptr_t compat_sys_call_table[__NR_compat32_syscalls]
	____cacheline_aligned = {
	[0 ... __NR_compat32_syscalls - 1] = sys_ni_syscall,
#include <asm/syscall_table_32.h>
};
#endif
