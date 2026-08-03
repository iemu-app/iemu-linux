// SPDX-License-Identifier: GPL-2.0

#include <linux/cache.h>
#include <linux/linkage.h>
#include <linux/sys.h>
#include <asm/syscall.h>
#include <asm/unistd.h>

extern asmlinkage long sys_ni_syscall(unsigned long, unsigned long,
		unsigned long, unsigned long, unsigned long, unsigned long);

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

int syscall_table_size = sizeof(sys_call_table);
