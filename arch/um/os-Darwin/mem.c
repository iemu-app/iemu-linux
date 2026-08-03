// SPDX-License-Identifier: GPL-2.0

#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <os.h>

int create_mem_file(unsigned long long length)
{
	const char *tmpdir = getenv("TMPDIR");
	char *name;
	size_t length_needed;
	int fd;

	if (tmpdir == NULL || tmpdir[0] == '\0')
		tmpdir = "/tmp";
	length_needed = strlen(tmpdir) + sizeof("/uml-phys-XXXXXX");
	name = malloc(length_needed);
	if (name == NULL)
		return -ENOMEM;

	memcpy(name, tmpdir, strlen(tmpdir));
	memcpy(name + strlen(tmpdir), "/uml-phys-XXXXXX",
	       sizeof("/uml-phys-XXXXXX"));
	fd = mkstemp(name);
	if (fd < 0) {
		fd = -errno;
		free(name);
		return fd;
	}
	unlink(name);
	free(name);
	if (ftruncate(fd, (off_t)length) < 0) {
		int error = -errno;
		close(fd);
		return error;
	}
	return fd;
}
