// SPDX-License-Identifier: GPL-2.0
/*
 * Copyright (C) 2000 - 2007 Jeff Dike (jdike@{addtoit,linux.intel}.com)
 */

#include <linux/module.h>
#include <linux/bitmap.h>
#include <linux/blkdev.h>
#include <linux/memblock.h>
#include <linux/mm.h>
#include <linux/page_reporting.h>
#include <linux/pfn.h>
#include <linux/scatterlist.h>
#include <linux/sizes.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/workqueue.h>
#include <asm/image_window.h>
#include <asm/page.h>
#include <asm/sections.h>
#include <as-layout.h>
#include <init.h>
#include <kern.h>
#include <kern_util.h>
#include <mem.h>
#include <mem_user.h>
#include <os.h>

static int physmem_fd = -1;

#ifdef UML_HOST_DARWIN
#define UML_VHOST_USER_SHMEM_MAX_MAPS \
	(UML_VHOST_USER_SHMEM_SIZE / UML_VHOST_USER_SHMEM_ALIGNMENT)
#define UML_VHOST_USER_SHMEM_MAP_RW	1

struct uml_vhost_user_shmem_mapping {
	void *owner;
	unsigned long long fd_offset;
	unsigned long long shm_offset;
	unsigned long long length;
	int fd;
	bool mapped;
};

static DEFINE_RAW_SPINLOCK(uml_vhost_user_shmem_lock);
static struct uml_vhost_user_shmem_mapping
	uml_vhost_user_shmem_mappings[UML_VHOST_USER_SHMEM_MAX_MAPS];
/* Zero means free; otherwise the page names its mapping's first page plus one. */
static unsigned int uml_vhost_user_shmem_pages[UML_VHOST_USER_SHMEM_MAX_MAPS];
static void *uml_vhost_user_shmem_owner;
static unsigned long uml_vhost_user_shmem_phys;
static bool uml_vhost_user_shmem_reserved;
static bool uml_vhost_user_shmem_revoking;

void uml_vhost_user_shmem_reserve(void)
{
	if (uml_vhost_user_shmem_reserved)
		return;

	/* One leading alignment gap and one trailing guard bound the aperture. */
	iomem_size += UML_VHOST_USER_SHMEM_RESERVATION_SIZE;
	uml_vhost_user_shmem_reserved = true;
}

int uml_vhost_user_shmem_claim(void *owner, unsigned long long size,
			       unsigned long long *phys_out,
			       unsigned long long *size_out)
{
	unsigned long flags;
	unsigned long virt;
	int ret = 0;

	if (!owner || !phys_out || !size_out ||
	    !uml_vhost_user_shmem_reserved || size != UML_VHOST_USER_SHMEM_SIZE)
		return -EINVAL;

	virt = ALIGN(high_physmem + PAGE_SIZE,
		     UML_VHOST_USER_SHMEM_ALIGNMENT);
	if (virt < high_physmem || virt > end_iomem ||
	    end_iomem - virt < UML_VHOST_USER_SHMEM_SIZE)
		return -ERANGE;

	raw_spin_lock_irqsave(&uml_vhost_user_shmem_lock, flags);
	if (uml_vhost_user_shmem_revoking ||
	    (uml_vhost_user_shmem_owner &&
	     uml_vhost_user_shmem_owner != owner)) {
		ret = -EBUSY;
	} else {
		uml_vhost_user_shmem_owner = owner;
		uml_vhost_user_shmem_phys = __pa(virt);
		*phys_out = uml_vhost_user_shmem_phys;
		*size_out = UML_VHOST_USER_SHMEM_SIZE;
	}
	raw_spin_unlock_irqrestore(&uml_vhost_user_shmem_lock, flags);
	return ret;
}

int uml_vhost_user_shmem_map(void *owner, int fd,
			     unsigned long long fd_offset,
			     unsigned long long shm_offset,
			     unsigned long long length,
			     unsigned long long flags)
{
	struct uml_stat stat;
	struct uml_vhost_user_shmem_mapping *mapping;
	unsigned long irq_flags;
	unsigned int first, count, i;
	int ret = 0;

	if (!owner || fd < 0 || !length ||
	    flags != UML_VHOST_USER_SHMEM_MAP_RW ||
	    ((fd_offset | shm_offset | length) &
	     (UML_VHOST_USER_SHMEM_ALIGNMENT - 1)))
		return -EINVAL;
	if (fd_offset > U64_MAX - length || shm_offset > U64_MAX - length ||
	    shm_offset + length > UML_VHOST_USER_SHMEM_SIZE)
		return -ERANGE;
	if (os_stat_fd(fd, &stat) || fd_offset + length > stat.ust_size)
		return -EINVAL;
	first = shm_offset / UML_VHOST_USER_SHMEM_ALIGNMENT;
	count = length / UML_VHOST_USER_SHMEM_ALIGNMENT;

	raw_spin_lock_irqsave(&uml_vhost_user_shmem_lock, irq_flags);
	if (uml_vhost_user_shmem_owner != owner) {
		ret = -EPERM;
		goto out_unlock;
	}
	if (uml_vhost_user_shmem_revoking) {
		ret = -EBUSY;
		goto out_unlock;
	}
	for (i = first; i < first + count; i++) {
		if (uml_vhost_user_shmem_pages[i]) {
			ret = -EEXIST;
			goto out_unlock;
		}
	}
	mapping = &uml_vhost_user_shmem_mappings[first];
	*mapping = (struct uml_vhost_user_shmem_mapping) {
		.owner = owner,
		.fd_offset = fd_offset,
		.shm_offset = shm_offset,
		.length = length,
		.fd = fd,
		.mapped = true,
	};
	for (i = first; i < first + count; i++)
		uml_vhost_user_shmem_pages[i] = first + 1;

out_unlock:
	raw_spin_unlock_irqrestore(&uml_vhost_user_shmem_lock, irq_flags);
	return ret;
}

