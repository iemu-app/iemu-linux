/* SPDX-License-Identifier: GPL-2.0 */
#ifndef __UM_ARM64_X86_32_H
#define __UM_ARM64_X86_32_H

struct task_struct;

int uml_x86_32_set_task_tls(struct task_struct *task, unsigned long descriptor);

#endif
