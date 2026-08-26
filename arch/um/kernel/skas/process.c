// SPDX-License-Identifier: GPL-2.0
/*
 * Copyright (C) 2002 - 2007 Jeff Dike (jdike@{addtoit,linux.intel}.com)
 */

#include <linux/init.h>
#include <linux/mm.h>
#include <linux/sched/mm.h>
#include <linux/sched/task_stack.h>
#include <linux/sched/task.h>
#include <linux/smp-internal.h>

#include <asm/tlbflush.h>

#include <as-layout.h>
#include <kern.h>
#include <mem_user.h>
#include <os.h>
#include <skas.h>
#include <kern_util.h>

extern void start_kernel(void);

static int __init start_kernel_proc(void *unused)
{
	block_signals_trace();

	start_kernel();
	return 0;
}

char cpu_irqstacks[NR_CPUS][THREAD_SIZE] __aligned(THREAD_SIZE);

int __init start_uml(void)
{
	stack_protections((unsigned long) &cpu_irqstacks[0]);
#ifndef UML_HOST_DARWIN
	set_sigstack(cpu_irqstacks[0], THREAD_SIZE);
#endif

	init_new_thread_signals();

	init_task.thread.request.thread.proc = start_kernel_proc;
	init_task.thread.request.thread.arg = NULL;
	return start_idle_thread(task_stack_page(&init_task),
				 &init_task.thread.switch_buf);
}

unsigned long current_stub_stack(void)
{
	if (current->mm == NULL)
		return 0;

	return current->mm->context.id.stack;
}

struct mm_id *current_mm_id(void)
{
	if (current->mm == NULL)
		return NULL;

	return &current->mm->context.id;
}

unsigned long current_tls(void)
{
	return current->thread.arch.tpidr_el0;
}

void current_set_tls(unsigned long tls)
{
	current->thread.arch.tpidr_el0 = tls;
}

static DEFINE_SPINLOCK(initial_jmpbuf_spinlock);

void initial_jmpbuf_lock(void)
{
	spin_lock_irq(&initial_jmpbuf_spinlock);
}

void initial_jmpbuf_unlock(void)
{
	spin_unlock_irq(&initial_jmpbuf_spinlock);
}

void current_mm_sync(void)
{
	struct mm_struct *mm;

	if (current->mm == NULL)
		return;
	mm = current->mm;
#ifdef UML_HOST_DARWIN
	/* mmap_read_lock() may schedule while a writer owns the VMA tree.  Take it
	 * before the per-mm turnstile so a scheduled-out UML task never retains
	 * the mutex needed by the sibling selected to run.  Mapping replay itself
	 * remains serialized, while guest execution remains fully concurrent.
	 * Most guest exits do not change any PTE.  Check the protected pending
	 * range first so those exits do not contend on either shared lock.  A
	 * range queued after this check belongs to an update still in progress;
	 * that updating task synchronizes it before returning to userspace.
	 */
	if (!um_tlb_sync_pending(mm))
		return;
	mmap_read_lock(mm);
	enter_turnstile(&mm->context.id);
	um_tlb_sync_locked(mm);
	exit_turnstile(&mm->context.id);
	mmap_read_unlock(mm);
#else
	um_tlb_sync(mm);
#endif
}

void current_mm_force_sync(unsigned long address)
{
	struct mm_struct *mm;
	unsigned long page;

	if (current->mm == NULL)
		return;
	mm = current->mm;
	page = address & PAGE_MASK;
#ifdef UML_HOST_DARWIN
	mmap_read_lock(mm);
	enter_turnstile(&mm->context.id);
	um_tlb_mark_sync(mm, page, page + PAGE_SIZE);
	um_tlb_sync_locked(mm);
	exit_turnstile(&mm->context.id);
	mmap_read_unlock(mm);
#else
	um_tlb_mark_sync(mm, page, page + PAGE_SIZE);
	um_tlb_sync(mm);
#endif
}

int current_mm_prefault_host_slot(unsigned long address, int is_write)
{
	if (current->mm == NULL)
		return 0;
	/* Userspace execution goes through the static MMU at Linux base-page
	 * granularity. The fault handler has already resolved the addressed page;
	 * synchronize only it so demand paging and MLOCK_ONFAULT remain observable.
	 */
	current_mm_force_sync(address);
	return 0;
}
