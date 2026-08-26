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
