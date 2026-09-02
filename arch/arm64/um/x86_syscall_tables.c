// SPDX-License-Identifier: GPL-2.0

#include <linux/cache.h>
#include <linux/linkage.h>
#include <linux/sys.h>
#include <asm/syscall.h>
#include <asm/unistd.h>
#include "x86_syscall_abi.h"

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

/* The generic compat layer supplies pointer and time structure translation.
 * x86-only entry points are replaced below by slice-owned adapters as they
 * operate on the translated register file or split i386 arguments.
 */
#define compat_sys_ia32_clone uml_x86_32_clone
#define compat_sys_ia32_fstat64 uml_x86_32_fstat64
#define compat_sys_ia32_fstatat64 uml_x86_32_fstatat64
#define compat_sys_ia32_lstat64 uml_x86_32_lstat64
#define compat_sys_ia32_mmap uml_x86_32_mmap
#define compat_sys_ia32_stat64 uml_x86_32_stat64
#define compat_sys_rt_sigreturn uml_x86_32_rt_sigreturn
#define compat_sys_sigreturn uml_x86_32_sigreturn
#define sys_epoll_ctl uml_x86_epoll_ctl
#define compat_sys_open uml_x86_32_open
#define compat_sys_openat uml_x86_32_openat
#define sys_fstat uml_x86_32_old_fstat
#define sys_get_thread_area uml_x86_32_get_thread_area
#define sys_ia32_fadvise64 uml_x86_32_fadvise64
#define sys_ia32_fadvise64_64 uml_x86_32_fadvise64_64
#define sys_ia32_fallocate uml_x86_32_fallocate
#define sys_ia32_ftruncate64 uml_x86_32_ftruncate64
#define sys_ia32_pread64 uml_x86_32_pread64
#define sys_ia32_pwrite64 uml_x86_32_pwrite64
#define sys_ia32_readahead uml_x86_32_readahead
#define sys_ia32_sync_file_range uml_x86_32_sync_file_range
#define sys_ia32_truncate64 uml_x86_32_truncate64
#define sys_lstat uml_x86_32_old_lstat
#define sys_set_thread_area uml_x86_32_set_thread_area
#define sys_stat uml_x86_32_old_stat

#define __SYSCALL_NORETURN __SYSCALL
#define __SYSCALL_COMPAT_NORETURN(nr, native, compat) __SYSCALL(nr, compat)
#define __SYSCALL_WITH_COMPAT(nr, native, compat) __SYSCALL(nr, compat)
#define __SYSCALL(nr, sym) \
	extern asmlinkage long sym(unsigned long, unsigned long, unsigned long, \
		unsigned long, unsigned long, unsigned long);
#include "x86_syscalls_32.h"
#undef __SYSCALL

#define __SYSCALL(nr, sym) [nr] = sym,
const sys_call_ptr_t
uml_x86_32_sys_call_table[UML_X86_32_NR_SYSCALLS] ____cacheline_aligned = {
#include "x86_syscalls_32.h"
};
#undef __SYSCALL
#undef __SYSCALL_WITH_COMPAT
#undef __SYSCALL_COMPAT_NORETURN
#undef __SYSCALL_NORETURN