int uml_vhost_user_shmem_unmap(void *owner,
			       unsigned long long shm_offset,
			       unsigned long long length)
{
	struct uml_vhost_user_shmem_mapping *mapping;
	unsigned long flags;
	unsigned int first, count, i;
	int fd = -1;

	if (!owner || !length ||
	    ((shm_offset | length) & (UML_VHOST_USER_SHMEM_ALIGNMENT - 1)) ||
	    shm_offset > U64_MAX - length ||
	    shm_offset + length > UML_VHOST_USER_SHMEM_SIZE)
		return -EINVAL;
	first = shm_offset / UML_VHOST_USER_SHMEM_ALIGNMENT;
	count = length / UML_VHOST_USER_SHMEM_ALIGNMENT;

	raw_spin_lock_irqsave(&uml_vhost_user_shmem_lock, flags);
	if (uml_vhost_user_shmem_owner != owner || uml_vhost_user_shmem_revoking)
		goto out_unlock;
	mapping = &uml_vhost_user_shmem_mappings[first];
	if (!mapping->mapped || mapping->owner != owner ||
	    mapping->shm_offset != shm_offset || mapping->length != length)
		goto out_unlock;
	fd = mapping->fd;
	for (i = first; i < first + count; i++)
		uml_vhost_user_shmem_pages[i] = 0;
	*mapping = (struct uml_vhost_user_shmem_mapping) {};

out_unlock:
	raw_spin_unlock_irqrestore(&uml_vhost_user_shmem_lock, flags);
	if (fd < 0)
		return -ENOENT;
	os_close_file(fd);
	return 0;
}

static void uml_vhost_user_shmem_revoke(void *owner, bool release)
{
	int fds[64];
	unsigned long flags;
	unsigned int first, i, count;

	raw_spin_lock_irqsave(&uml_vhost_user_shmem_lock, flags);
	if (uml_vhost_user_shmem_owner != owner) {
		raw_spin_unlock_irqrestore(&uml_vhost_user_shmem_lock, flags);
		return;
	}
	if (release)
		uml_vhost_user_shmem_owner = NULL;
	if (uml_vhost_user_shmem_revoking) {
		raw_spin_unlock_irqrestore(&uml_vhost_user_shmem_lock, flags);
		return;
	}
	uml_vhost_user_shmem_revoking = true;
	memset(uml_vhost_user_shmem_pages, 0, sizeof(uml_vhost_user_shmem_pages));
	raw_spin_unlock_irqrestore(&uml_vhost_user_shmem_lock, flags);

	/* Keep the stack bounded and close host descriptors outside the raw lock. */
	for (first = 0; first < UML_VHOST_USER_SHMEM_MAX_MAPS;
	     first += ARRAY_SIZE(fds)) {
		count = 0;
		raw_spin_lock_irqsave(&uml_vhost_user_shmem_lock, flags);
		for (i = first; i < first + ARRAY_SIZE(fds) &&
		     i < UML_VHOST_USER_SHMEM_MAX_MAPS; i++) {
			struct uml_vhost_user_shmem_mapping *mapping =
				&uml_vhost_user_shmem_mappings[i];

			if (!mapping->mapped || mapping->owner != owner)
				continue;
			fds[count++] = mapping->fd;
			*mapping = (struct uml_vhost_user_shmem_mapping) {};
		}
		raw_spin_unlock_irqrestore(&uml_vhost_user_shmem_lock, flags);
		for (i = 0; i < count; i++)
			os_close_file(fds[i]);
	}
	raw_spin_lock_irqsave(&uml_vhost_user_shmem_lock, flags);
	uml_vhost_user_shmem_revoking = false;
	raw_spin_unlock_irqrestore(&uml_vhost_user_shmem_lock, flags);
}

void uml_vhost_user_shmem_reset(void *owner)
{
	uml_vhost_user_shmem_revoke(owner, false);
}

void uml_vhost_user_shmem_release(void *owner)
{
	uml_vhost_user_shmem_revoke(owner, true);
}

static int uml_vhost_user_shmem_phys_mapping(
	unsigned long phys, unsigned long long *offset_out)
{
	struct uml_vhost_user_shmem_mapping *mapping;
	unsigned long long offset;
	unsigned long flags;
	unsigned int index;
	int fd = -1;

	raw_spin_lock_irqsave(&uml_vhost_user_shmem_lock, flags);
	if (uml_vhost_user_shmem_revoking || phys < uml_vhost_user_shmem_phys)
		goto out_unlock;
	offset = phys - uml_vhost_user_shmem_phys;
	if (offset >= UML_VHOST_USER_SHMEM_SIZE)
		goto out_unlock;
	index = uml_vhost_user_shmem_pages[offset / UML_VHOST_USER_SHMEM_ALIGNMENT];
	if (!index)
		goto out_unlock;
	mapping = &uml_vhost_user_shmem_mappings[index - 1];
	fd = mapping->fd;
	*offset_out = mapping->fd_offset + offset - mapping->shm_offset;

out_unlock:
	raw_spin_unlock_irqrestore(&uml_vhost_user_shmem_lock, flags);
	return fd;
}
#endif

