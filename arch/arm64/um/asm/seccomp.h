/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_UM_ARM64_SECCOMP_H
#define _ASM_UM_ARM64_SECCOMP_H

#include <asm/unistd.h>

#define __NR_seccomp_read 0
#define __NR_seccomp_write 1
#define __NR_seccomp_exit 60
#define __NR_seccomp_sigreturn 15

#ifdef CONFIG_COMPAT
#define __NR_seccomp_read_32 3
#define __NR_seccomp_write_32 4
#define __NR_seccomp_exit_32 1
#define __NR_seccomp_sigreturn_32 119
#endif

#define SECCOMP_ARCH_NATIVE AUDIT_ARCH_X86_64
#define SECCOMP_ARCH_NATIVE_NR NR_syscalls
#define SECCOMP_ARCH_NATIVE_NAME "x86_64"
#ifdef CONFIG_COMPAT
#define SECCOMP_ARCH_COMPAT AUDIT_ARCH_I386
#define SECCOMP_ARCH_COMPAT_NR UML_X86_32_NR_SYSCALLS
#define SECCOMP_ARCH_COMPAT_NAME "ia32"

static inline const int *get_compat_mode1_syscalls(void)
{
	static const int mode1_syscalls_32[] = {
		__NR_seccomp_read_32,
		__NR_seccomp_write_32,
		__NR_seccomp_exit_32,
		__NR_seccomp_sigreturn_32,
		-1,
	};

	return mode1_syscalls_32;
}
#define get_compat_mode1_syscalls get_compat_mode1_syscalls
#endif

#endif
