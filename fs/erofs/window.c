// SPDX-License-Identifier: GPL-2.0-only
/*
 * Uncompressed files of an image that lies in guest-physical memory.
 *
 * User-Mode Linux can map the host's file behind a disk into guest-physical
 * memory (asm/image_window.h). A file the image holds uncompressed then needs
 * no page cache: a fault maps the image's own page, and a read copies from it.
 * The last, partial block of a file can lie among the metadata instead
 * (EROFS_INODE_FLAT_INLINE); only that one is read into the page cache.
 *
 * The same holds for an image that is such a file itself (an APEX payload,
 * mounted straight from its file), and metadata is read from the pages too.
 */
#include <linux/pagemap.h>
#include <linux/uio.h>
#include <asm/image_window.h>
#include "internal.h"
#include "../../mm/internal.h"

/* How many of the file's blocks, from its first on, are whole pages of the image. */
static pgoff_t erofs_window_blocks(struct inode *inode)
{
	return erofs_iblks(inode) -
		(EROFS_I(inode)->datalayout == EROFS_INODE_FLAT_INLINE);
}

static struct page *erofs_window_page(struct inode *inode, pgoff_t index)
{
	return EROFS_I_SB(inode)->window + EROFS_I(inode)->startblk + index;
}

void erofs_window_init(struct super_block *sb)
{
	struct erofs_sb_info *sbi = EROFS_SB(sb);
	pgoff_t first = sbi->dif0.fsoff >> PAGE_SHIFT;
	unsigned long blocks = 0;
	struct page *window = NULL;

	if (sbi->blkszbits != PAGE_SHIFT || offset_in_page(sbi->dif0.fsoff))
		return;
	if (erofs_is_fileio_mode(sbi)) {
		struct inode *image = file_inode(sbi->dif0.file);

		if (image->i_fop == &erofs_window_file_fops) {
			window = erofs_window_page(image, 0);
			blocks = erofs_window_blocks(image);
		}
	} else if (sb->s_bdev) {
		window = uml_image_window(sb->s_bdev, &blocks);
	}
	if (!window || first >= blocks)
		return;
	sbi->window = window + first;
	sbi->window_blocks = blocks - first;
	erofs_info(sb, "uncompressed files are used in place");
}

bool erofs_inode_in_window(struct inode *inode)
{
	struct erofs_sb_info *sbi = EROFS_I_SB(inode);
	struct erofs_inode *vi = EROFS_I(inode);
	pgoff_t blocks;

	if (!sbi->window || (vi->datalayout != EROFS_INODE_FLAT_PLAIN &&
			     vi->datalayout != EROFS_INODE_FLAT_INLINE))
		return false;
	blocks = erofs_window_blocks(inode);
	return blocks && vi->startblk != EROFS_NULL_ADDR &&
		vi->startblk < sbi->window_blocks &&
		blocks <= sbi->window_blocks - vi->startblk;
}

static vm_fault_t erofs_window_fault(struct vm_fault *vmf)
{
	struct file *file = vmf->vma->vm_file;
	struct inode *inode = file_inode(file);
	struct page *page;

	if (vmf->pgoff >= DIV_ROUND_UP(i_size_read(inode), PAGE_SIZE))
		return VM_FAULT_SIGBUS;
	if (vmf->pgoff < erofs_window_blocks(inode)) {
		page = erofs_window_page(inode, vmf->pgoff);
		uml_image_window_use(page, 1);
		get_page(page);
	} else {
		page = read_mapping_page(inode->i_mapping, vmf->pgoff, file);
		if (IS_ERR(page))
			return vmf_error(PTR_ERR(page));
	}
	vmf->page = page;
	return 0;
}

/* The page of the image that holds a byte of its metadata, or NULL. */
struct page *erofs_window_meta(struct erofs_buf *buf, erofs_off_t offset)
{
	pgoff_t index = offset >> PAGE_SHIFT;

	if (!buf->window || index >= buf->window_blocks)
		return NULL;
	return buf->window + index;
}

/*
 * Maps the pages from @page on at the file's pages @start to @end, where nothing
 * is mapped yet: as filemap_map_pages(), under rcu_read_lock().
 */
vm_fault_t erofs_window_map(struct vm_fault *vmf, struct page *page,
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
	uml_image_window_use(page, end - start + 1);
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

static vm_fault_t erofs_window_map_pages(struct vm_fault *vmf,
					 pgoff_t start, pgoff_t end)
{
	struct inode *inode = file_inode(vmf->vma->vm_file);
	pgoff_t blocks = erofs_window_blocks(inode);

	if (start >= blocks)
		return 0;
	return erofs_window_map(vmf, erofs_window_page(inode, start), start,
				min(end, blocks - 1));
}

static const struct vm_operations_struct erofs_window_vm_ops = {
	.fault		= erofs_window_fault,
	.map_pages	= erofs_window_map_pages,
};

static int erofs_window_mmap_prepare(struct vm_area_desc *desc)
{
	if ((desc->vm_flags & VM_SHARED) && (desc->vm_flags & VM_MAYWRITE))
		return -EINVAL;
	desc->vm_ops = &erofs_window_vm_ops;
	return 0;
}

static ssize_t erofs_window_read_iter(struct kiocb *iocb, struct iov_iter *to)
{
	struct file *file = iocb->ki_filp;
	struct inode *inode = file_inode(file);
	loff_t end = (loff_t)erofs_window_blocks(inode) << PAGE_SHIFT;
	loff_t size = i_size_read(inode), pos = iocb->ki_pos;
	size_t left = iov_iter_count(to), part, copied;
	ssize_t done = 0;

	if (!left || pos >= size)
		return 0;
	left = min_t(loff_t, left, size - pos);
	while (left) {
		if (pos < end) {
			struct page *page = erofs_window_page(inode,
							      pos >> PAGE_SHIFT);

			part = min_t(loff_t, min_t(size_t, left, SZ_1M), end - pos);
			uml_image_window_use(page, PFN_UP(offset_in_page(pos) +
							  part));
			copied = copy_to_iter(page_address(page) +
					      offset_in_page(pos), part, to);
		} else {
			struct folio *folio = read_mapping_folio(
				inode->i_mapping, pos >> PAGE_SHIFT, file);

			if (IS_ERR(folio)) {
				if (!done)
					done = PTR_ERR(folio);
				break;
			}
			part = min_t(size_t, left, folio_size(folio) -
				     offset_in_folio(folio, pos));
			copied = copy_folio_to_iter(folio,
						    offset_in_folio(folio, pos),
						    part, to);
			folio_put(folio);
		}
		done += copied;
		pos += copied;
		left -= copied;
		if (copied < part) {
			if (!done)
				done = -EFAULT;
			break;
		}
		cond_resched();
	}
	iocb->ki_pos = pos;
	return done;
}

/* There is nothing to read ahead, and nothing to drop. */
static int erofs_window_fadvise(struct file *file, loff_t offset, loff_t len,
				int advice)
{
	return 0;
}

const struct file_operations erofs_window_file_fops = {
	.llseek		= generic_file_llseek,
	.read_iter	= erofs_window_read_iter,
	.unlocked_ioctl = erofs_ioctl,
#ifdef CONFIG_COMPAT
	.compat_ioctl   = erofs_compat_ioctl,
#endif
	.mmap_prepare	= erofs_window_mmap_prepare,
	.get_unmapped_area = thp_get_unmapped_area,
	.splice_read	= copy_splice_read,
	.fadvise	= erofs_window_fadvise,
};
