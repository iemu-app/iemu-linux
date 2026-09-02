/* SPDX-License-Identifier: GPL-2.0 */
#ifndef __UM_ARM64_X86_SYSCALL_ABI_H
#define __UM_ARM64_X86_SYSCALL_ABI_H

#include <linux/linkage.h>
#include <linux/fcntl.h>
#include <linux/types.h>

/* x86 and arm64 assign these open flags to different bits. */
#define UML_X86_O_DIRECT	00040000ULL
#define UML_X86_O_LARGEFILE	00100000ULL
#define UML_X86_O_DIRECTORY	00200000ULL
#define UML_X86_O_NOFOLLOW	00400000ULL
#define UML_X86_OPEN_ARCH_MASK	00740000ULL

static inline u64 uml_x86_to_native_open_flags(u64 x86_flags)
{
	u64 flags = x86_flags & ~UML_X86_OPEN_ARCH_MASK;

	if (x86_flags & UML_X86_O_DIRECT)
		flags |= O_DIRECT;
	if (x86_flags & UML_X86_O_LARGEFILE)
		flags |= O_LARGEFILE;
	if (x86_flags & UML_X86_O_DIRECTORY)
		flags |= O_DIRECTORY;
	if (x86_flags & UML_X86_O_NOFOLLOW)
		flags |= O_NOFOLLOW;
	return flags;
}

static inline u64 uml_native_to_x86_open_flags(u64 native_flags)
{
	u64 flags = native_flags & ~UML_X86_OPEN_ARCH_MASK;

	if (native_flags & O_DIRECT)
		flags |= UML_X86_O_DIRECT;
	if (native_flags & O_LARGEFILE)
		flags |= UML_X86_O_LARGEFILE;
	if (native_flags & O_DIRECTORY)
		flags |= UML_X86_O_DIRECTORY;
	if (native_flags & O_NOFOLLOW)
		flags |= UML_X86_O_NOFOLLOW;
	return flags;
}

#define UML_X86_32_SYSCALL_ADAPTER(name) \
	asmlinkage long name(unsigned long, unsigned long, unsigned long, \
		unsigned long, unsigned long, unsigned long)
UML_X86_32_SYSCALL_ADAPTER(uml_x86_32_clone);
UML_X86_32_SYSCALL_ADAPTER(uml_x86_epoll_ctl);
UML_X86_32_SYSCALL_ADAPTER(uml_x86_32_fadvise64);
UML_X86_32_SYSCALL_ADAPTER(uml_x86_32_fadvise64_64);
UML_X86_32_SYSCALL_ADAPTER(uml_x86_32_fallocate);
UML_X86_32_SYSCALL_ADAPTER(uml_x86_32_fstat64);
UML_X86_32_SYSCALL_ADAPTER(uml_x86_32_fstatat64);
UML_X86_32_SYSCALL_ADAPTER(uml_x86_32_ftruncate64);
UML_X86_32_SYSCALL_ADAPTER(uml_x86_32_get_thread_area);
UML_X86_32_SYSCALL_ADAPTER(uml_x86_32_lstat64);
UML_X86_32_SYSCALL_ADAPTER(uml_x86_32_mmap);
UML_X86_32_SYSCALL_ADAPTER(uml_x86_32_old_fstat);
UML_X86_32_SYSCALL_ADAPTER(uml_x86_32_old_lstat);
UML_X86_32_SYSCALL_ADAPTER(uml_x86_32_old_stat);
UML_X86_32_SYSCALL_ADAPTER(uml_x86_32_open);
UML_X86_32_SYSCALL_ADAPTER(uml_x86_32_openat);
UML_X86_32_SYSCALL_ADAPTER(uml_x86_32_pread64);
UML_X86_32_SYSCALL_ADAPTER(uml_x86_32_pwrite64);
UML_X86_32_SYSCALL_ADAPTER(uml_x86_32_readahead);
UML_X86_32_SYSCALL_ADAPTER(uml_x86_32_rt_sigreturn);
UML_X86_32_SYSCALL_ADAPTER(uml_x86_32_set_thread_area);
UML_X86_32_SYSCALL_ADAPTER(uml_x86_32_sigreturn);
UML_X86_32_SYSCALL_ADAPTER(uml_x86_32_stat64);
UML_X86_32_SYSCALL_ADAPTER(uml_x86_32_sync_file_range);
UML_X86_32_SYSCALL_ADAPTER(uml_x86_32_truncate64);
#undef UML_X86_32_SYSCALL_ADAPTER

#endif
