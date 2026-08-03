// SPDX-License-Identifier: GPL-2.0

#include <linux/device.h>
#include <linux/dma-map-ops.h>
#include <linux/types.h>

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