/* Changed during early boot */
unsigned long high_physmem;
EXPORT_SYMBOL(high_physmem);

void map_memory(unsigned long virt, unsigned long phys, unsigned long len,
		int r, int w, int x)
{
	__u64 offset;
	int fd, err;

	fd = phys_mapping(phys, &offset);
	err = os_map_memory((void *) virt, fd, offset, len, r, w, x);
	if (err) {
		if (err == -ENOMEM)
			printk(KERN_ERR "try increasing the host's "
			       "/proc/sys/vm/max_map_count to <physical "
			       "memory size>/4096\n");
		panic("map_memory(0x%lx, %d, 0x%llx, %ld, %d, %d, %d) failed, "
		      "err = %d\n", virt, fd, offset, len, r, w, x, err);
	}
}

#ifdef UML_HOST_DARWIN
/*
 * Files of the host in guest-physical memory.
 *
 * image_window=<size>,<file> adds <size> to the memory of mem= and maps <file>
 * there, shared and read-only. Its pages have struct pages and kernel addresses
 * as RAM has, are reserved, and hold what the file holds: a file system on the
 * disk can give them to user space instead of reading them into RAM first. The
 * host keeps them in its own file cache, which it can take back, and they are no
 * part of what the guest commits. Without the file the addresses stay unused.
 *
 * unpacked_window=<size>,<folder> does the same with <folder>/data, where the
 * host keeps what guests before this one decompressed of that disk's files, in
 * pieces that <folder>/index lists.
 *
 * files_window=<size> sets only the addresses aside.  darwinfs shows files of
 * the host's folders there, each while the guest uses it
 * (drivers/darwin_fs_window.c).
 */
struct uml_window {
	const char *file;
	unsigned long room;
	unsigned long phys;
	unsigned long pages;
	int fd;
	/* What was used so far and what the host knows of it, a bit for 64 KiB. */
	unsigned long *used;
	unsigned long *reported;
};

#define UML_WINDOW_USE_SHIFT	(16 - PAGE_SHIFT)
#define UML_WINDOW_REPORT_DELAY	(HZ / 20)

static struct uml_window image_window = { .fd = -1 };
static struct uml_window unpacked_window = { .fd = -1 };
static struct uml_window files_window = { .fd = -1 };
static struct uml_window *const uml_windows[] = {
	&image_window, &unpacked_window,
};

static const char *unpacked_folder;
static struct uml_unpacked_chunk *unpacked_index;
static unsigned int unpacked_entries;

static int __init uml_window_setup(struct uml_window *window, char *line)
{
	char *rest;

	/* The memory map ends with a whole block of the page allocator. */
	window->room = ALIGN(memparse(line, &rest), SZ_4M);
	if (*rest == ',')
		window->file = rest + 1;
	return 0;
}

static int __init uml_image_window_setup(char *line, int *add)
{
	*add = 0;
	return uml_window_setup(&image_window, line);
}

__uml_setup("image_window=", uml_image_window_setup,
"image_window=<size>,<file>\n"
"    Map <file>, which a ubd device reads, into <size> bytes behind the\n"
"    memory of mem=, so that its file system can use its pages in place.\n\n"
);

static int __init uml_unpacked_window_setup(char *line, int *add)
{
	static char data[1024] __initdata;

	*add = 0;
	uml_window_setup(&unpacked_window, line);
	unpacked_folder = unpacked_window.file;
	unpacked_window.file = NULL;
	if (unpacked_folder && unpacked_window.room &&
	    snprintf(data, sizeof(data), "%s/data", unpacked_folder) <
		    sizeof(data))
		unpacked_window.file = data;
	return 0;
}

__uml_setup("unpacked_window=", uml_unpacked_window_setup,
"unpacked_window=<size>,<folder>\n"
"    Map what the host keeps of the decompressed files of image_window='s\n"
"    disk in <folder> into <size> bytes more, and give it what is missing.\n\n"
);

static int __init uml_files_window_setup(char *line, int *add)
{
	*add = 0;
	return uml_window_setup(&files_window, line);
}

__uml_setup("files_window=", uml_files_window_setup,
"files_window=<size>\n"
"    Set <size> bytes of addresses behind the memory of mem= aside, in which\n"
"    darwinfs shows files of the host that the guest only reads.\n\n"
);

/* How much of physmem_size is windows and not RAM. */
unsigned long uml_image_window_room(void)
{
	return image_window.room + unpacked_window.room + files_window.room;
}

static void __init uml_window_map(struct uml_window *window,
				  unsigned long start, unsigned long phys)
{
	unsigned long long size;
	int err;

	if (!window->room)
		return;
	window->phys = __pa(start) + phys;
	memblock_reserve(window->phys, window->room);
	if (!window->file)
		return;
	err = os_file_size(window->file, &size);
	/* The host may have added pieces since it said how many there are. */
	if (window == &unpacked_window && err >= 0)
		size = min_t(unsigned long long, size, window->room);
	if (err < 0 || !size || ALIGN(size, SZ_16K) > window->room) {
		os_warn("image_window: cannot hold \"%s\" (%d)\n",
			window->file, err);
		return;
	}
	err = os_map_image((void *)(start + phys), window->file,
			   ALIGN(size, SZ_16K));
	if (err < 0) {
		os_warn("image_window: cannot map \"%s\" (%d)\n",
			window->file, err);
		return;
	}
	window->fd = err;
	window->pages = DIV_ROUND_UP(size, PAGE_SIZE);
	os_info("image_window: %lu MiB at %#lx\n",
		window->pages >> (20 - PAGE_SHIFT), window->phys);
}

