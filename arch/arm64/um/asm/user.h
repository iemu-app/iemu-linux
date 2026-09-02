/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_UM_ARM64_USER_H
#define _ASM_UM_ARM64_USER_H

struct user_regs_struct {
	unsigned long r15;
	unsigned long r14;
	unsigned long r13;
	unsigned long r12;
	unsigned long bp;
	unsigned long bx;
	unsigned long r11;
	unsigned long r10;
	unsigned long r9;
	unsigned long r8;
	unsigned long ax;
	unsigned long cx;
	unsigned long dx;
	unsigned long si;
	unsigned long di;
	unsigned long orig_ax;
	unsigned long ip;
	unsigned long cs;
	unsigned long flags;
	unsigned long sp;
	unsigned long ss;
	unsigned long fs_base;
	unsigned long gs_base;
	unsigned long ds;
	unsigned long es;
	unsigned long fs;
	unsigned long gs;
};

/* SVR4 i386 ptrace/core register layout. */
struct uml_x86_32_user_regs {
	__u32 ebx;
	__u32 ecx;
	__u32 edx;
	__u32 esi;
	__u32 edi;
	__u32 ebp;
	__u32 eax;
	unsigned short ds;
	unsigned short __ds;
	unsigned short es;
	unsigned short __es;
	unsigned short fs;
	unsigned short __fs;
	unsigned short gs;
	unsigned short __gs;
	__u32 orig_eax;
	__u32 eip;
	unsigned short cs;
	unsigned short __cs;
	__u32 eflags;
	__u32 esp;
	unsigned short ss;
	unsigned short __ss;
};

#endif
