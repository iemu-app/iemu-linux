// SPDX-License-Identifier: GPL-2.0

#include <os.h>

int __add_sigio_fd(int fd)
{
	(void)fd;
	return 0;
}

int add_sigio_fd(int fd)
{
	return __add_sigio_fd(fd);
}

int __ignore_sigio_fd(int fd)
{
	(void)fd;
	return 0;
}

int ignore_sigio_fd(int fd)
{
	return __ignore_sigio_fd(fd);
}

void maybe_sigio_broken(int fd)
{
	(void)fd;
}

void sigio_broken(void)
{
}