static void __init uml_image_window_map(unsigned long start, unsigned long len)
{
	unsigned long phys = len - uml_image_window_room();

	uml_window_map(&image_window, start, phys);
	phys += image_window.room;
	uml_window_map(&unpacked_window, start, phys);
	phys += unpacked_window.room;
	uml_window_map(&files_window, start, phys);
}

/* The windows are none of the RAM the host commits. */
static void __init uml_image_window_forget(unsigned long *uncommitted,
					   unsigned long chunks,
					   unsigned int chunk_shift)
{
	unsigned long room = uml_image_window_room() >> chunk_shift;

	if (room && room < chunks)
		bitmap_clear(uncommitted, chunks - room, room);
}

static unsigned long uml_window_chunks(const struct uml_window *window)
{
	return DIV_ROUND_UP(window->pages, 1UL << UML_WINDOW_USE_SHIFT);
}

static void uml_window_report(struct uml_window *window)
{
	unsigned long first, last, chunks = uml_window_chunks(window);

	if (!window->reported)
		return;
	for (first = 0; first < chunks; first = last) {
		for (; first < chunks; first++)
			if (test_bit(first, window->used) &&
			    !test_bit(first, window->reported))
				break;
		for (last = first; last < chunks; last++) {
			if (!test_bit(last, window->used) ||
			    test_bit(last, window->reported))
				break;
			__set_bit(last, window->reported);
		}
		if (last > first)
			os_image_used(window->fd, (u64)first << 16,
				      (u64)(last - first) << 16);
		cond_resched();
	}
}

static void uml_image_window_report(struct work_struct *work)
{
	int index;

	for (index = 0; index < ARRAY_SIZE(uml_windows); index++)
		uml_window_report(uml_windows[index]);
}
static DECLARE_DELAYED_WORK(image_window_work, uml_image_window_report);

static struct uml_window *uml_window_of(unsigned long pfn)
{
	int index;

	for (index = 0; index < ARRAY_SIZE(uml_windows); index++)
		if (pfn - PHYS_PFN(uml_windows[index]->phys) <
		    uml_windows[index]->pages)
			return uml_windows[index];
	return NULL;
}

void uml_image_window_use(struct page *page, unsigned long pages)
{
	struct uml_window *window = uml_window_of(page_to_pfn(page));
	unsigned long first, last, *used;
	bool news = false;

	if (!window)
		return;
	used = smp_load_acquire(&window->used);
	if (!used)
		return;
	first = page_to_pfn(page) - PHYS_PFN(window->phys);
	last = (first + pages - 1) >> UML_WINDOW_USE_SHIFT;
	for (first >>= UML_WINDOW_USE_SHIFT; first <= last; first++)
		if (!test_bit(first, used)) {
			set_bit(first, used);
			news = true;
		}
	if (news)
		schedule_delayed_work(&image_window_work,
				      UML_WINDOW_REPORT_DELAY);
}

/* More than the host keeps. */
#define UML_UNPACKED_ENTRIES	(1U << 18)

/*
 * A guest that restarts finds pieces it added itself, behind the window that was
 * made for it. The index names them, and uml_unpacked_pages() has none of them.
 */
static void __init uml_unpacked_read_index(void)
{
	struct uml_unpacked_header header;
	unsigned long long size;
	char *path;
	int fd;

	if (!unpacked_window.pages)
		return;
	path = kasprintf(GFP_KERNEL, "%s/index", unpacked_folder);
	if (!path)
		return;
	if (os_file_size(path, &size) < 0 || size < sizeof(header))
		goto out;
	fd = os_open_file(path, of_read(OPENFLAGS()), 0);
	if (fd < 0)
		goto out;
	if (os_read_file(fd, &header, sizeof(header)) == sizeof(header) &&
	    !memcmp(header.magic, UML_UNPACKED_MAGIC, sizeof(header.magic)) &&
	    header.entries <= UML_UNPACKED_ENTRIES &&
	    size == sizeof(header) + header.entries * sizeof(*unpacked_index)) {
		size -= sizeof(header);
		unpacked_index = kvmalloc(size, GFP_KERNEL);
		if (unpacked_index &&
		    os_read_file(fd, unpacked_index, size) == size)
			unpacked_entries = header.entries;
	}
	os_close_file(fd);
out:
	kfree(path);
}

/*
 * The pages are always up to date and on no LRU list, where "unevictable" is
 * what keeps the kernel from looking for them each time they are used.
 */
static int __init uml_image_window_init(void)
{
	int which;

	for (which = 0; which < ARRAY_SIZE(uml_windows); which++) {
		struct uml_window *window = uml_windows[which];
		unsigned long index, chunks = uml_window_chunks(window);
		struct page *page = pfn_to_page(PHYS_PFN(window->phys));

		if (!window->pages)
			continue;
		window->reported = bitmap_zalloc(chunks, GFP_KERNEL);
		smp_store_release(&window->used,
				  bitmap_zalloc(chunks, GFP_KERNEL));
		for (index = 0; index < window->pages; index++, page++) {
			struct folio *folio = page_folio(page);

			folio_mark_uptodate(folio);
			folio_set_unevictable(folio);
			folio_set_referenced(folio);
		}
	}
	uml_unpacked_read_index();
	return 0;
}
core_initcall(uml_image_window_init);

