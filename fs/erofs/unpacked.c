// SPDX-License-Identifier: GPL-2.0-only
/*
 * Compressed files that an earlier guest has decompressed.
 *
 * A file whose data is compressed cannot be used in place (window.c). User-Mode
 * Linux's host keeps the pieces of such files that guests use, decompressed, in
 * a file of its own, and maps that into guest-physical memory as well
 * (asm/image_window.h). A fault or a read of a piece it has takes the piece's
 * pages; any other goes through the page cache, and the host is given the piece
 * some time later, for the next guest.
 */
#include <linux/pagemap.h>
#include <linux/uio.h>
#include <linux/sort.h>
#include <linux/workqueue.h>
#include <asm/image_window.h>
#include "internal.h"

#define EROFS_UNPACKED_PAGES	(1UL << (UML_UNPACKED_SHIFT - PAGE_SHIFT))
/* A file smaller than this is decompressed soon enough each time. */
#define EROFS_UNPACKED_SMALLEST	SZ_16K
/* Nothing is given to the host while a start is busy with other things. */
#define EROFS_UNPACKED_DELAY	(10 * HZ)
#define EROFS_UNPACKED_NOTES	4096

struct erofs_unpacked_piece {
	struct inode *inode;
	pgoff_t chunk;
};

static DEFINE_SPINLOCK(erofs_unpacked_lock);
static struct erofs_unpacked_piece erofs_unpacked_notes[EROFS_UNPACKED_NOTES];
static unsigned int erofs_unpacked_noted;
static struct task_struct *erofs_unpacked_giver;

static void erofs_unpacked_give(struct work_struct *work);
static DECLARE_DELAYED_WORK(erofs_unpacked_work, erofs_unpacked_give);

/* The page of the host's piece that holds the file's page @index, or NULL. */
static struct page *erofs_unpacked_page(struct inode *inode, pgoff_t index)
{
	struct erofs_inode *vi = EROFS_I(inode);
	pgoff_t chunk = index / EROFS_UNPACKED_PAGES;
	unsigned int low = 0, high = vi->nr_unpacked;
	struct page *page;

	while (low < high) {
		unsigned int middle = low + (high - low) / 2;

		if (vi->unpacked[middle].chunk < chunk)
			low = middle + 1;
		else
			high = middle;
	}
	if (low == vi->nr_unpacked || vi->unpacked[low].chunk != chunk)
		return NULL;
	page = uml_unpacked_pages(vi->unpacked[low].slot);
	return page ? page + index % EROFS_UNPACKED_PAGES : NULL;
}

/* The last page of @index's piece. */
static pgoff_t erofs_unpacked_last(pgoff_t index)
{
	return index | (EROFS_UNPACKED_PAGES - 1);
}

static vm_fault_t erofs_unpacked_fault(struct vm_fault *vmf)
{
	struct inode *inode = file_inode(vmf->vma->vm_file);
	struct page *page;

	if (vmf->pgoff >= DIV_ROUND_UP(i_size_read(inode), PAGE_SIZE))
		return VM_FAULT_SIGBUS;
	page = erofs_unpacked_page(inode, vmf->pgoff);
	if (!page)
		return filemap_fault(vmf);
	uml_image_window_use(page, 1);
	get_page(page);
	vmf->page = page;
	return 0;
}

static vm_fault_t erofs_unpacked_map_pages(struct vm_fault *vmf,
					   pgoff_t start, pgoff_t end)
{
	struct inode *inode = file_inode(vmf->vma->vm_file);
	pgoff_t pages = DIV_ROUND_UP(i_size_read(inode), PAGE_SIZE), last;
	vm_fault_t ret = 0;

	if (!pages || start >= pages)
		return 0;
	end = min(end, pages - 1);
	for (; start <= end; start = last + 1) {
		struct page *page = erofs_unpacked_page(inode, start);

		last = min(end, erofs_unpacked_last(start));
		if (page) {
			ret |= erofs_window_map(vmf, page, start, last);
			continue;
		}
		while (last < end && !erofs_unpacked_page(inode, last + 1))
			last = min(end, erofs_unpacked_last(last + 1));
		ret |= filemap_map_pages(vmf, start, last);
	}
	return ret;
}

static const struct vm_operations_struct erofs_unpacked_vm_ops = {
	.fault		= erofs_unpacked_fault,
	.map_pages	= erofs_unpacked_map_pages,
};

