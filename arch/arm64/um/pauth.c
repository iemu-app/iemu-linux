// SPDX-License-Identifier: GPL-2.0
#include <linux/compat.h>
#include <linux/prctl.h>
#include <linux/ptrace.h>
#include <linux/random.h>
#include <linux/sched.h>

#define UML_PAC_ADDRESS_KEYS (PR_PAC_APIAKEY | PR_PAC_APIBKEY | \
			      PR_PAC_APDAKEY | PR_PAC_APDBKEY)

void uml_arm64_pacga_rekey(struct task_struct *task)
{
	struct uml_pt_regs *regs = &task_pt_regs(task)->regs;

	get_random_bytes(regs->pacga_key, sizeof(regs->pacga_key));
}

int uml_arm64_pac_reset_keys(struct task_struct *task, unsigned long keys)
{
	if (is_compat_thread(task_thread_info(task)) ||
	    (keys & ~(UML_PAC_ADDRESS_KEYS | PR_PAC_APGAKEY)))
		return -EINVAL;

	if (!keys || (keys & PR_PAC_APGAKEY))
		uml_arm64_pacga_rekey(task);
	return 0;
}

int uml_arm64_pac_set_enabled_keys(struct task_struct *task, unsigned long keys,
				  unsigned long enabled)
{
	if (is_compat_thread(task_thread_info(task)) ||
	    (keys & ~UML_PAC_ADDRESS_KEYS) || enabled)
		return -EINVAL;
	return 0;
}

int uml_arm64_pac_get_enabled_keys(struct task_struct *task)
{
	return is_compat_thread(task_thread_info(task)) ? -EINVAL : 0;
}
