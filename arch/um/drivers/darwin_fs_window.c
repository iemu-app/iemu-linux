// SPDX-License-Identifier: GPL-2.0
/*
 * Files of a darwinfs share used in place.
 *
 * A file that is only read, an application's code above all, needs no copy in
 * the guest's page cache: the host has its pages in its own file cache, which
 * it can take back, and can show them in guest-physical memory.
 * files_window=<size> sets addresses aside for that (kernel/physmem.c), which
 * this file deals out in slots of 1 MiB.  A mapping that cannot write to the
 * file takes a slot for each part of the file that it touches, and a fault or
 * read then uses the host's own pages.
 *
 * Only on a share that the guest alone changes, and only while nobody in the
 * guest has the file open for writing.  A writer's open, and a truncation,
 * take the pages back first (darwinfs_window_stop()): no page table names them
 * and nothing holds a reference to them when the file changes, and later
 * faults go through the page cache.  The host's mapping and its file I/O share
 * their pages, so there is nothing to write back or to drop.
 *
 * A host page that is not in memory would stop the vCPU that touches it until
 * the disk has it.  So before the first use of 64 KiB the host is asked whether
 * it has them, and if not one of its workers reads them while the task sleeps.
 */
#define pr_fmt(fmt) "darwinfs: " fmt

#include <linux/delay.h>
#include <linux/file.h>
#include <linux/jiffies.h>
#include <linux/module.h>
#include <linux/pagemap.h>
#include <linux/rcupdate.h>
#include <linux/sizes.h>
#include <linux/slab.h>
#include <linux/uio.h>
#include <asm/host_call.h>
#include <asm/image_window.h>
#include <os.h>
#include "darwin_fs_window.h"
#include "../../../mm/internal.h"

#define SLOT_SHIFT	20
#define SLOT_SIZE	(1UL << SLOT_SHIFT)
#define SLOT_PAGES	(SLOT_SIZE >> PAGE_SHIFT)
/* What is read from the disk at once. */
#define UNIT_SHIFT	16
#define UNIT_PAGES	(1UL << (UNIT_SHIFT - PAGE_SHIFT))
/* The host's page, which its mappings are made of. */
#define HOST_PAGE	SZ_16K
/* A smaller file is not worth a slot. */
#define SMALLEST	SZ_256K
/* After a try to take a slot from another file found none, the next waits. */
#define SLOT_RETRY	HZ
/* How often the end of a slot's use is looked for, every millisecond or so,
 * before its content is cut loose from the file instead. */
#define RELEASE_TRIES	50

struct darwinfs_slot {
	/* In free_slots, used_slots or held_slots. */
	struct list_head node;
	struct page *page;
	struct inode *inode;
	pgoff_t part;
	/* A bit for each 64 KiB that the host has had in memory. */
	unsigned long loaded;
	unsigned long used_at;
	bool ready;
};

struct darwinfs_window_map {
	pgoff_t parts;
	struct darwinfs_slot *slots[] __counted_by(parts);
};

/* A slot is taken from another file only when no fault or read has used it for
 * so long, in milliseconds. */
static unsigned int slot_idle = 30000;
module_param(slot_idle, uint, 0644);

static DEFINE_SPINLOCK(window_lock);
static LIST_HEAD(free_slots);
/* Oldest first. */
static LIST_HEAD(used_slots);
/* No file's any more, but something still holds a page of them. */
static LIST_HEAD(held_slots);
static unsigned long window_full_at;
static bool window_full;
static bool window_exists __ro_after_init;

static pgoff_t file_pages(struct inode *inode)
{
	return DIV_ROUND_UP(i_size_read(inode), PAGE_SIZE);
}

static unsigned long slot_length(struct inode *inode, pgoff_t part)
{
	return min_t(loff_t, SLOT_SIZE,
		     i_size_read(inode) - ((loff_t)part << SLOT_SHIFT));
}

