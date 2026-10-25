// SPDX-License-Identifier: GPL-2.0
/*
 * The AArch64 tagged-address ABI (Documentation/arch/arm64/tagged-address-abi.rst),
 * as arch/arm64/kernel/process.c provides it on a CPU without MTE.
 */

#include <linux/compat.h>
#include <linux/errno.h>
#include <linux/init.h>
#include <linux/prctl.h>
#include <linux/printk.h>
#include <linux/sched.h>
#include <linux/sysctl.h>
#include <linux/thread_info.h>

extern unsigned long darwin_uml_guest_top_byte_ignore(void);

static unsigned int tagged_addr_disabled;
/*
 * Whether the host's engines ignore the top byte of a data address, as EL0
 * does with TBI0.  Without it a tagged pointer faults, so the ABI that lets a
 * task pass one must not be offered.  Fixed for the life of the run.
 */
static bool host_top_byte_ignore;

long set_tagged_addr_ctrl(struct task_struct *task, unsigned long arg)
{
	struct thread_info *ti = task_thread_info(task);

	if (is_compat_thread(ti))
		return -EINVAL;
	if (arg & ~PR_TAGGED_ADDR_ENABLE)
		return -EINVAL;
	/* Not while abi.tagged_addr_disabled forbids it, nor on a host that
	 * does not ignore a tag. */
	if ((arg & PR_TAGGED_ADDR_ENABLE) &&
	    (tagged_addr_disabled || !host_top_byte_ignore))
		return -EINVAL;
	update_ti_thread_flag(ti, TIF_TAGGED_ADDR, arg & PR_TAGGED_ADDR_ENABLE);
	return 0;
}

long get_tagged_addr_ctrl(struct task_struct *task)
{
	struct thread_info *ti = task_thread_info(task);

	if (is_compat_thread(ti))
		return -EINVAL;
	return test_ti_thread_flag(ti, TIF_TAGGED_ADDR) ? PR_TAGGED_ADDR_ENABLE : 0;
}

/* exec() ends it; clone() and fork() copy the flag with the thread. */
void uml_arm64_tagged_addr_flush_thread(void)
{
	clear_thread_flag(TIF_TAGGED_ADDR);
}

static const struct ctl_table tagged_addr_sysctl_table[] = {
	{
		.procname	= "tagged_addr_disabled",
		.mode		= 0644,
		.data		= &tagged_addr_disabled,
		.maxlen		= sizeof(int),
		.proc_handler	= proc_dointvec_minmax,
		.extra1		= SYSCTL_ZERO,
		.extra2		= SYSCTL_ONE,
	},
};

static int __init tagged_addr_init(void)
{
	host_top_byte_ignore = darwin_uml_guest_top_byte_ignore() != 0;
	if (!host_top_byte_ignore)
		pr_info("tagged-address ABI unavailable: the host keeps the top byte of an address\n");
	if (!register_sysctl("abi", tagged_addr_sysctl_table))
		return -EINVAL;
	return 0;
}
core_initcall(tagged_addr_init);