struct page *uml_image_window(struct block_device *bdev, unsigned long *pages)
{
	unsigned long long first = get_start_sect(bdev);

	if (!image_window.pages || strcmp(bdev->bd_disk->disk_name, "ubda") ||
	    !IS_ALIGNED(first, PAGE_SECTORS))
		return NULL;
	first >>= PAGE_SECTORS_SHIFT;
	if (first >= image_window.pages)
		return NULL;
	*pages = min_t(unsigned long long, image_window.pages - first,
		       bdev_nr_sectors(bdev) >> PAGE_SECTORS_SHIFT);
	return pfn_to_page(PHYS_PFN(image_window.phys) + first);
}

bool uml_image_window_has(unsigned long pfn)
{
	return uml_window_of(pfn) != NULL;
}

struct page *uml_files_window(unsigned long *pages)
{
	*pages = files_window.room >> PAGE_SHIFT;
	return *pages ? pfn_to_page(PHYS_PFN(files_window.phys)) : NULL;
}

u64 uml_image_window_position(struct page *page)
{
	return (u64)(page_to_pfn(page) - PHYS_PFN(image_window.phys))
		<< PAGE_SHIFT;
}

bool uml_unpacked_kept(void)
{
	return unpacked_folder != NULL;
}

const struct uml_unpacked_chunk *uml_unpacked_find(u64 position,
						   unsigned int *count)
{
	unsigned int low = 0, high = unpacked_entries, first;

	while (low < high) {
		unsigned int middle = low + (high - low) / 2;

		if (unpacked_index[middle].position < position)
			low = middle + 1;
		else
			high = middle;
	}
	for (first = low; low < unpacked_entries &&
	     unpacked_index[low].position == position; low++)
		;
	*count = low - first;
	return low > first ? unpacked_index + first : NULL;
}

struct page *uml_unpacked_pages(unsigned int slot)
{
	if (slot >= unpacked_window.pages >> UML_WINDOW_USE_SHIFT)
		return NULL;
	return pfn_to_page(PHYS_PFN(unpacked_window.phys) +
			   ((unsigned long)slot << UML_WINDOW_USE_SHIFT));
}

bool uml_unpacked_store(u64 position, unsigned int chunk, const void *data,
			unsigned int length)
{
	return os_image_unpacked(position, chunk, data, length) > 0;
}
#else
struct page *uml_image_window(struct block_device *bdev, unsigned long *pages)
{
	return NULL;
}

bool uml_image_window_has(unsigned long pfn)
{
	return false;
}

struct page *uml_files_window(unsigned long *pages)
{
	*pages = 0;
	return NULL;
}

void uml_image_window_use(struct page *page, unsigned long pages)
{
}

u64 uml_image_window_position(struct page *page)
{
	return 0;
}

bool uml_unpacked_kept(void)
{
	return false;
}

const struct uml_unpacked_chunk *uml_unpacked_find(u64 position,
						   unsigned int *count)
{
	*count = 0;
	return NULL;
}

struct page *uml_unpacked_pages(unsigned int slot)
{
	return NULL;
}

bool uml_unpacked_store(u64 position, unsigned int chunk, const void *data,
			unsigned int length)
{
	return false;
}
#endif

/**
 * setup_physmem() - Setup physical memory for UML
 * @start:	Start address of the physical kernel memory,
 *		i.e start address of the executable image.
 * @reserve_end:	end address of the physical kernel memory.
 * @len:	Length of total physical memory that should be mapped/made
 *		available, in bytes.
 *
 * Creates an unlinked temporary file of size (len) and memory maps
 * it on the last executable image address (uml_reserved).
 *
 * The offset is needed as the length of the total physical memory
 * (len) includes the size of the memory used be the executable image,
 * but the mapped-to address is the last address of the executable image
 * (uml_reserved == end address of executable image).
 *
 * The memory mapped memory of the temporary file is used as backing memory
 * of all user space processes/kernel tasks.
 */
void __init setup_physmem(unsigned long start, unsigned long reserve_end,
			  unsigned long len)
{
	unsigned long reserve = reserve_end - start;
	unsigned long map_size = len - reserve;
	int err;

	if (len <= reserve) {
		os_warn("Too few physical memory! Needed=%lu, given=%lu\n",
			reserve, len);
		exit(1);
	}

	physmem_fd = create_mem_file(len);

	err = os_map_memory((void *) reserve_end, physmem_fd, reserve,
			    map_size, 1, 1, 1);
	if (err < 0) {
		os_warn("setup_physmem - mapping %lu bytes of memory at 0x%p "
			"failed - errno = %d\n", map_size,
			(void *) reserve_end, err);
		exit(1);
	}

	/*
	 * Special kludge - This page will be mapped in to userspace processes
	 * from physmem_fd, so it needs to be written out there.
	 */
	os_seek_file(physmem_fd, __pa(__syscall_stub_start));
	os_write_file(physmem_fd, __syscall_stub_start, PAGE_SIZE);

	memblock_add(__pa(start), len);
	memblock_reserve(__pa(start), reserve);
#ifdef UML_HOST_DARWIN
	uml_image_window_map(start, len);
#endif

	min_low_pfn = PFN_UP(__pa(reserve_end));
	max_low_pfn = min_low_pfn + (map_size >> PAGE_SHIFT);
}

