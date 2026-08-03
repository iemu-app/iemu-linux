/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _SYSDEP_UM_ARM64_ARCHSETJMP_H
#define _SYSDEP_UM_ARM64_ARCHSETJMP_H

struct __jmp_buf {
	unsigned long x19;
	unsigned long x20;
	unsigned long x21;
	unsigned long x22;
	unsigned long x23;
	unsigned long x24;
	unsigned long x25;
	unsigned long x26;
	unsigned long x27;
	unsigned long x28;
	unsigned long fp;
	unsigned long lr;
	unsigned long sp;
	unsigned long pc;
};

typedef struct __jmp_buf jmp_buf[1];

#define JB_IP pc
#define JB_SP sp

unsigned long get_thread_reg(int reg, jmp_buf *buf);

#endif