static bool slot_held(struct darwinfs_slot *slot)
{
	unsigned long index;

	for (index = 0; index < SLOT_PAGES; index++)
		if (page_count(slot->page + index) > 1)
			return true;
	return false;
}

static void slot_list(struct darwinfs_slot *slot, struct inode *inode,
		      struct list_head *list)
{
	spin_lock(&window_lock);
	slot->inode = inode;
	list_move_tail(&slot->node, list);
	spin_unlock(&window_lock);
}

/* The slot goes back.  Its file's map no longer has it, and neither has any
 * reader under RCU. */
static void slot_release(struct darwinfs_slot *slot, int handle)
{
	struct inode *inode = slot->inode;
	loff_t position = (loff_t)slot->part << SLOT_SHIFT;
	unsigned long index;
	int tries;

	unmap_mapping_range(inode->i_mapping, position, SLOT_SIZE, 0);
	for (tries = 0; slot_held(slot); tries++) {
		if (tries == RELEASE_TRIES) {
			os_darwinfs_map(handle, page_address(slot->page),
					ALIGN(slot_length(inode, slot->part),
					      HOST_PAGE), position, true);
			slot_list(slot, NULL, &held_slots);
			pr_info_once("files_window: pages outlived their file's use\n");
			return;
		}
		/* A fault holds its page's lock until the page table has it. */
		for (index = 0; index < SLOT_PAGES; index++)
			if (page_count(slot->page + index) > 1) {
				lock_page(slot->page + index);
				unlock_page(slot->page + index);
			}
		unmap_mapping_range(inode->i_mapping, position, SLOT_SIZE, 0);
		if (tries)
			usleep_range(500, 1000);
	}
	os_darwinfs_map(-1, page_address(slot->page), SLOT_SIZE, 0, false);
	slot_list(slot, NULL, &free_slots);
}

/* A slot of another file, which has to do without. */
static struct darwinfs_slot *slot_steal(void)
{
	struct darwinfs_slot *slot, *victim = NULL;
	struct darwinfs_window_file *file = NULL;
	struct darwinfs_window_map *map;
	struct inode *inode = NULL;

	if (READ_ONCE(window_full) &&
	    time_before(jiffies, READ_ONCE(window_full_at) + SLOT_RETRY))
		return NULL;
	spin_lock(&window_lock);
	list_for_each_entry(slot, &used_slots, node) {
		if (time_before(jiffies, READ_ONCE(slot->used_at) +
				msecs_to_jiffies(READ_ONCE(slot_idle))))
			continue;
		file = darwinfs_window_of(slot->inode);
		if (!mutex_trylock(&file->lock))
			continue;
		inode = igrab(slot->inode);
		if (inode) {
			victim = slot;
			break;
		}
		mutex_unlock(&file->lock);
	}
	spin_unlock(&window_lock);
	if (!victim) {
		WRITE_ONCE(window_full_at, jiffies);
		WRITE_ONCE(window_full, true);
		return NULL;
	}
	map = rcu_dereference_protected(file->map,
					lockdep_is_held(&file->lock));
	WRITE_ONCE(map->slots[victim->part], NULL);
	pr_info_once("files_window: full, idle files make room\n");
	synchronize_rcu();
	slot_release(victim, file->handle);
	mutex_unlock(&file->lock);
	iput(inode);
	return victim;
}

static struct darwinfs_slot *slot_find_free(void)
{
	struct darwinfs_slot *slot, *found = NULL;

	spin_lock(&window_lock);
	found = list_first_entry_or_null(&free_slots, struct darwinfs_slot,
					 node);
	if (!found)
		list_for_each_entry(slot, &held_slots, node)
			if (!slot_held(slot)) {
				found = slot;
				break;
			}
	if (found)
		list_del_init(&found->node);
	spin_unlock(&window_lock);
	return found;
}