#ifdef CONFIG_PAGE_REPORTING
/*
 * Guest RAM on demand.
 *
 * mem= is a ceiling, not a reservation. The host backs guest RAM with
 * anonymous memory: macOS faults it in on first touch, and physical iOS wires
 * it so that it is never compressed. Either way nothing gave pages back, so a
 * guest that once peaked stayed expensive for the rest of its life, which is
 * the wrong shape for a phone.
 *
 * Guest RAM therefore starts uncommitted. mem_init() commits what memblock
 * handed out before the page allocator existed, and arch_alloc_page() commits
 * a chunk the first time the allocator hands out one of its pages, outside
 * the zone lock and before the caller can touch it. A host that wires guest
 * RAM wires it then, so the footprint follows what the guest has used rather
 * than what it was offered. The chunk's first user holds its stripe of
 * physmem_commit_locks across the host call and clears the chunk's bit only
 * once the call has returned, so another user of the chunk waits for the
 * commit instead of running ahead of it.
 *
 * The buddy allocator also knows which pages are free again. Free-page
 * reporting hands them back to the host, which drops them from the process
 * footprint and, on iOS, unwires them. A released range has to be committed
 * again before the guest uses it: the host keeps its contents only until it
 * needs the memory, counts it as free until then, and leaves it unwired. A
 * release the host refuses may still have released part of its range, so its
 * chunks are marked released all the same and the next use commits them.
 *
 * Releases and commits cover whole chunks of 2^UML_PHYSMEM_CHUNK_ORDER pages,
 * the minimum reporting order, so one bit per chunk records what the host
 * holds. The order is deliberately well below pageblock_order. A pageblock
 * is 4 MiB, and a busy guest rarely has a whole one free; 32 KiB, two host
 * pages, keeps more of the free memory out of the footprint for one host
 * call per 8 pages. A larger page_reporting.page_reporting_order= still
 * works. A smaller one reports ranges this code leaves committed.
 */
#define UML_PAGE_REPORTING_ORDER 3
#define UML_PHYSMEM_CHUNK_ORDER UML_PAGE_REPORTING_ORDER
#define UML_PHYSMEM_CHUNK_PAGES (1UL << UML_PHYSMEM_CHUNK_ORDER)

/* One bit per chunk the host does not hold for the guest. */
static unsigned long *physmem_uncommitted;
static unsigned long physmem_chunks;
static atomic_long_t physmem_uncommitted_chunks = ATOMIC_LONG_INIT(0);
static bool physmem_release_failed;
static bool physmem_reporting;
/* Ranges reporting has handed over, and chunks released, since boot. */
static atomic_long_t physmem_reported_ranges = ATOMIC_LONG_INIT(0);
static atomic_long_t physmem_released_chunks = ATOMIC_LONG_INIT(0);

/*
 * A released chunk's first user commits it holding the chunk's stripe with
 * interrupts off, and clears the chunk's bit only once the host call has
 * returned. Anyone else who finds the bit set waits on the stripe, so no page
 * of a chunk reaches its caller before the host holds the chunk again. A
 * stripe is a leaf: nothing else is taken while it is held, and no path holds
 * two.
 */
#define UML_PHYSMEM_COMMIT_LOCKS 64
static raw_spinlock_t physmem_commit_locks[UML_PHYSMEM_COMMIT_LOCKS];

/*
 * Commit count chunks from chunk on. The last chunk of RAM can be partial:
 * physmem_size is whole host pages, not whole chunks, and the host refuses a
 * range that ends beyond it. Returns 0 or a negative errno; the caller
 * reports it.
 */
static int physmem_commit(unsigned long chunk, unsigned long count,
			  unsigned long long *offset, unsigned long long *length)
{
	unsigned long long end =
		PFN_PHYS((chunk + count) << UML_PHYSMEM_CHUNK_ORDER);

	*offset = PFN_PHYS(chunk << UML_PHYSMEM_CHUNK_ORDER);
	if (end > physmem_size)
		end = physmem_size;
	*length = end - *offset;
	return os_physmem_commit(*offset, *length);
}

static void physmem_commit_failed(unsigned long long offset,
				  unsigned long long length, int err)
{
	/*
	 * The pages are usable either way; the host only failed to count or
	 * wire them. Say so once rather than on every allocation.
	 */
	pr_warn_once("Darwin guest RAM: host could not commit %llu bytes at %llx (%d)\n",
		     length, offset, err);
}

void __init uml_physmem_commit_init(void)
{
	int i;

	for (i = 0; i < UML_PHYSMEM_COMMIT_LOCKS; i++)
		raw_spin_lock_init(&physmem_commit_locks[i]);
	physmem_chunks = DIV_ROUND_UP(max_pfn, UML_PHYSMEM_CHUNK_PAGES);
	physmem_uncommitted = memblock_alloc(
		BITS_TO_LONGS(physmem_chunks) * sizeof(unsigned long),
		SMP_CACHE_BYTES);
	if (!physmem_uncommitted)
		panic("Darwin guest RAM: no chunk map for %lu chunks\n",
		      physmem_chunks);
	bitmap_fill(physmem_uncommitted, physmem_chunks);
	uml_image_window_forget(physmem_uncommitted, physmem_chunks,
				PAGE_SHIFT + UML_PHYSMEM_CHUNK_ORDER);
}

