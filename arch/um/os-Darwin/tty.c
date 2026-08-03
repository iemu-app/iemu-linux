// SPDX-License-Identifier: GPL-2.0

#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <unistd.h>
#include <os.h>
#include "bridge.h"

int get_pty(void)
{
	int fd = darwin_uml_open("/dev/ptmx", O_RDWR, 0);

	if (fd < 0)
		return -errno;
	if (grantpt(fd) < 0 || unlockpt(fd) < 0) {
		int error = -errno;
		close(fd);
		return error;
	}
	return fd;
}
