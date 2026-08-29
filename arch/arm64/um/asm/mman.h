/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_UM_ARM64_MMAN_H
#define _ASM_UM_ARM64_MMAN_H

#ifdef CONFIG_UML_X86_64_USERSPACE_ONLY
#define MAP_32BIT	0x40
#define MAP_ABOVE4G	0x80
#endif

#include <asm-generic/mman.h>

#ifdef UML_HOST_DARWIN
#include <linux/errno.h>
#include <darwin-address-space.h>

/*
 * The kernel's native window, which holds guest RAM and the kernel's own
 * mappings, is inside the task's address range and must stay out of every
 * user mapping.  A fixed placement that touches it is refused; one beyond the
 * range gets get_unmapped_area()'s ENOMEM, as it does natively.
 */
static inline int uml_darwin_mmap_check(unsigned long address,
					unsigned long length,
					unsigned long flags)
{
	unsigned long native_start = uml_darwin_native_address_start();
	unsigned long native_end = uml_darwin_native_address_end();

	if (!(flags & MAP_FIXED) || address >= native_end)
		return 0;
	if (address >= native_start || length > native_start - address)
		return -EINVAL;
	return 0;
}

#define arch_mmap_check(address, length, flags) \
	uml_darwin_mmap_check(address, length, flags)

/*
 * A hint that names no place the guest can map is ignored, as it is natively
 * for a pointer above the task's range, a tagged one included.  The generic
 * allocator would return a hint inside the native window unchanged when
 * nothing is mapped there, so arch_get_unmapped_area() drops it first.
 */
static inline unsigned long uml_darwin_mmap_hint(unsigned long address,
						 unsigned long length,
						 unsigned long flags)
{
	if (!(flags & MAP_FIXED) && address &&
	    !uml_darwin_guest_range(address, length))
		return 0;
	return address;
}

/* arch/arm64/um/mmap.c applies uml_darwin_mmap_hint(). */
#define HAVE_ARCH_UNMAPPED_AREA
#define HAVE_ARCH_UNMAPPED_AREA_TOPDOWN
#endif

#endif
