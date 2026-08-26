/* SPDX-License-Identifier: GPL-2.0 */
#ifndef __UM_TLB_H
#define __UM_TLB_H

#include <linux/mm.h>

#include <asm/tlbflush.h>
#include <asm/cacheflush.h>

#ifdef UML_HOST_DARWIN
#define tlb_flush tlb_flush
static inline void tlb_flush(struct mmu_gather *tlb);
#endif

#include <asm-generic/tlb.h>

#ifdef UML_HOST_DARWIN
/*
 * The generic tlb_flush() without its flush_tlb_mm(), whose VMA walk
 * reschedules.  A gather flushes from zap_pte_range() under the PTE lock and
 * inside the RCU read section pte_offset_map_lock() opens.  exit_mmap()'s
 * full-mm gather has nothing to flush: arch_exit_mmap() emptied the host
 * generation before the first zap, and with no task left on the mm nothing
 * maps into it again.  Any other whole-mm flush, which this port never asks
 * for, covers every user address without scheduling.
 */
static inline void tlb_flush(struct mmu_gather *tlb)
{
	struct vm_area_struct vma = {
		.vm_mm = tlb->mm,
		.vm_flags = (tlb->vma_exec ? VM_EXEC    : 0) |
			    (tlb->vma_huge ? VM_HUGETLB : 0),
	};

	if (tlb->fullmm && !atomic_read(&tlb->mm->mm_users))
		return;
	if (tlb->fullmm || tlb->need_flush_all)
		flush_tlb_range(&vma, 0, TASK_SIZE);
	else if (tlb->end)
		flush_tlb_range(&vma, tlb->start, tlb->end);
}

/* Darwin range invalidation quiesces every executor for the generation and
 * advances the mapping epoch before it returns.  Concurrent mmu-gather users
 * therefore retain the precise range they collected instead of converting it
 * to a generation-wide flush that would discard the software-MMU working set.
 */
#define arch_tlb_flush_nested_requires_fullmm(tlb) false
#endif

#endif
