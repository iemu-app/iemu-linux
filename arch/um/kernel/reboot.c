// SPDX-License-Identifier: GPL-2.0
/* 
 * Copyright (C) 2000 - 2007 Jeff Dike (jdike@{addtoit,linux.intel}.com)
 */

#include <linux/sched/signal.h>
#include <linux/sched/task.h>
#include <linux/sched/mm.h>
#include <linux/spinlock.h>
#include <linux/slab.h>
#include <linux/oom.h>
#include <linux/notifier.h>
#include <linux/reboot.h>
#include <kern_util.h>
#include <os.h>
#include <skas.h>

void (*pm_power_off)(void);
EXPORT_SYMBOL(pm_power_off);

static void kill_off_processes(void)
{
	struct task_struct *p;
	int pid;

	read_lock(&tasklist_lock);
	for_each_process(p) {
		struct task_struct *t;

		t = find_lock_task_mm(p);
		if (!t)
			continue;
		pid = t->mm->context.id.pid;
		task_unlock(t);
		os_kill_ptraced_process(pid, 1);
	}
	read_unlock(&tasklist_lock);
}

void uml_cleanup(void)
{
	kmalloc_ok = 0;
	do_uml_exitcalls();
	kill_off_processes();
}

static void uml_report_shutdown(int kind, const char *command)
{
#ifdef UML_HOST_DARWIN
	darwin_uml_guest_shutdown(kind, command);
#endif
}

/*
 * The host is told how the guest ends before the exitcalls run, so that the
 * intent stays on record if one of them never returns.
 */
void machine_restart(char *command)
{
	uml_report_shutdown(UML_SHUTDOWN_RESTART, command);
	uml_cleanup();
	reboot_skas();
}

void machine_power_off(void)
{
	uml_report_shutdown(UML_SHUTDOWN_POWER_OFF, NULL);
	uml_cleanup();
	halt_skas();
}

void machine_halt(void)
{
	uml_report_shutdown(UML_SHUTDOWN_HALT, NULL);
	uml_cleanup();
	halt_skas();
}

/*
 * kernel_restart_prepare() and kernel_shutdown_prepare() run device_shutdown()
 * before machine_restart(), machine_halt() and machine_power_off(), and a
 * driver whose .shutdown never returns would keep the intent from the host.
 * The reboot notifiers run first, so the intent is reported from one as well;
 * the report machine_*() makes later replaces it.
 */
static int uml_shutdown_notify(struct notifier_block *nb, unsigned long action,
			       void *data)
{
	switch (action) {
	case SYS_RESTART:
		uml_report_shutdown(UML_SHUTDOWN_RESTART, data);
		break;
	case SYS_HALT:
		uml_report_shutdown(UML_SHUTDOWN_HALT, NULL);
		break;
	case SYS_POWER_OFF:
		uml_report_shutdown(UML_SHUTDOWN_POWER_OFF, NULL);
		break;
	}
	return NOTIFY_DONE;
}

static struct notifier_block uml_shutdown_nb = {
	.notifier_call = uml_shutdown_notify,
	.priority = INT_MAX,
};

static int register_shutdown_report(void)
{
	return register_reboot_notifier(&uml_shutdown_nb);
}
core_initcall(register_shutdown_report);

static int sys_power_off_handler(struct sys_off_data *data)
{
	machine_power_off();
	return 0;
}

static int register_power_off(void)
{
	register_sys_off_handler(SYS_OFF_MODE_POWER_OFF,
				 SYS_OFF_PRIO_DEFAULT,
				 sys_power_off_handler, NULL);
	return 0;
}
__initcall(register_power_off);