/* Puts a part of the file into a slot of its own. */
static struct darwinfs_slot *slot_take(struct inode *inode,
				       struct darwinfs_window_file *file,
				       struct darwinfs_window_map *map,
				       pgoff_t part)
{
	struct darwinfs_slot *slot = slot_find_free();

	if (!slot && slot_steal())
		slot = slot_find_free();
	if (!slot)
		return NULL;
	if (!slot->ready) {
		unsigned long index;

		/* As the other windows' pages (uml_image_window_init()). */
		for (index = 0; index < SLOT_PAGES; index++) {
			struct folio *folio = page_folio(slot->page + index);

			folio_mark_uptodate(folio);
			folio_set_unevictable(folio);
			folio_set_referenced(folio);
		}
		slot->ready = true;
	}
	if (os_darwinfs_map(file->handle, page_address(slot->page),
			    ALIGN(slot_length(inode, part), HOST_PAGE),
			    (loff_t)part << SLOT_SHIFT, false) < 0) {
		slot_list(slot, NULL, &free_slots);
		return NULL;
	}
	slot->part = part;
	slot->loaded = 0;
	slot->used_at = jiffies;
	slot_list(slot, inode, &used_slots);
	smp_store_release(&map->slots[part], slot);
	return slot;
}

/* The slot of a part of the file, taken if need be; NULL where the page cache
 * has to do. */
static struct darwinfs_slot *slot_get(struct inode *inode, pgoff_t part)
{
	struct darwinfs_window_file *file = darwinfs_window_of(inode);
	struct darwinfs_window_map *map;
	struct darwinfs_slot *slot = NULL;

	rcu_read_lock();
	map = rcu_dereference(file->map);
	if (map && part < map->parts)
		slot = smp_load_acquire(&map->slots[part]);
	rcu_read_unlock();
	if (slot || !map)
		return slot;
	mutex_lock(&file->lock);
	map = rcu_dereference_protected(file->map,
					lockdep_is_held(&file->lock));
	if (map && part < map->parts) {
		slot = map->slots[part];
		if (!slot)
			slot = slot_take(inode, file, map, part);
	}
	mutex_unlock(&file->lock);
	return slot;
}

/* A reference to the file's page while it is in the slot, or NULL.  Whoever
 * takes the slot away waits for it. */
static struct page *slot_page(struct inode *inode, struct darwinfs_slot *slot,
			      pgoff_t index)
{
	struct darwinfs_window_map *map;
	struct page *page = NULL;

	rcu_read_lock();
	map = rcu_dereference(darwinfs_window_of(inode)->map);
	if (map && READ_ONCE(map->slots[index / SLOT_PAGES]) == slot) {
		page = slot->page + index % SLOT_PAGES;
		get_page(page);
	}
	rcu_read_unlock();
	return page;
}

/* Whether the host has the 64 KiB around the page in memory.  Never sleeps. */
static bool slot_loaded(struct inode *inode, struct darwinfs_slot *slot,
			pgoff_t index)
{
	unsigned int unit = index % SLOT_PAGES / UNIT_PAGES;
	loff_t position = (loff_t)(index / UNIT_PAGES) << UNIT_SHIFT;
	unsigned long length = min_t(loff_t, 1UL << UNIT_SHIFT,
				     i_size_read(inode) - position);

	if (READ_ONCE(slot->used_at) != jiffies)
		WRITE_ONCE(slot->used_at, jiffies);
	if (test_bit(unit, &slot->loaded))
		return true;
	if (os_darwinfs_resident(darwinfs_window_of(inode)->handle,
				 page_address(slot->page) +
					((unsigned long)unit << UNIT_SHIFT),
				 length, position) <= 0)
		return false;
	set_bit(unit, &slot->loaded);
	return true;
}

