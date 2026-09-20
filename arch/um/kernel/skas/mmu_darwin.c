// SPDX-License-Identifier: GPL-2.0
/* Same-process mm lifetime management for the Darwin UML backend. */

#include <linux/atomic.h>
#include <linux/mm.h>
#include <linux/sched.h>
#include <linux/mutex.h>
#include <asm/mm_hooks.h>
#include <kern_util.h>
#include <os.h>

static atomic_t darwin_mm_generation = ATOMIC_INIT(1);

void arch_exit_mmap(struct mm_struct *mm)
{
	/* exit_mmap() is about to free the physical pages which back this mm.
	 * Commit live private 4 KiB shadows while those pages still belong to
	 * the exiting address space.  A later destroy_context() must not be the
	 * first writeback point because the same PFN may already have been reused.
	 */
	if (darwin_uml_vm_flush_generation(
			mm->context.id.darwin_generation) < 0)
		panic("Darwin: unable to flush exiting address space %lu",
		      mm->context.id.darwin_generation);
}

int arch_unmap_one(struct mm_struct *mm, struct vm_area_struct *vma,
		   unsigned long addr, pte_t orig_pte)
{
	(void)vma;
	(void)orig_pte;
	return darwin_uml_vm_unmap_generation(
		mm->context.id.darwin_generation, (void *)addr, PAGE_SIZE);
}

int init_new_context(struct task_struct *task, struct mm_struct *mm)
{
	struct mm_id *id = &mm->context.id;

	mutex_init(&mm->context.turnstile);
	spin_lock_init(&mm->context.sync_tlb_lock);
	mm->context.sync_tlb_range_count = 0;

	/*
	 * This is a guest address-space number, not a Darwin PID.  The host
	 * backend uses it to select the guest address-space mappings associated
	 * with the Linux page tables.
	 */
	id->pid = atomic_inc_return(&darwin_mm_generation);
	id->darwin_generation = id->pid;
	id->darwin_context = NULL;
	id->stack = 0;
	id->sock = -1;
	id->syscall_data_len = 0;
	id->syscall_fd_num = 0;

	return 0;
}

void destroy_context(struct mm_struct *mm)
{
	struct mm_id *id = &mm->context.id;

	if (id->darwin_generation > 0 &&
	    darwin_uml_vm_destroy(id->darwin_generation) < 0)
		panic("Darwin: unable to destroy guest address space %lu",
		      id->darwin_generation);
	id->darwin_context = NULL;
	id->pid = -1;
}