/*
 * Called after memblock_free_all(), while memblock still describes what it
 * handed out: the kernel image, the memory map, early page tables and every
 * other allocation made before the page allocator existed. None of it passes
 * arch_alloc_page(), so it is committed here.
 */
void __init uml_physmem_commit_reserved(void)
{
	phys_addr_t start, end;
	unsigned long chunk, last;
	u64 index;

	/*
	 * One CPU runs here, before SMP bring-up, so the bits need no stripe
	 * and the non-atomic clear is enough.
	 */
	for_each_reserved_mem_range(index, &start, &end) {
		if (start >= end)
			continue;
		chunk = PHYS_PFN(start) >> UML_PHYSMEM_CHUNK_ORDER;
		last = min((PHYS_PFN(end - 1) >> UML_PHYSMEM_CHUNK_ORDER) + 1,
			   physmem_chunks);
		while (chunk < last) {
			unsigned long long offset, length;
			unsigned long run;
			int err;

			chunk = find_next_bit(physmem_uncommitted, last, chunk);
			if (chunk >= last)
				break;
			run = find_next_zero_bit(physmem_uncommitted, last,
						 chunk) - chunk;
			bitmap_clear(physmem_uncommitted, chunk, run);
			err = physmem_commit(chunk, run, &offset, &length);
			if (err)
				physmem_commit_failed(offset, length, err);
			chunk += run;
		}
	}
	atomic_long_set(&physmem_uncommitted_chunks,
			bitmap_weight(physmem_uncommitted, physmem_chunks));
}

void arch_alloc_page(struct page *page, int order)
{
	unsigned long pfn, chunk, last;

	/*
	 * Once every chunk is committed and none is released, the allocation
	 * fast path is one load. A zero count is published after the commits
	 * that brought it there returned.
	 */
	if (!atomic_long_read_acquire(&physmem_uncommitted_chunks))
		return;
	pfn = page_to_pfn(page);
	chunk = pfn >> UML_PHYSMEM_CHUNK_ORDER;
	last = (pfn + (1UL << order) - 1) >> UML_PHYSMEM_CHUNK_ORDER;
	for (; chunk <= last && chunk < physmem_chunks; chunk++) {
		raw_spinlock_t *lock;
		unsigned long long offset = 0, length = 0;
		unsigned long flags;
		int err = 0;

		/* A clear bit was cleared after its chunk's commit returned. */
		if (!test_bit_acquire(chunk, physmem_uncommitted))
			continue;
		lock = &physmem_commit_locks[chunk % UML_PHYSMEM_COMMIT_LOCKS];
		raw_spin_lock_irqsave(lock, flags);
		/* The stripe's previous holder may have committed it. */
		if (test_bit(chunk, physmem_uncommitted)) {
			err = physmem_commit(chunk, 1, &offset, &length);
			/*
			 * A failed commit still counts: the pages are usable
			 * and the host's bits already say held, so a retry
			 * would change nothing.
			 */
			clear_bit_unlock(chunk, physmem_uncommitted);
			atomic_long_dec_return_release(&physmem_uncommitted_chunks);
		}
		raw_spin_unlock_irqrestore(lock, flags);
		if (err)
			physmem_commit_failed(offset, length, err);
	}
}

static int uml_report_free_pages(struct page_reporting_dev_info *prdev,
				 struct scatterlist *sgl, unsigned int nents)
{
	struct scatterlist *sg;
	unsigned int index;

	if (READ_ONCE(physmem_release_failed))
		return 0;
	atomic_long_add(nents, &physmem_reported_ranges);
	for_each_sg(sgl, sg, nents, index) {
		unsigned long pfn = page_to_pfn(sg_page(sg));
		unsigned long pages = sg->length >> PAGE_SHIFT;
		unsigned long chunk, count;
		unsigned long long offset = PFN_PHYS(pfn);
		int err;

		/*
		 * Only whole chunks of guest RAM are released. A reported range
		 * is a free buddy block, so it is aligned to its own size; a
		 * smaller one than a chunk stays committed.
		 */
		if (!IS_ALIGNED(pfn, UML_PHYSMEM_CHUNK_PAGES) ||
		    !IS_ALIGNED(pages, UML_PHYSMEM_CHUNK_PAGES) ||
		    offset + sg->length > physmem_size)
			continue;
		chunk = pfn >> UML_PHYSMEM_CHUNK_ORDER;
		count = pages >> UML_PHYSMEM_CHUNK_ORDER;
		if (chunk + count > physmem_chunks)
			continue;
		err = os_physmem_release(offset, sg->length);
		/*
		 * A release that fails can still have released part of the
		 * range, and the host may count all of it released. Treat it
		 * as released either way: its next use commits it, and the
		 * commit takes back whatever the release changed.
		 *
		 * The pages are isolated from the free lists until this callback
		 * returns, and the zone lock orders these bits before any
		 * allocation of them.
		 */
		for (; count; count--, chunk++) {
			if (!test_and_set_bit(chunk, physmem_uncommitted)) {
				atomic_long_inc(&physmem_uncommitted_chunks);
				if (!err)
					atomic_long_inc(&physmem_released_chunks);
			}
		}
		if (err) {
			/*
			 * Stop trying rather than failing a reporting cycle
			 * every two seconds for the rest of the boot. Losing
			 * the optimization must not cost the guest anything
			 * else.
			 */
			WRITE_ONCE(physmem_release_failed, true);
			pr_warn("Darwin free-page reporting disabled: host refused to release %x bytes at %llx (%d)\n",
				sg->length, offset, err);
			return 0;
		}
	}
	return 0;
}

