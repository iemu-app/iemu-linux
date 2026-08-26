/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_UM_ARM64_MMAN_H
#define _ASM_UM_ARM64_MMAN_H

#include <asm-generic/mman.h>

#ifdef UML_HOST_DARWIN
#include <linux/errno.h>
#include <darwin-address-space.h>

static inline int uml_darwin_mmap_check(unsigned long address,
					unsigned long length,
					unsigned long flags)
{
	/* A zero non-fixed address asks the generic allocator to choose a range.
	 * Darwin's TASK_UNMAPPED_BASE and top-down base both live above the native
	 * kernel window.  A nonzero address is either a fixed placement or a hint;
	 * reject native-window hints rather than allowing the generic fast path to
	 * return them unchanged.
	 */
	if (address == 0 && !(flags & MAP_FIXED))
		return 0;
	return uml_darwin_guest_range(address, length) ? 0 : -EINVAL;
}

#define arch_mmap_check(address, length, flags) \
	uml_darwin_mmap_check(address, length, flags)
#endif

#endif
