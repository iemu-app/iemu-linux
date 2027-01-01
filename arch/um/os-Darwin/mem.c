// SPDX-License-Identifier: GPL-2.0

#include <errno.h>
#include <fcntl.h>
#include <sys/mman.h>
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
 * Puts the first @length bytes of a host file in place of guest RAM at
 * @address, shared and read-only. The range stays guest RAM to the rest of the
 * host, which reaches it as it reaches the pages around it. Returns the
 * descriptor the mapping holds on to, or a negative errno.
 */
int os_map_image(void *address, const char *file, unsigned long length)
{
	int fd = darwin_uml_open(file, O_RDONLY, 0);

	if (fd < 0)
		return -errno;
	if (mmap(address, length, PROT_READ, MAP_FIXED | MAP_SHARED, fd, 0) ==
	    MAP_FAILED) {
		int error = -errno;

		close(fd);
		return error;
	}
	return fd;
}

/* The guest uses this part of the image now: its next start reads it ahead. */
void os_image_used(int fd, unsigned long long offset, unsigned long long length)
{
	darwin_uml_image_used(fd, offset, length);
}

/* Returns whether the host has the piece now. */
int os_image_unpacked(unsigned long long position, unsigned int chunk,
		      const void *data, unsigned int length)
{
	return darwin_uml_image_unpacked(position, chunk, data, length);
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
