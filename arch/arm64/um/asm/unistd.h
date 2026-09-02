/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_UM_ARM64_UNISTD_H
#define _ASM_UM_ARM64_UNISTD_H

#define __ARCH_WANT_COMPAT_STAT
#define __ARCH_WANT_SYS_FORK
#define __ARCH_WANT_SYS_GETPGRP
#define __ARCH_WANT_SYS_CLONE
#define __ARCH_WANT_SYS_NICE
#define __ARCH_WANT_SYS_OLD_GETRLIMIT
#define __ARCH_WANT_SYS_OLD_SELECT
#define __ARCH_WANT_SYS_OLD_UNAME
#define __ARCH_WANT_SYS_OLDUMOUNT
#define __ARCH_WANT_SYS_PAUSE
#define __ARCH_WANT_SYS_SIGNAL
#define __ARCH_WANT_SYS_SIGPENDING
#define __ARCH_WANT_SYS_SIGPROCMASK
#define __ARCH_WANT_SYS_TIME
#define __ARCH_WANT_SYS_TIME32
#define __ARCH_WANT_SYS_UTIME
#define __ARCH_WANT_SYS_UTIME32
#define __ARCH_WANT_SYS_VFORK
#define __ARCH_WANT_SYS_WAITPID
#define __ARCH_WANT_NEW_STAT

#ifdef CONFIG_UML_X86_64_USERSPACE_ONLY
/* These legacy entry points remain part of the x86 syscall tables even
 * though native arm64 does not request their generic implementations.
 */
#define __ARCH_WANT_SYS_ALARM
#define __ARCH_WANT_SYS_FADVISE64
#endif

#include <asm/unistd_64.h>

#define NR_syscalls (__NR_syscalls)

/*
 * scripts/syscalltbl.sh emits every slot through the last entry in the Linux
 * 6.18 x86 tables.  Keep these bounds synchronized with those generated
 * tables; an out-of-range generated initializer makes the build fail.
 */
#define UML_X86_32_NR_SYSCALLS 470
#define UML_X86_64_NR_SYSCALLS 470

#endif
