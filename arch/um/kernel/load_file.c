// SPDX-License-Identifier: GPL-2.0
/*
 * Copyright (C) 2000 - 2007 Jeff Dike (jdike@{addtoit,linux.intel}.com)
 */
#include <linux/limits.h>
#include <linux/memblock.h>
#include <os.h>

#include "um_arch.h"

static int __init __uml_load_file(const char *filename, void *buf,
				  unsigned long long offset,
				  unsigned long long size)
{
	unsigned long long completed = 0;
	int fd;

	fd = os_open_file(filename, of_read(OPENFLAGS()), 0);
	if (fd < 0) {
		printk(KERN_ERR "Opening '%s' failed - err = %d\n", filename,
		       -fd);
		return -1;
	}
	while (completed < size) {
		unsigned long long remaining = size - completed;
		int chunk = remaining > INT_MAX ? INT_MAX : remaining;
		int n = os_pread_file(fd, (char *)buf + completed, chunk,
				      offset + completed);

		if (n != chunk) {
			printk(KERN_ERR
			       "Read of %d bytes at %llu from '%s' failed, err = %d\n",
			       chunk, offset + completed, filename, -n);
			os_close_file(fd);
			return -1;
		}
		completed += chunk;
	}

	os_close_file(fd);
	return 0;
}

static void *__init uml_load_file_span(const char *filename,
				       unsigned long long offset,
				       unsigned long long size)
{
	void *area;

	area = memblock_alloc_or_panic(size, SMP_CACHE_BYTES);

	if (__uml_load_file(filename, area, offset, size)) {
		memblock_free(area, size);
		return NULL;
	}

	return area;
}

void *uml_load_file_range(const char *filename, unsigned long long offset,
			  unsigned long long size)
{
	unsigned long long file_size;

	if (!filename || os_file_size(filename, &file_size))
		return NULL;
	if (size == 0 || offset > file_size || size > file_size - offset) {
		printk(KERN_ERR "Requested range is outside \"%s\"\n", filename);
		return NULL;
	}
	return uml_load_file_span(filename, offset, size);
}

void *uml_load_file(const char *filename, unsigned long long *size)
{
	*size = 0;
	if (!filename)
		return NULL;
	if (os_file_size(filename, size))
		return NULL;
	if (*size == 0) {
		printk(KERN_ERR "\"%s\" is empty\n", filename);
		return NULL;
	}
	return uml_load_file_span(filename, 0, *size);
}
