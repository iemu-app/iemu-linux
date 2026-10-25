// SPDX-License-Identifier: GPL-2.0
/*
 * The generic mmap allocators, after dropping a hint the guest cannot use
 * (uml_darwin_mmap_hint() in asm/mman.h).
 */

#include <linux/mm.h>
#include <linux/mman.h>
#include <linux/sched/mm.h>

#ifdef UML_HOST_DARWIN
unsigned long
arch_get_unmapped_area(struct file *filp, unsigned long addr,
		       unsigned long len, unsigned long pgoff,
		       unsigned long flags, vm_flags_t vm_flags)
{
	return generic_get_unmapped_area(filp,
					 uml_darwin_mmap_hint(addr, len, flags),
					 len, pgoff, flags, vm_flags);
}

unsigned long
arch_get_unmapped_area_topdown(struct file *filp, unsigned long addr,
			       unsigned long len, unsigned long pgoff,
			       unsigned long flags, vm_flags_t vm_flags)
{
	return generic_get_unmapped_area_topdown(filp,
				uml_darwin_mmap_hint(addr, len, flags),
				len, pgoff, flags, vm_flags);
}
#endif
