/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Copyright (C) 2002 - 2007 Jeff Dike (jdike@{addtoit,linux.intel}.com)
 */

#ifndef __UM_TLBFLUSH_H
#define __UM_TLBFLUSH_H

#include <linux/mm.h>

/*
 * In UML, we need to sync the TLB over by using mmap/munmap syscalls from
 * the process handling the MM (which can be the kernel itself).
 *
 * To track updates, we can hook into set_ptes and flush_tlb_*. With set_ptes
 * we catch all PTE transitions where memory that was unusable becomes usable.
 * While with flush_tlb_* we can track any memory that becomes unusable and
 * even if a higher layer of the page table was modified.
 *
 * So, we simply track updates using both methods and mark the memory area to
 * be synced later on. The only special case is that flush_tlb_kern_* needs to
 * be executed immediately as there is no good synchronization point in that
 * case. In contrast, in the set_ptes case we can wait for the next kernel
 * segfault before we do the synchornization.
 *
 *  - flush_tlb_all() flushes all processes TLBs
 *  - flush_tlb_mm(mm) flushes the specified mm context TLB's
 *  - flush_tlb_page(vma, vmaddr) flushes one page
 *  - flush_tlb_range(vma, start, end) flushes a range of pages
 *  - flush_tlb_kernel_range(start, end) flushes a range of kernel pages
 */

extern int um_tlb_sync(struct mm_struct *mm);

#ifdef UML_HOST_DARWIN
extern void um_tlb_sync_kernel_range(unsigned long start, unsigned long end);
extern void um_tlb_force_kernel_page(unsigned long page);
extern bool um_tlb_sync_pending(struct mm_struct *mm);
extern int um_tlb_sync_locked(struct mm_struct *mm, unsigned long start,
			      unsigned long end);
extern bool um_tlb_access_granted(struct mm_struct *mm, unsigned long addr,
				  bool is_write);
extern void darwin_tlb_invalidate_range(struct mm_struct *mm,
					unsigned long start,
					unsigned long end);
extern void darwin_tlb_flush_range(struct mm_struct *mm, unsigned long start,
				   unsigned long end);
#endif

extern void flush_tlb_all(void);
extern void flush_tlb_mm(struct mm_struct *mm);

static inline void flush_tlb_page(struct vm_area_struct *vma,
				  unsigned long address)
{
	um_tlb_mark_sync(vma->vm_mm, address, address + PAGE_SIZE);
#ifdef UML_HOST_DARWIN
	darwin_tlb_invalidate_range(vma->vm_mm, address,
				    address + PAGE_SIZE);
#endif
}

static inline void flush_tlb_range(struct vm_area_struct *vma,
				   unsigned long start, unsigned long end)
{
#ifdef UML_HOST_DARWIN
	darwin_tlb_flush_range(vma->vm_mm, start, end);
#else
	um_tlb_mark_sync(vma->vm_mm, start, end);
#endif
}

static inline void flush_tlb_kernel_range(unsigned long start,
					  unsigned long end)
{
	um_tlb_mark_sync(&init_mm, start, end);

	/* Kernel needs to be synced immediately */
#ifdef UML_HOST_DARWIN
	um_tlb_sync_kernel_range(start, end);
#else
	um_tlb_sync(&init_mm);
#endif
}

#endif
