/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_UM_ARM64_SET_MEMORY_H
#define _ASM_UM_ARM64_SET_MEMORY_H

#include <linux/mm_types.h>

/* UML installs kernel memory outside every guest-user address-space generation
 * and applies its static W^X protections when those host mappings are created.
 * There is no guest-visible direct-map alias to modify later: secret-memory
 * pages become visible only through the owning Linux mm's mappings.
 */
static inline int set_memory_ro(unsigned long address, int pages)
{
	return 0;
}

static inline int set_memory_rw(unsigned long address, int pages)
{
	return 0;
}

static inline int set_memory_x(unsigned long address, int pages)
{
	return 0;
}

static inline int set_memory_nx(unsigned long address, int pages)
{
	return 0;
}

static inline int set_direct_map_invalid_noflush(struct page *page)
{
	return 0;
}

static inline int set_direct_map_default_noflush(struct page *page)
{
	return 0;
}

static inline int set_direct_map_valid_noflush(struct page *page,
					unsigned int pages, bool valid)
{
	return 0;
}

static inline bool kernel_page_present(struct page *page)
{
	return true;
}

#endif
