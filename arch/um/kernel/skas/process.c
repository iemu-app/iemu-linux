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

#ifndef UML_HOST_DARWIN
char cpu_irqstacks[NR_CPUS][THREAD_SIZE] __aligned(THREAD_SIZE);
#endif

int __init __no_stack_protector start_uml(void)
{
#ifndef UML_HOST_DARWIN
	stack_protections((unsigned long) &cpu_irqstacks[0]);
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

int current_is_x86_32_userspace(void)
{
#ifdef CONFIG_UML_X86_64_USERSPACE_ONLY
	return test_thread_flag(TIF_32BIT);
#else
	return 0;
#endif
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
	/* Sibling tasks replay their mappings concurrently; see __um_tlb_sync()
	 * for what keeps that sound.  mmap_read_lock() stabilizes the VMA tree
	 * for the walk and is the only lock a task can sleep on here.
	 * Most guest exits do not change any PTE.  Check the protected pending
	 * range first so those exits do not contend on the shared lock.  A
	 * range queued after this check belongs to an update still in progress;
	 * that updating task synchronizes it before returning to userspace.
	 */
	if (!um_tlb_sync_pending(mm))
		return;
	mmap_read_lock(mm);
	um_tlb_sync_locked(mm, 0, 0);
	mmap_read_unlock(mm);
#else
	um_tlb_sync(mm);
#endif
}

static void current_mm_sync_range(unsigned long start, unsigned long end)
{
	struct mm_struct *mm = current->mm;

#ifdef UML_HOST_DARWIN
	mmap_read_lock(mm);
	um_tlb_sync_locked(mm, start, end);
	mmap_read_unlock(mm);
#else
	um_tlb_mark_sync(mm, start, end);
	um_tlb_sync(mm);
#endif
}

void current_mm_force_sync(unsigned long address)
{
	unsigned long start = address & PAGE_MASK;
	unsigned long end = start + PAGE_SIZE;

	if (current->mm == NULL)
		return;
#ifdef UML_HOST_DARWIN
	/* The caller found mappings which Linux already grants missing from the
	 * shadow MMU, as they all are after a fork or an mprotect().  Replay
	 * the neighbours in the same 16 KiB with the addressed page: a 4 KiB
	 * guest otherwise takes a host fault for each of them in turn.
	 */
	start = address & ~(16UL * 1024 - 1);
	end = start + 16UL * 1024;
#endif
	current_mm_sync_range(start, end);
}

int current_mm_access_granted(unsigned long address, int is_write)
{
#ifdef UML_HOST_DARWIN
	if (current->mm == NULL)
		return 0;
	return um_tlb_access_granted(current->mm, address, is_write != 0);
#else
	return 0;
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
	current_mm_sync_range(address & PAGE_MASK,
			      (address & PAGE_MASK) + PAGE_SIZE);
	return 0;
}
