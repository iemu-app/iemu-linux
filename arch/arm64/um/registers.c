// SPDX-License-Identifier: GPL-2.0

#include <linux/elf.h>
#include <linux/string.h>
#include <longjmp.h>
#include <registers.h>
#include <sysdep/sme.h>

/* The register tail every task hands the Darwin host: an arm64 task's FP
 * registers and SME registers. */
#ifdef CONFIG_UML_ARM64_SME
#define UML_ARM64_HOST_FP_SIZE UML_ARM64_TASK_TAIL_SIZE
#else
#define UML_ARM64_HOST_FP_SIZE sizeof(elf_fpregset_t)
#endif

unsigned long host_fp_size = UML_ARM64_HOST_FP_SIZE;

int arch_init_registers(int pid)
{
	host_fp_size = UML_ARM64_HOST_FP_SIZE;
	return 0;
}

int get_fp_registers(int pid, unsigned long *regs)
{
	memset(regs, 0, host_fp_size);
	return 0;
}

int put_fp_registers(int pid, unsigned long *regs)
{
	return 0;
}

void get_safe_registers(unsigned long *regs, unsigned long *fp_regs)
{
	memset(regs, 0, UM_FRAME_SIZE);
	if (fp_regs)
		memset(fp_regs, 0, host_fp_size);
}

int init_pid_registers(int pid)
{
	return arch_init_registers(pid);
}

unsigned long get_thread_reg(int reg, jmp_buf *buf)
{
	switch (reg) {
	case HOST_IP:
		return (*buf)[0].pc;
	case HOST_SP:
		return (*buf)[0].sp;
	case HOST_FP:
		return (*buf)[0].fp;
	default:
		return 0;
	}
}
