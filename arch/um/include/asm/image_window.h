/* SPDX-License-Identifier: GPL-2.0 */
#ifndef __UM_IMAGE_WINDOW_H
#define __UM_IMAGE_WINDOW_H

#include <linux/mm_types.h>
#include <linux/types.h>

struct block_device;
struct page;
struct vm_fault;

/*
 * The pages that are @bdev's bytes, from its first on, and how many there are;
 * NULL where the host file behind it is not in guest-physical memory
 * (image_window=). The pages are reserved and read-only: a file system may map
 * them into user space and read through their kernel addresses, and holds no
 * reference to them while it is mounted.
 */
struct page *uml_image_window(struct block_device *bdev, unsigned long *pages);

/* Whether the page is one of them. */
bool uml_image_window_has(unsigned long pfn);

/*
 * Says that @pages of them from @page on are about to be used. The host reads
 * ahead at the next start what this one used, and sees no read of these pages.
 */
void uml_image_window_use(struct page *page, unsigned long pages);

/*
 * Maps the pages from @page on at a file's pages @start to @end, which lie in
 * one page table, wherever nothing is mapped yet: for a vm_operations_struct's
 * map_pages, under rcu_read_lock().
 */
vm_fault_t uml_window_map_pages(struct vm_fault *vmf, struct page *page,
				pgoff_t start, pgoff_t end);

/*
 * The addresses of files_window=: reserved pages without anything behind them,
 * in which a file system shows files of the host.
 */
struct page *uml_files_window(unsigned long *pages);

/* Where a page of image_window= lies on the disk. */
u64 uml_image_window_position(struct page *page);

/*
 * Pieces of the disk's compressed files that an earlier guest decompressed and
 * the host kept (unpacked_window=). A file is known by the position of its
 * inode on the disk, and a piece is 64 KiB of its data, or what is left of it
 * with zeros behind.
 */
#define UML_UNPACKED_SHIFT	16
#define UML_UNPACKED_MAGIC	"umlunpi1"

struct uml_unpacked_header {
	char magic[8];
	u32 entries;
	u32 reserved;
};

/* Sorted by position and chunk. */
struct uml_unpacked_chunk {
	u64 position;
	u32 chunk;
	u32 slot;
};

/* Whether the host keeps any. */
bool uml_unpacked_kept(void);

/* What it has of a file, for as long as the guest runs, or NULL. */
const struct uml_unpacked_chunk *uml_unpacked_find(u64 position,
						   unsigned int *count);

/* A piece's pages, the same kind as those of uml_image_window(), or NULL. */
struct page *uml_unpacked_pages(unsigned int slot);

/*
 * Gives the host a piece for the next guest. It takes none but what the disk's
 * release vouches for. False when it wants no more of this file.
 */
bool uml_unpacked_store(u64 position, unsigned int chunk, const void *data,
			unsigned int length);

#endif
