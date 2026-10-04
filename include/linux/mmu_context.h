/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _LINUX_MMU_CONTEXT_H
#define _LINUX_MMU_CONTEXT_H

#include <asm/mmu_context.h>
#include <asm/mmu.h>

/* Architectures that care about IRQ state in switch_mm can override this. */
#ifndef switch_mm_irqs_off
# define switch_mm_irqs_off switch_mm
#endif

#ifndef leave_mm
static inline void leave_mm(void) { }
#endif

/*
 * CPUs that are capable of running user task @p. Must contain at least one
 * active CPU. It is assumed that the kernel can run on all CPUs, so calling
 * this for a kernel thread is pointless.
 *
 * By default, we assume a sane, homogeneous system.
 */
#ifndef task_cpu_possible_mask
# define task_cpu_possible_mask(p)	cpu_possible_mask
# define task_cpu_possible(cpu, p)	true
# define task_cpu_fallback_mask(p)	housekeeping_cpumask(HK_TYPE_TICK)
#else
# define task_cpu_possible(cpu, p)	cpumask_test_cpu((cpu), task_cpu_possible_mask(p))
#endif

#ifndef mm_untag_mask
static inline unsigned long mm_untag_mask(struct mm_struct *mm)
{
	return -1UL;
}
#endif

/*
 * Memory of @mm that an agent other than the mm's own tasks can reach comes
 * and goes.  mmap_region() calls arch_mmap_shared() once it has mapped a
 * VM_MAYSHARE vma, which another mm may map too, and the munmap path calls
 * arch_munmap_shared() once it has removed one, both with mmap_lock held.
 * io_uring calls arch_ring_pin() when it pins user memory of @mm to keep a
 * ring in, which other CPUs fill, and arch_ring_unpin() when it unpins it,
 * possibly from another task.  An architecture that must know selects
 * ARCH_HAS_MM_SHARED_HOOKS and defines them.
 */
#ifndef arch_mmap_shared
static inline void arch_mmap_shared(struct mm_struct *mm)
{
}
#endif

#ifndef arch_munmap_shared
static inline void arch_munmap_shared(struct mm_struct *mm)
{
}
#endif

#ifndef arch_ring_pin
static inline void arch_ring_pin(struct mm_struct *mm)
{
}
#endif

#ifndef arch_ring_unpin
static inline void arch_ring_unpin(struct mm_struct *mm)
{
}
#endif

#ifndef arch_pgtable_dma_compat
static inline bool arch_pgtable_dma_compat(struct mm_struct *mm)
{
	return true;
}
#endif

#endif