/* Has a host worker read them, and the 64 KiB beside them. */
static int slot_load(struct inode *inode, pgoff_t index, bool alone)
{
	unsigned int shift = UNIT_SHIFT + !alone;
	loff_t position = ((loff_t)index << PAGE_SHIFT) >> shift << shift;
	struct os_darwinfs_call call = {
		.call.run = os_darwinfs_call_run,
		.op = OS_DARWINFS_LOAD,
		.handle = darwinfs_window_of(inode)->handle,
		.offset = position,
		.length = min_t(loff_t, 1UL << shift,
				i_size_read(inode) - position),
	};
	long read = um_host_call(&call.call);

	return read < 0 ? read : read < call.length ? -EIO : 0;
}

static vm_fault_t darwinfs_window_fault(struct vm_fault *vmf)
{
	struct inode *inode = file_inode(vmf->vma->vm_file);
	pgoff_t index = vmf->pgoff;
	struct darwinfs_slot *slot;
	struct page *page;

	if (index >= file_pages(inode))
		return VM_FAULT_SIGBUS;
	slot = slot_get(inode, index / SLOT_PAGES);
	if (!slot)
		return filemap_fault(vmf);
	if (!slot_loaded(inode, slot, index)) {
		bool random = vmf->vma->vm_flags & VM_RAND_READ;
		struct file *pinned = maybe_unlock_mmap_for_io(vmf, NULL);
		int error = slot_load(inode, index, random);

		if (pinned) {
			fput(pinned);
			return VM_FAULT_RETRY;
		}
		if (error)
			return filemap_fault(vmf);
	}
	page = slot_page(inode, slot, index);
	if (!page)
		return filemap_fault(vmf);
	/* The lock is the fault's until the page table has the page. */
	lock_page(page);
	vmf->page = page;
	return VM_FAULT_LOCKED;
}

/* Under rcu_read_lock(). */
static vm_fault_t darwinfs_window_map_pages(struct vm_fault *vmf,
					    pgoff_t start, pgoff_t end)
{
	struct inode *inode = file_inode(vmf->vma->vm_file);
	struct darwinfs_window_map *map =
		rcu_dereference(darwinfs_window_of(inode)->map);
	pgoff_t pages = file_pages(inode), last;
	vm_fault_t ret = 0;

	if (!map)
		return filemap_map_pages(vmf, start, end);
	if (start >= pages)
		return 0;
	end = min(end, pages - 1);
	for (; start <= end; start = last + 1) {
		struct darwinfs_slot *slot =
			smp_load_acquire(&map->slots[start / SLOT_PAGES]);

		last = min(end, start | (UNIT_PAGES - 1));
		if (!slot)
			ret |= filemap_map_pages(vmf, start, last);
		else if (slot_loaded(inode, slot, start))
			ret |= uml_window_map_pages(vmf, slot->page +
					      start % SLOT_PAGES, start, last);
	}
	return ret;
}

const struct vm_operations_struct darwinfs_window_vm_ops = {
	.fault		= darwinfs_window_fault,
	.map_pages	= darwinfs_window_map_pages,
};

