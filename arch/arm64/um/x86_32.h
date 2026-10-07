/* SPDX-License-Identifier: GPL-2.0 */
#ifndef __UM_ARM64_X86_32_H
#define __UM_ARM64_X86_32_H

#include <linux/types.h>

struct task_struct;

/* struct user_desc of set_thread_area() and modify_ldt(); x86-64's has the
 * lm bit next, which a descriptor from user space never sets. */
struct uml_x86_32_user_desc {
	u32 entry_number;
	u32 base_addr;
	u32 limit;
	u32 seg_32bit : 1;
	u32 contents : 2;
	u32 read_exec_only : 1;
	u32 limit_in_pages : 1;
	u32 seg_not_present : 1;
	u32 useable : 1;
	u32 reserved : 25;
};

int uml_x86_32_set_task_tls(struct task_struct *task, unsigned long descriptor);

/* Whether a stack selector names a present, writable DPL-3 data segment
 * of the task's GDT (the flat one or a TLS entry) or its mm's LDT. */
bool uml_x86_writable_data_selector(struct task_struct *task, u16 selector);

#endif
