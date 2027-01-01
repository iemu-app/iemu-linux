// SPDX-License-Identifier: GPL-2.0
/*
 * Host pages in guest-physical memory as the pages of a mapped file.
 */
#include <linux/mm.h>
#include <linux/pagemap.h>
#include <asm/image_window.h>
#include "../../../mm/internal.h"

/* As filemap_map_pages() does for the page cache's folios. */
vm_fault_t uml_window_map_pages(struct vm_fault *vmf, struct page *page,
				pgoff_t start, pgoff_t end)
{
	struct vm_area_struct *vma = vmf->vma;
	unsigned long addr, mapped = 0;
	vm_fault_t ret = 0;

	if (pmd_none(*vmf->pmd) && vmf->prealloc_pte)
		pmd_install(vma->vm_mm, vmf->pmd, &vmf->prealloc_pte);
	addr = vma->vm_start + ((start - vma->vm_pgoff) << PAGE_SHIFT);
	vmf->pte = pte_offset_map_lock(vma->vm_mm, vmf->pmd, addr, &vmf->ptl);
	if (!vmf->pte)
		return 0;
	for (; start <= end; start++, page++, vmf->pte++, addr += PAGE_SIZE) {
		if (!pte_none(ptep_get(vmf->pte)))
			continue;
		get_page(page);
		set_pte_range(vmf, page_folio(page), page, 1, addr);
		mapped++;
		if (in_range(vmf->address, addr, PAGE_SIZE))
			ret = VM_FAULT_NOPAGE;
	}
	add_mm_counter(vma->vm_mm, MM_FILEPAGES, mapped);
	pte_unmap_unlock(vmf->pte - 1, vmf->ptl);
	return ret;
}