static struct page_reporting_dev_info uml_page_reporting = {
	.report = uml_report_free_pages,
	.order = UML_PAGE_REPORTING_ORDER,
};

static int __init uml_page_reporting_init(void)
{
	int err = page_reporting_register(&uml_page_reporting);

	if (err) {
		pr_warn("Darwin free-page reporting unavailable (%d)\n", err);
		return 0;
	}
	WRITE_ONCE(physmem_reporting, true);
	pr_info("Darwin free-page reporting returns free guest memory to the host\n");
	return 0;
}
late_initcall(uml_page_reporting_init);

/* Bounds uml_physmem_release_free() on a guest that keeps freeing memory. */
#define UML_PHYSMEM_RELEASE_PASSES 64

/*
 * Reporting hands each free list over a sixteenth at a time, two seconds
 * apart, so what a large reclaim frees reaches the host over half a minute.
 * A host about to stop scheduling the guest cannot wait that long, and a
 * system suspend freezes the reporting work. This runs reporting now, pass
 * after pass, until one finds nothing left to hand over, and returns the
 * bytes the host took back.
 */
unsigned long uml_physmem_release_free(void)
{
	long released = atomic_long_read(&physmem_released_chunks);
	long reported;
	int pass;

	if (!READ_ONCE(physmem_reporting))
		return 0;
	/* Pages in per-CPU lists are not on the free lists reporting reads. */
	drain_all_pages(NULL);
	for (pass = 0; pass < UML_PHYSMEM_RELEASE_PASSES; pass++) {
		reported = atomic_long_read(&physmem_reported_ranges);
		mod_delayed_work(system_freezable_wq, &uml_page_reporting.work, 0);
		flush_delayed_work(&uml_page_reporting.work);
		if (READ_ONCE(physmem_release_failed) ||
		    atomic_long_read(&physmem_reported_ranges) == reported)
			break;
	}
	return (unsigned long)(atomic_long_read(&physmem_released_chunks) -
			       released) << (UML_PHYSMEM_CHUNK_ORDER + PAGE_SHIFT);
}
#endif /* CONFIG_PAGE_REPORTING */

int phys_mapping(unsigned long phys, unsigned long long *offset_out)
{
	int fd = -1;

	if (phys < physmem_size) {
		fd = physmem_fd;
		*offset_out = phys;
	}
	else if (phys < __pa(end_iomem)) {
		struct iomem_region *region = iomem_regions;

		while (region != NULL) {
			if ((phys >= region->phys) &&
			    (phys < region->phys + region->size)) {
				fd = region->fd;
				*offset_out = phys - region->phys;
				break;
			}
			region = region->next;
		}
#ifdef UML_HOST_DARWIN
		if (fd < 0)
			fd = uml_vhost_user_shmem_phys_mapping(phys, offset_out);
#endif
	}

	return fd;
}
EXPORT_SYMBOL(phys_mapping);

static int __init uml_mem_setup(char *line, int *add)
{
	char *retptr;

	*add = 0;
	physmem_size = memparse(line,&retptr);
	return 0;
}
__uml_setup("mem=", uml_mem_setup,
"mem=<Amount of desired ram>\n"
"    This controls how much \"physical\" memory the kernel allocates\n"
"    for the system. The size is specified as a number followed by\n"
"    one of 'k', 'K', 'm', 'M', which have the obvious meanings.\n"
"    This is not related to the amount of memory in the host.  It can\n"
"    be more, and the excess, if it's ever used, will just be swapped out.\n"
"	Example: mem=64M\n\n"
);

__uml_setup("iomem=", parse_iomem,
"iomem=<name>,<file>\n"
"    Configure <file> as an IO memory region named <name>.\n\n"
);

/*
 * This list is constructed in parse_iomem and addresses filled in
 * setup_iomem, both of which run during early boot.  Afterwards, it's
 * unchanged.
 */
struct iomem_region *iomem_regions;

/* Initialized in parse_iomem and unchanged thereafter */
int iomem_size;

unsigned long find_iomem(char *driver, unsigned long *len_out)
{
	struct iomem_region *region = iomem_regions;

	while (region != NULL) {
		if (!strcmp(region->driver, driver)) {
			*len_out = region->size;
			return region->virt;
		}

		region = region->next;
	}

	return 0;
}
EXPORT_SYMBOL(find_iomem);

static int setup_iomem(void)
{
	struct iomem_region *region = iomem_regions;
	unsigned long iomem_start = high_physmem + PAGE_SIZE;
	int err;

	while (region != NULL) {
		err = os_map_memory((void *) iomem_start, region->fd, 0,
				    region->size, 1, 1, 0);
		if (err)
			printk(KERN_ERR "Mapping iomem region for driver '%s' "
			       "failed, errno = %d\n", region->driver, -err);
		else {
			region->virt = iomem_start;
			region->phys = __pa(region->virt);
		}

		iomem_start += region->size + PAGE_SIZE;
		region = region->next;
	}

	return 0;
}

__initcall(setup_iomem);
