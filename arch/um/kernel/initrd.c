// SPDX-License-Identifier: GPL-2.0
/*
 * Copyright (C) 2000 - 2007 Jeff Dike (jdike@{addtoit,linux.intel}.com)
 */

#include <linux/init.h>
#include <linux/memblock.h>
#include <linux/initrd.h>
#include <asm/types.h>
#include <linux/kstrtox.h>
#include <init.h>
#include <os.h>

#include "um_arch.h"

/* Changed by uml_initrd_setup, which is a setup */
static char *initrd __initdata = NULL;
static unsigned long long initrd_offset __initdata;
static unsigned long long initrd_size __initdata;
static bool initrd_offset_set __initdata;
static bool initrd_size_set __initdata;
static bool initrd_range_invalid __initdata;

int __init read_initrd(void)
{
	unsigned long long size;
	void *area;

	if (!initrd)
		return 0;

	if (initrd_range_invalid || initrd_offset_set != initrd_size_set) {
		printk(KERN_ERR "initrd_offset and initrd_size are invalid or incomplete\n");
		return 0;
	}

	if (initrd_offset_set) {
		size = initrd_size;
		area = uml_load_file_range(initrd, initrd_offset, size);
	} else
		area = uml_load_file(initrd, &size);
	if (!area)
		return 0;

	initrd_start = (unsigned long) area;
	initrd_end = initrd_start + size;
	return 0;
}

static int __init uml_initrd_setup(char *line, int *add)
{
	*add = 0;
	initrd = line;
	return 0;
}

static int __init uml_initrd_offset_setup(char *line, int *add)
{
	*add = 0;
	if (kstrtoull(line, 0, &initrd_offset))
		initrd_range_invalid = true;
	else
		initrd_offset_set = true;
	return 0;
}

static int __init uml_initrd_size_setup(char *line, int *add)
{
	*add = 0;
	if (kstrtoull(line, 0, &initrd_size))
		initrd_range_invalid = true;
	else
		initrd_size_set = true;
	return 0;
}

__uml_setup("initrd=", uml_initrd_setup,
"initrd=<initrd image>\n"
"    This is used to boot UML from an initrd image.  The argument is the\n"
"    name of the file containing the image.\n\n"
);

__uml_setup("initrd_offset=", uml_initrd_offset_setup,
"initrd_offset=<byte offset>\n"
"    Load the initrd from this byte offset inside the initrd image. This must\n"
"    be used together with initrd_size.\n\n"
);

__uml_setup("initrd_size=", uml_initrd_size_setup,
"initrd_size=<byte size>\n"
"    Load this many initrd bytes starting at initrd_offset.\n\n"
);
