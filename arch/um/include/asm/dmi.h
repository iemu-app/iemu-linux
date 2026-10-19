/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_UM_DMI_H
#define _ASM_UM_DMI_H

#include <linux/io.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/types.h>

/*
 * The kernel writes its own SMBIOS tables (arch/um/kernel/dmi.c), so a
 * mapping is a pointer into guest RAM, apart from the legacy scan window,
 * which is where the entry point is published.
 */
void *uml_dmi_remap(phys_addr_t phys, unsigned long size);

#define dmi_early_remap(x, l)	uml_dmi_remap(x, l)
#define dmi_early_unmap(x, l)	do { } while (0)
#define dmi_remap(x, l)		uml_dmi_remap(x, l)
#define dmi_unmap(x)		do { } while (0)
#define dmi_alloc(l)		kzalloc(l, GFP_KERNEL)

/*
 * Those mappings are memory. UML's memcpy_fromio() is logic_iomem's, which
 * accepts only what ioremap() returned, so the DMI core, the one includer
 * that copies through them, copies as from memory.
 */
#undef memcpy_fromio
#define memcpy_fromio(to, from, count) \
	memcpy((to), (const void __force *)(from), (count))

#endif
