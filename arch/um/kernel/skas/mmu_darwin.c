// SPDX-License-Identifier: GPL-2.0
/* Same-process mm lifetime management for the Darwin UML backend. */

#include <linux/atomic.h>
#include <linux/mm.h>
#include <linux/sched.h>
#include <linux/mutex.h>
#include <asm/mm_hooks.h>
#include <kern_util.h>
#include <os.h>
#include <skas.h>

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

#ifdef CONFIG_UML_DARWIN_MM_SHARED
/*
 * Whether another agent may observe the memory of current's mm, read at every
 * entry of the task into its guest code (DARWIN_UML_DISPATCH_MM_SHARED); the
 * Darwin host keeps x86's memory order for that entry while it holds.  The
 * mm is shared while
 *
 * - another task may run on it: mm_users counts every task from copy_mm(),
 *   before a CLONE_VM child can run, to the mmput() after its last write to
 *   the mm.  A vfork child does not count the parent waiting for it, which
 *   runs no user code until the child leaves the mm.  A temporary reference,
 *   from /proc or ptrace, only keeps the mm shared while it lasts;
 * - it maps a VM_MAYSHARE vma, which another mm may map too (MAP_SHARED of
 *   any kind, read-only ones included, SysV shm, memfd, and the io_uring and
 *   AIO rings the kernel fills from other CPUs); or
 * - io_uring keeps a ring in pinned pages of it, which a completion or
 *   another ring's IORING_OP_MSG_RING writes from other CPUs.
 *
 * Only a task on the mm can make an unshared mm shared, inside one of its own
 * system calls, so the new sharer's first instruction and the task's next one
 * run ordered.  The conditions are read with acquire semantics: the last
 * other user's mmput() is a fully ordered decrement, and the unpin a release,
 * so every store an agent made before it is visible once this task runs
 * unordered.
 */
int current_mm_shared(void)
{
	struct mm_struct *mm = current->mm;
	int users;

	if (mm == NULL)
		return 0;
	users = atomic_read_acquire(&mm->mm_users);
	if (READ_ONCE(current->vfork_done) != NULL)
		users--;
	return users > 1 || READ_ONCE(mm->context.darwin_maps_shared) ||
	       atomic_read_acquire(&mm->context.darwin_ring_pins) != 0;
}

/* Whether @mm maps a VM_MAYSHARE vma; the caller holds its mmap_lock. */
static bool maps_shared(struct mm_struct *mm)
{
	struct vm_area_struct *vma;
	VMA_ITERATOR(vmi, mm, 0);

	for_each_vma(vmi, vma)
		if (vma->vm_flags & VM_MAYSHARE)
			return true;
	return false;
}

/* mmap_region() mapped a VM_MAYSHARE vma, holding mmap_lock for writing. */
void arch_mmap_shared(struct mm_struct *mm)
{
	WRITE_ONCE(mm->context.darwin_maps_shared, 1);
}

/*
 * The munmap path removed a VM_MAYSHARE vma, holding mmap_lock for reading
 * at least.  Every vma that may remain is in the tree, the moved copy of an
 * mremap() or the new vma of a MAP_FIXED mmap() included, and a new shared
 * mapping needs the lock for writing, so the walk's answer stands until the
 * lock is dropped.
 */
void arch_munmap_shared(struct mm_struct *mm)
{
	if (!maps_shared(mm))
		WRITE_ONCE(mm->context.darwin_maps_shared, 0);
}

/*
 * io_uring pinned user pages of @mm for a ring, or unpinned them, possibly
 * from a work item after the ring's last reference went: the release orders
 * every write to the ring before the count's fall.
 */
void arch_ring_pin(struct mm_struct *mm)
{
	atomic_inc(&mm->context.darwin_ring_pins);
}

void arch_ring_unpin(struct mm_struct *mm)
{
	atomic_dec_return_release(&mm->context.darwin_ring_pins);
}

#endif

/*
 * dup_mmap() has copied the page tables and flushes oldmm next, in this task
 * and under the same mmap_lock, which both mms hold for writing here: say so,
 * so that flush_tlb_mm() can tell that flush from any other.  A dup_mmap()
 * that fails earlier never gets here, and its flush stays complete.
 *
 * A fork child gets the shared vmas its parent may not keep to itself
 * (MADV_DONTFORK).  Its pages that io_uring pins were copied for it, so it
 * starts with no pinned ring.
 */
int arch_dup_mmap(struct mm_struct *oldmm, struct mm_struct *mm)
{
	WRITE_ONCE(oldmm->context.darwin_fork_flusher, current);
#ifdef CONFIG_UML_DARWIN_MM_SHARED
	if (READ_ONCE(oldmm->context.darwin_maps_shared) && maps_shared(mm))
		WRITE_ONCE(mm->context.darwin_maps_shared, 1);
#endif
#ifdef CONFIG_UML_X86_64_USERSPACE_ONLY
	return uml_x86_ldt_dup(oldmm, mm);
#else
	return 0;
#endif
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
	/* dup_mm() copied the parent's context over this one. */
	mm->context.darwin_fork_flusher = NULL;

	/*
	 * This is a guest address-space number, not a Darwin PID.  The host
	 * backend uses it to select the guest address-space mappings associated
	 * with the Linux page tables.
	 */
	id->pid = atomic_inc_return(&darwin_mm_generation);
	id->darwin_generation = id->pid;
	id->darwin_context = NULL;
#ifdef CONFIG_UML_DARWIN_MM_SHARED
	mm->context.darwin_maps_shared = 0;
	atomic_set(&mm->context.darwin_ring_pins, 0);
#endif
#ifdef CONFIG_UML_X86_64_USERSPACE_ONLY
	mm->context.x86_ldt = NULL;
	mm->context.x86_ldt_entries = 0;
#endif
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
#ifdef CONFIG_UML_X86_64_USERSPACE_ONLY
	uml_x86_ldt_free(mm);
#endif
}