ssize_t darwinfs_window_read_iter(struct kiocb *iocb, struct iov_iter *to)
{
	struct inode *inode = file_inode(iocb->ki_filp);
	ssize_t done = 0;

	while (iov_iter_count(to) && iocb->ki_pos < i_size_read(inode)) {
		loff_t position = iocb->ki_pos;
		pgoff_t index = position >> PAGE_SHIFT;
		size_t part = min3(iov_iter_count(to),
				   (size_t)((1UL << UNIT_SHIFT) -
					    (position & ((1UL << UNIT_SHIFT) - 1))),
				   (size_t)(i_size_read(inode) - position));
		struct darwinfs_slot *slot = slot_get(inode, index / SLOT_PAGES);
		struct page *page = NULL;
		ssize_t copied;

		if (slot && !slot_loaded(inode, slot, index)) {
			if (iocb->ki_flags & IOCB_NOWAIT)
				return done ?: -EAGAIN;
			if (slot_load(inode, index, false))
				slot = NULL;
		}
		if (slot)
			page = slot_page(inode, slot, index);
		if (page) {
			/* One reference holds the slot. */
			copied = copy_to_iter(page_address(page) +
					      offset_in_page(position), part, to);
			put_page(page);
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

static void read_ahead_done(struct os_host_call *call)
{
	kfree(container_of(call, struct os_darwinfs_call, call));
}

void darwinfs_window_read_ahead(struct inode *inode, loff_t offset,
				loff_t length)
{
	loff_t size = i_size_read(inode);
	struct os_darwinfs_call *call;

	if (offset >= size)
		return;
	call = kmalloc(sizeof(*call), GFP_KERNEL | __GFP_NOWARN);
	if (!call)
		return;
	*call = (struct os_darwinfs_call){
		.call = { .run = os_darwinfs_call_run,
			  .done = read_ahead_done },
		.op = OS_DARWINFS_ADVISE,
		.handle = darwinfs_window_of(inode)->handle,
		.offset = offset,
		.length = length && length < size - offset ? length :
							     size - offset,
	};
	um_host_call_submit(&call->call);
}

bool darwinfs_window_start(struct inode *inode, int handle)
{
	struct darwinfs_window_file *file = darwinfs_window_of(inode);
	loff_t size = i_size_read(inode);
	struct darwinfs_window_map *map;
	pgoff_t parts;

	if (!window_exists || size < SMALLEST)
		return false;
	if (rcu_access_pointer(file->map))
		return true;
	if (inode_is_open_for_write(inode))
		return false;
	parts = DIV_ROUND_UP(size, SLOT_SIZE);
	map = kvzalloc(struct_size(map, slots, parts), GFP_KERNEL);
	if (!map)
		return false;
	map->parts = parts;
	mutex_lock(&file->lock);
	/* A writer counts itself before its open takes the lock. */
	if (rcu_access_pointer(file->map) || inode_is_open_for_write(inode) ||
	    i_size_read(inode) != size ||
	    filemap_write_and_wait(inode->i_mapping)) {
		bool started = rcu_access_pointer(file->map);

		mutex_unlock(&file->lock);
		kvfree(map);
		return started;
	}
	file->handle = handle;
	rcu_assign_pointer(file->map, map);
	mutex_unlock(&file->lock);
	invalidate_mapping_pages(inode->i_mapping, 0, -1);
	return true;
}

static void window_release(struct darwinfs_window_file *file,
			   struct darwinfs_window_map *map)
{
	pgoff_t part;

	for (part = 0; part < map->parts; part++)
		if (map->slots[part])
			slot_release(map->slots[part], file->handle);
}

void darwinfs_window_stop(struct inode *inode)
{
	struct darwinfs_window_file *file = darwinfs_window_of(inode);
	struct darwinfs_window_map *map;

	if (!window_exists)
		return;
	mutex_lock(&file->lock);
	map = rcu_dereference_protected(file->map,
					lockdep_is_held(&file->lock));
	if (map) {
		rcu_assign_pointer(file->map, NULL);
		synchronize_rcu();
		window_release(file, map);
		kvfree(map);
	}
	mutex_unlock(&file->lock);
}

void darwinfs_window_evict(struct inode *inode)
{
	struct darwinfs_window_file *file = darwinfs_window_of(inode);
	struct darwinfs_window_map *map =
		rcu_dereference_protected(file->map, true);

	if (!map)
		return;
	RCU_INIT_POINTER(file->map, NULL);
	window_release(file, map);
	kvfree(map);
}

static int __init darwinfs_window_init(void)
{
	unsigned long pages, index, count;
	struct page *page = uml_files_window(&pages);
	struct darwinfs_slot *slots;

	count = pages / SLOT_PAGES;
	if (!page || !count)
		return 0;
	slots = kvcalloc(count, sizeof(*slots), GFP_KERNEL);
	if (!slots)
		return -ENOMEM;
	for (index = 0; index < count; index++) {
		slots[index].page = page + index * SLOT_PAGES;
		list_add_tail(&slots[index].node, &free_slots);
	}
	window_exists = true;
	return 0;
}
core_initcall(darwinfs_window_init);
