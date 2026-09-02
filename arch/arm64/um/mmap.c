// SPDX-License-Identifier: GPL-2.0

#include <linux/errno.h>
#include <linux/compat.h>
#include <linux/hugetlb.h>
#include <linux/mm.h>
#include <linux/mman.h>
#include <linux/random.h>
#include <linux/sched.h>
#include <linux/sched/mm.h>
#include <linux/security.h>
#include <linux/sizes.h>

#define UML_X86_64_MAP32_BEGIN		0x40000000UL
#define UML_X86_64_MAP32_END		0x80000000UL
#define UML_X86_64_MAP32_RANDOM_RANGE	0x02000000UL

static unsigned long stack_guard_placement(vm_flags_t vm_flags)
{
	if (vm_flags & VM_SHADOW_STACK)
		return PAGE_SIZE;

	return 0;
}

static unsigned long
uml_x86_64_get_unmapped_area_32bit(struct file *filp, unsigned long addr,
				   unsigned long len, unsigned long flags,
				   vm_flags_t vm_flags)
{
	struct mm_struct *mm = current->mm;
	struct vm_area_struct *vma, *prev;
	struct vm_unmapped_area_info info = {};
	unsigned long begin = UML_X86_64_MAP32_BEGIN;

	if (flags & MAP_FIXED)
		return addr;

	if (current->flags & PF_RANDOMIZE)
		begin = randomize_page(begin, UML_X86_64_MAP32_RANDOM_RANGE);

	if (len > UML_X86_64_MAP32_END - begin)
		return -ENOMEM;

	if (addr) {
		addr = PAGE_ALIGN(addr);
		vma = find_vma_prev(mm, addr, &prev);
		if (UML_X86_64_MAP32_END - len >= addr &&
		    addr >= mmap_min_addr &&
		    (!vma || addr + len <= vm_start_gap(vma)) &&
		    (!prev || addr >= vm_end_gap(prev)))
			return addr;
	}

	info.length = len;
	info.low_limit = begin;
	info.high_limit = UML_X86_64_MAP32_END;
	info.start_gap = stack_guard_placement(vm_flags);
	if (filp && is_file_hugepages(filp))
		info.align_mask = huge_page_mask_align(filp);

	return vm_unmapped_area(&info);
}

unsigned long
arch_get_unmapped_area(struct file *filp, unsigned long addr,
		       unsigned long len, unsigned long pgoff,
		       unsigned long flags, vm_flags_t vm_flags)
{
	addr = uml_darwin_mmap_hint(addr, len, flags);
	if (is_compat_task())
		return generic_get_unmapped_area(filp, addr, len, pgoff, flags,
					 vm_flags);

	if (flags & MAP_32BIT)
		return uml_x86_64_get_unmapped_area_32bit(filp, addr, len, flags,
						     vm_flags);

	return generic_get_unmapped_area(filp, addr, len, pgoff, flags,
					 vm_flags);
}

unsigned long
arch_get_unmapped_area_topdown(struct file *filp, unsigned long addr,
			       unsigned long len, unsigned long pgoff,
			       unsigned long flags, vm_flags_t vm_flags)
{
	struct mm_struct *mm = current->mm;
	struct vm_area_struct *vma, *prev;
	struct vm_unmapped_area_info info = {};
	const unsigned long mmap_end = arch_get_mmap_end(addr, len, flags);
	unsigned long result;

	addr = uml_darwin_mmap_hint(addr, len, flags);
	if (is_compat_task())
		return generic_get_unmapped_area_topdown(filp, addr, len, pgoff,
						 flags, vm_flags);

	if (flags & MAP_32BIT)
		return uml_x86_64_get_unmapped_area_32bit(filp, addr, len, flags,
						     vm_flags);

	if (!(flags & MAP_ABOVE4G))
		return generic_get_unmapped_area_topdown(filp, addr, len, pgoff,
							 flags, vm_flags);

	if (len > mmap_end - mmap_min_addr)
		return -ENOMEM;

	if (flags & MAP_FIXED)
		return addr;

	if (addr) {
		addr = PAGE_ALIGN(addr);
		vma = find_vma_prev(mm, addr, &prev);
		if (mmap_end - len >= addr && addr >= mmap_min_addr &&
		    (!vma || addr + len <= vm_start_gap(vma)) &&
		    (!prev || addr >= vm_end_gap(prev)))
			return addr;
	}

	info.flags = VM_UNMAPPED_AREA_TOPDOWN;
	info.length = len;
	info.low_limit = SZ_4G;
	info.high_limit = arch_get_mmap_base(addr, mm->mmap_base);
	info.start_gap = stack_guard_placement(vm_flags);
	if (filp && is_file_hugepages(filp))
		info.align_mask = huge_page_mask_align(filp);
	result = vm_unmapped_area(&info);
	if (!offset_in_page(result))
		return result;

	if (result != -ENOMEM)
		return result;
	info.flags = 0;
	info.low_limit = SZ_4G;
	info.high_limit = mmap_end;
	return vm_unmapped_area(&info);
}
