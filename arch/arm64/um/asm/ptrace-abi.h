/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_UM_ARM64_PTRACE_ABI_H
#define _ASM_UM_ARM64_PTRACE_ABI_H

/* The x86-64 slice serves these in subarch_ptrace() with x86 layouts. */
#ifndef CONFIG_UML_X86_64_USERSPACE_ONLY
#define PTRACE_GETREGS 12
#define PTRACE_SETREGS 13
#endif
#define PTRACE_GETFPREGS 14
#define PTRACE_SETFPREGS 15
#define PTRACE_OLDSETOPTIONS 21
#define PTRACE_GET_THREAD_AREA 25
#define PTRACE_SET_THREAD_AREA 26
#define PTRACE_SYSEMU 31
#define PTRACE_SYSEMU_SINGLESTEP 32

#endif
