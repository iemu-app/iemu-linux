// SPDX-License-Identifier: GPL-2.0

#include <linux/cache.h>
#include <linux/device.h>
#include <linux/dma-map-ops.h>
#include <linux/export.h>
#include <linux/types.h>

/* The stack protector's canary: set once by boot_init_stack_canary(). */
#ifdef CONFIG_STACKPROTECTOR
unsigned long __stack_chk_guard __ro_after_init;
EXPORT_SYMBOL(__stack_chk_guard);
#endif

char *kernel_strrchr(const char *string, int character)
{
	const char *last = NULL;

	do {
		if (*string == (char)character)
			last = string;
	} while (*string++);

	return (char *)last;
}

/*
 * The no-DMA UML configuration does not compile kernel/dma/mapping.c, but
 * arm64 still needs the page-protection hook.  When a transport selects UML's
 * DMA emulation the generic DMA implementation owns this symbol instead.
 */
#ifdef CONFIG_NO_DMA
pgprot_t dma_pgprot(struct device *dev, pgprot_t prot, unsigned long attrs)
{
	return prot;
}
#endif