static int erofs_unpacked_mmap_prepare(struct vm_area_desc *desc)
{
	if ((desc->vm_flags & VM_SHARED) && (desc->vm_flags & VM_MAYWRITE))
		return -EINVAL;
	desc->vm_ops = &erofs_unpacked_vm_ops;
	return 0;
}

static ssize_t erofs_unpacked_read_iter(struct kiocb *iocb, struct iov_iter *to)
{
	struct inode *inode = file_inode(iocb->ki_filp);
	loff_t size = i_size_read(inode);
	ssize_t done = 0;

	while (iov_iter_count(to) && iocb->ki_pos < size) {
		loff_t pos = iocb->ki_pos;
		pgoff_t index = pos >> PAGE_SHIFT;
		loff_t end = (loff_t)(erofs_unpacked_last(index) + 1)
			<< PAGE_SHIFT;
		size_t part = min_t(loff_t, iov_iter_count(to),
				    min(end, size) - pos);
		struct page *page = erofs_unpacked_page(inode, index);
		ssize_t copied;

		if (page) {
			uml_image_window_use(page, PFN_UP(offset_in_page(pos) +
							  part));
			copied = copy_to_iter(page_address(page) +
					      offset_in_page(pos), part, to);
			iocb->ki_pos += copied;
			if (!copied)
				copied = -EFAULT;
		} else {
			size_t rest = iov_iter_count(to) - part;

			iov_iter_truncate(to, part);
			copied = generic_file_read_iter(iocb, to);
			iov_iter_reexpand(to, iov_iter_count(to) + rest);
		}
		if (copied <= 0)
			return done ?: copied;
		done += copied;
		if (copied < part)
			break;
		cond_resched();
	}
	return done;
}

static const struct file_operations erofs_unpacked_file_fops = {
	.llseek		= generic_file_llseek,
	.read_iter	= erofs_unpacked_read_iter,
	.unlocked_ioctl = erofs_ioctl,
#ifdef CONFIG_COMPAT
	.compat_ioctl   = erofs_compat_ioctl,
#endif
	.mmap_prepare	= erofs_unpacked_mmap_prepare,
	.get_unmapped_area = thp_get_unmapped_area,
	.splice_read	= copy_splice_read,
};

static u64 erofs_unpacked_position(struct inode *inode)
{
	return uml_image_window_position(EROFS_I_SB(inode)->window) +
		erofs_iloc(inode);
}

/* Finds what the host has of a compressed file. */
void erofs_unpacked_init_inode(struct inode *inode)
{
	struct erofs_inode *vi = EROFS_I(inode);

	vi->unpacked = NULL;
	vi->nr_unpacked = 0;
	vi->unpack = uml_unpacked_kept() && EROFS_I_SB(inode)->window &&
		!erofs_inode_in_metabox(inode) &&
		inode->i_size >= EROFS_UNPACKED_SMALLEST;
	if (!vi->unpack)
		return;
	vi->unpacked = uml_unpacked_find(erofs_unpacked_position(inode),
					 &vi->nr_unpacked);
	if (vi->unpacked)
		inode->i_fop = &erofs_unpacked_file_fops;
}

/* Remembers the pieces that a read through the page cache decompresses. */
void erofs_unpacked_note(struct inode *inode, loff_t pos, size_t len)
{
	struct erofs_inode *vi = EROFS_I(inode);
	pgoff_t chunk, last;
	bool first = false;

	if (!S_ISREG(inode->i_mode) || !READ_ONCE(vi->unpack) || !len ||
	    pos >= i_size_read(inode) || READ_ONCE(erofs_unpacked_giver) == current)
		return;
	last = (min_t(loff_t, pos + len, i_size_read(inode)) - 1) >>
		UML_UNPACKED_SHIFT;
	spin_lock(&erofs_unpacked_lock);
	for (chunk = pos >> UML_UNPACKED_SHIFT; chunk <= last; chunk++) {
		struct erofs_unpacked_piece *note =
			erofs_unpacked_notes + erofs_unpacked_noted;

		if (erofs_unpacked_noted == EROFS_UNPACKED_NOTES)
			break;
		if (erofs_unpacked_noted && note[-1].inode == inode &&
		    note[-1].chunk == chunk)
			continue;
		if (erofs_unpacked_page(inode, chunk * EROFS_UNPACKED_PAGES))
			continue;
		ihold(inode);
		*note = (struct erofs_unpacked_piece){ inode, chunk };
		first |= !erofs_unpacked_noted++;
	}
	spin_unlock(&erofs_unpacked_lock);
	if (first)
		queue_delayed_work(system_unbound_wq, &erofs_unpacked_work,
				   EROFS_UNPACKED_DELAY);
}

