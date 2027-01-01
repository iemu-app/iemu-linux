/* SPDX-License-Identifier: GPL-2.0 */
#ifndef __UM_IMAGE_WINDOW_H
#define __UM_IMAGE_WINDOW_H

#include <linux/types.h>

struct block_device;
struct page;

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

#endif
