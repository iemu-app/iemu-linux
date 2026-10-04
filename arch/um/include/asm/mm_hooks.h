/* SPDX-License-Identifier: GPL-2.0 */
#ifndef __UM_MM_HOOKS_H
#define __UM_MM_HOOKS_H

#ifdef UML_HOST_DARWIN
struct mm_struct;
struct vm_area_struct;

#ifdef CONFIG_UML_DARWIN_MM_SHARED
int arch_dup_mmap(struct mm_struct *oldmm, struct mm_struct *mm);
#else
static inline int arch_dup_mmap(struct mm_struct *oldmm,
				struct mm_struct *mm)
{
	return 0;
}
#endif

void arch_exit_mmap(struct mm_struct *mm);

#ifdef CONFIG_UML_DARWIN_MM_SHARED
/* See linux/mmu_context.h. */
void arch_mmap_shared(struct mm_struct *mm);
#define arch_mmap_shared arch_mmap_shared
void arch_munmap_shared(struct mm_struct *mm);
#define arch_munmap_shared arch_munmap_shared
void arch_ring_pin(struct mm_struct *mm);
#define arch_ring_pin arch_ring_pin
void arch_ring_unpin(struct mm_struct *mm);
#define arch_ring_unpin arch_ring_unpin
#endif

static inline bool arch_vma_access_permitted(struct vm_area_struct *vma,
		bool write, bool execute, bool foreign)
{
	return true;
}
#else
#include <asm-generic/mm_hooks.h>
#endif

#endif