static int erofs_unpacked_compare(const void *left, const void *right)
{
	const struct erofs_unpacked_piece *a = left, *b = right;

	if (a->inode != b->inode)
		return a->inode < b->inode ? -1 : 1;
	return a->chunk < b->chunk ? -1 : a->chunk > b->chunk;
}

/* Decompresses a piece again, if the page cache has lost it, and gives it. */
static void erofs_unpacked_give_piece(struct inode *inode, pgoff_t chunk,
				      void *buffer)
{
	loff_t pos = (loff_t)chunk << UML_UNPACKED_SHIFT;
	size_t length = min_t(loff_t, i_size_read(inode) - pos,
			      1UL << UML_UNPACKED_SHIFT), done = 0;

	while (done < length) {
		struct folio *folio = read_mapping_folio(inode->i_mapping,
					(pos + done) >> PAGE_SHIFT, NULL);
		size_t part;

		if (IS_ERR(folio))
			return;
		part = min(length - done, folio_size(folio) -
			   offset_in_folio(folio, pos + done));
		memcpy_from_folio(buffer + done, folio,
				  offset_in_folio(folio, pos + done), part);
		folio_put(folio);
		done += part;
	}
	if (!uml_unpacked_store(erofs_unpacked_position(inode), chunk, buffer,
				length))
		WRITE_ONCE(EROFS_I(inode)->unpack, false);
}

static void erofs_unpacked_give(struct work_struct *work)
{
	struct erofs_unpacked_piece *pieces;
	unsigned int count, index;
	void *buffer;

	pieces = kvmalloc_array(EROFS_UNPACKED_NOTES, sizeof(*pieces),
				GFP_KERNEL);
	buffer = kmalloc(1UL << UML_UNPACKED_SHIFT, GFP_KERNEL);
	spin_lock(&erofs_unpacked_lock);
	count = erofs_unpacked_noted;
	if (!pieces || !buffer) {
		spin_unlock(&erofs_unpacked_lock);
		goto out;
	}
	memcpy(pieces, erofs_unpacked_notes, count * sizeof(*pieces));
	erofs_unpacked_noted = 0;
	spin_unlock(&erofs_unpacked_lock);

	sort(pieces, count, sizeof(*pieces), erofs_unpacked_compare, NULL);
	WRITE_ONCE(erofs_unpacked_giver, current);
	for (index = 0; index < count; index++) {
		struct inode *inode = pieces[index].inode;

		if (READ_ONCE(EROFS_I(inode)->unpack) &&
		    (!index || erofs_unpacked_compare(&pieces[index - 1],
						      &pieces[index])))
			erofs_unpacked_give_piece(inode, pieces[index].chunk,
						  buffer);
		cond_resched();
	}
	WRITE_ONCE(erofs_unpacked_giver, NULL);
	for (index = 0; index < count; index++)
		iput(pieces[index].inode);
out:
	kfree(buffer);
	kvfree(pieces);
}

/* Before a file system goes: its inodes must not be held. */
void erofs_unpacked_forget(struct super_block *sb)
{
	struct inode *inode;
	unsigned int index = 0;

	cancel_delayed_work_sync(&erofs_unpacked_work);
	spin_lock(&erofs_unpacked_lock);
	while (index < erofs_unpacked_noted) {
		inode = erofs_unpacked_notes[index].inode;
		if (inode->i_sb != sb) {
			index++;
			continue;
		}
		erofs_unpacked_notes[index] =
			erofs_unpacked_notes[--erofs_unpacked_noted];
		spin_unlock(&erofs_unpacked_lock);
		iput(inode);
		spin_lock(&erofs_unpacked_lock);
	}
	index = erofs_unpacked_noted;
	spin_unlock(&erofs_unpacked_lock);
	if (index)
		queue_delayed_work(system_unbound_wq, &erofs_unpacked_work,
				   EROFS_UNPACKED_DELAY);
}
