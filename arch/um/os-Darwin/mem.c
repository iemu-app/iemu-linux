// SPDX-License-Identifier: GPL-2.0

#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <os.h>
#include "bridge.h"

#define UML_ANONYMOUS_PHYSICAL_MEMORY_PATH "uml:anonymous-physical-memory"

int create_mem_file(unsigned long long length)
{
	int fd = darwin_uml_open(UML_ANONYMOUS_PHYSICAL_MEMORY_PATH,
				 O_RDWR, 0600);

	if (fd < 0)
		return -errno;
	if (ftruncate(fd, (off_t)length) < 0) {
		int error = -errno;
		close(fd);
		return error;
	}
	return fd;
}

/*
 * Hand a free range of guest RAM back to the host, or take a released one
 * back before the guest uses it. The offsets are physical addresses, which is
 * what the physical-memory backing is indexed by; the host decides what
 * releasing and committing mean for its memory (iOS also unwires and wires).
 */
int os_physmem_release(unsigned long long offset, unsigned long long length)
{
	if (length == 0)
		return 0;
	if (darwin_uml_physmem_release(offset, length) < 0)
		return -errno;
	return 0;
}

int os_physmem_commit(unsigned long long offset, unsigned long long length)
{
	if (length == 0)
		return 0;
	if (darwin_uml_physmem_commit(offset, length) < 0)
		return -errno;
	return 0;
}
