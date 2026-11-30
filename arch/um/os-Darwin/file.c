// SPDX-License-Identifier: GPL-2.0

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/uio.h>
#include <sys/un.h>
#include <unistd.h>
#include <os.h>
#include "bridge.h"

static void copy_stat(struct uml_stat *destination, const struct stat *source)
{
	destination->ust_dev = (int)source->st_dev;
	destination->ust_ino = source->st_ino;
	destination->ust_mode = source->st_mode;
	destination->ust_nlink = (int)source->st_nlink;
	destination->ust_uid = source->st_uid;
	destination->ust_gid = source->st_gid;
	destination->ust_size = source->st_size;
	destination->ust_blksize = source->st_blksize;
	destination->ust_blocks = source->st_blocks;
	destination->ust_atime = source->st_atimespec.tv_sec;
	destination->ust_mtime = source->st_mtimespec.tv_sec;
	destination->ust_ctime = source->st_ctimespec.tv_sec;
}

int os_stat_fd(const int fd, struct uml_stat *buffer)
{
	struct stat status;

	if (fstat(fd, &status) < 0)
		return -errno;
	if (buffer != NULL)
		copy_stat(buffer, &status);
	return 0;
}

int os_stat_file(const char *path, struct uml_stat *buffer)
{
	struct stat status;

	if (stat(path, &status) < 0)
		return -errno;
	if (buffer != NULL)
		copy_stat(buffer, &status);
	return 0;
}

int os_access(const char *path, int mode)
{
	int host_mode = 0;

	if (mode & OS_ACC_R_OK)
		host_mode |= R_OK;
	if (mode & OS_ACC_W_OK)
		host_mode |= W_OK;
	if (mode & OS_ACC_X_OK)
		host_mode |= X_OK;
	if (access(path, host_mode) < 0)
		return -errno;
	return 0;
}

int os_ioctl_generic(int fd, unsigned int command, unsigned long argument)
{
	int result = darwin_uml_ioctl(fd, command, (void *)argument);

	return result < 0 ? -errno : result;
}

int os_file_type(char *path)
{
	struct uml_stat status;
	int error = os_stat_file(path, &status);

	if (error < 0)
		return error;
	if (S_ISDIR(status.ust_mode))
		return OS_TYPE_DIR;
	if (S_ISLNK(status.ust_mode))
		return OS_TYPE_SYMLINK;
	if (S_ISCHR(status.ust_mode))
		return OS_TYPE_CHARDEV;
	if (S_ISBLK(status.ust_mode))
		return OS_TYPE_BLOCKDEV;
	if (S_ISFIFO(status.ust_mode))
		return OS_TYPE_FIFO;
	if (S_ISSOCK(status.ust_mode))
		return OS_TYPE_SOCK;
	return OS_TYPE_FILE;
}

int os_file_mode(const char *path, struct openflags *mode)
{
	*mode = OPENFLAGS();
	if (access(path, R_OK) == 0)
		*mode = of_read(*mode);
	else if (errno != EACCES)
		return -errno;
	if (access(path, W_OK) == 0)
		*mode = of_write(*mode);
	else if (errno != EACCES)
		return -errno;
	return 0;
}

int os_open_file(const char *path, struct openflags flags, int mode)
{
	int host_flags = flags.r && flags.w ? O_RDWR :
		flags.w ? O_WRONLY : O_RDONLY;
	int fd;

	if (flags.s)
		host_flags |= O_SYNC;
	if (flags.c)
		host_flags |= O_CREAT;
	if (flags.t)
		host_flags |= O_TRUNC;
	if (flags.e)
		host_flags |= O_EXCL;
	if (flags.a)
		host_flags |= O_APPEND;
	fd = darwin_uml_open(path, host_flags, mode);
	if (fd < 0)
		return -errno;
	if (flags.cl && darwin_uml_fcntl(fd, F_SETFD, FD_CLOEXEC) < 0) {
		int error = -errno;
		close(fd);
		return error;
	}
	return fd;
}

int os_connect_socket(const char *name)
{
	struct sockaddr_un address = { .sun_family = AF_UNIX };
	char *end;
	long inherited;
	int fd;

	/*
	 * The app-linked GPU backend uses a socketpair so the complete graphics
	 * stack stays inside the emulator process on sandboxed Apple platforms.
	 */
	if (!strncmp(name, "fd=", 3)) {
		errno = 0;
		inherited = strtol(name + 3, &end, 10);
		if (errno || *end || inherited < 0 || inherited > INT_MAX)
			return -EINVAL;
		fd = (int)inherited;
		if (darwin_uml_fcntl(fd, F_GETFD, 0) < 0)
			return -errno;
		return fd;
	}

	if (strlcpy(address.sun_path, name, sizeof(address.sun_path)) >=
	    sizeof(address.sun_path))
		return -ENAMETOOLONG;
	fd = socket(AF_UNIX, SOCK_STREAM, 0);
	if (fd < 0)
		return -errno;
	if (connect(fd, (struct sockaddr *)&address, sizeof(address)) < 0) {
		int error = -errno;
		close(fd);
		return error;
	}
	return fd;
}

int os_dup_file(int fd)
{
	int duplicate = dup(fd);
	return duplicate < 0 ? -errno : duplicate;
}

void os_close_file(int fd)
{
	if (fd >= 0)
		close(fd);
}

int os_seek_file(int fd, unsigned long long offset)
{
	off_t actual = lseek(fd, (off_t)offset, SEEK_SET);
	return actual == (off_t)offset ? 0 : -errno;
}

int os_read_file(int fd, void *buffer, int length)
{
	ssize_t result = read(fd, buffer, (size_t)length);
	return result < 0 ? -errno : (int)result;
}

int os_error_is_would_block(int error)
{
	/*
	 * OS-facing UML helpers return host errno values.  Darwin's EAGAIN is
	 * 35 while Linux's is 11, so kernel code must not compare the result
	 * of os_read_file() with the guest's EAGAIN constant directly.
	 */
	return error == -EAGAIN || error == -EWOULDBLOCK;
}

/* Whether a socket's error means its peer has gone, in host errno values. */
int os_error_is_disconnect(int error)
{
	return error == -EPIPE || error == -ECONNRESET || error == -ENOTCONN;
}

int os_pread_file(int fd, void *buffer, int length,
		  unsigned long long offset)
{
	ssize_t result = pread(fd, buffer, (size_t)length, (off_t)offset);
	return result < 0 ? -errno : (int)result;
}

int os_write_file(int fd, const void *buffer, int length)
{
	ssize_t result = write(fd, buffer, (size_t)length);
	return result < 0 ? -errno : (int)result;
}

int os_pwrite_file(int fd, const void *buffer, int length,
		   unsigned long long offset)
{
	ssize_t result = pwrite(fd, buffer, (size_t)length, (off_t)offset);
	return result < 0 ? -errno : (int)result;
}

_Static_assert(sizeof(struct os_iovec) == sizeof(struct iovec) &&
	       offsetof(struct os_iovec, base) ==
		       offsetof(struct iovec, iov_base) &&
	       offsetof(struct os_iovec, length) ==
		       offsetof(struct iovec, iov_len),
	       "struct os_iovec is the host's struct iovec");

int os_preadv_file(int fd, const struct os_iovec *vector, int count,
		   unsigned long long offset)
{
	ssize_t result = preadv(fd, (const struct iovec *)vector, count,
				(off_t)offset);
	return result < 0 ? -errno : (int)result;
}

int os_pwritev_file(int fd, const struct os_iovec *vector, int count,
		    unsigned long long offset)
{
	ssize_t result = pwritev(fd, (const struct iovec *)vector, count,
				 (off_t)offset);
	return result < 0 ? -errno : (int)result;
}

/*
 * A read-only mapping of a file that no one touches, which tells whether the
 * host caches a range of it (os_file_range_resident()), or NULL.
 */
void *os_map_file_residency(int fd, unsigned long long size)
{
	void *map;

	if (size == 0 || size > SIZE_MAX)
		return NULL;
	map = mmap(NULL, (size_t)size, PROT_READ, MAP_SHARED, fd, 0);
	return map == MAP_FAILED ? NULL : map;
}

void os_unmap_file_residency(void *map, unsigned long long size)
{
	if (map != NULL)
		munmap(map, (size_t)size);
}

/*
 * Whether every host page of a file's range is in the host's cache, so that a
 * read of it copies and never waits for storage.  A range of more than 64
 * host pages, or one the host cannot say about, is not.
 */
int os_file_range_resident(const void *map, unsigned long long size,
			   unsigned long long offset, unsigned long length)
{
	unsigned long page = (unsigned long)getpagesize();
	unsigned long long first = offset & ~(unsigned long long)(page - 1);
	unsigned long long end = offset + length;
	char pages[64];
	size_t count;
	size_t index;

	if (map == NULL || length == 0 || end > size || end < offset)
		return 0;
	count = (size_t)((end - first + page - 1) / page);
	if (count > sizeof(pages))
		return 0;
	if (mincore((caddr_t)map + first, (size_t)(end - first), pages) != 0)
		return 0;
	for (index = 0; index < count; index++)
		if (!(pages[index] & MINCORE_INCORE))
			return 0;
	return 1;
}

int os_sync_file(int fd)
{
	return fsync(fd) < 0 ? -errno : 0;
}

int os_file_size(const char *path, unsigned long long *size)
{
	struct uml_stat status;
	int error = os_stat_file(path, &status);

	if (error < 0)
		return error;
	*size = status.ust_size;
	return 0;
}

int os_file_modtime(const char *path, long long *modtime)
{
	struct uml_stat status;
	int error = os_stat_file(path, &status);

	if (error < 0)
		return error;
	*modtime = status.ust_mtime;
	return 0;
}

int os_set_exec_close(int fd)
{
	return darwin_uml_fcntl(fd, F_SETFD, FD_CLOEXEC) < 0 ? -errno : 0;
}

int os_pipe(int *fds, int stream, int close_on_exec)
{
	int type = stream ? SOCK_STREAM : SOCK_DGRAM;

	if (socketpair(AF_UNIX, type, 0, fds) < 0)
		return -errno;
	if (close_on_exec &&
	    (os_set_exec_close(fds[0]) < 0 || os_set_exec_close(fds[1]) < 0)) {
		int error = -errno;
		close(fds[0]);
		close(fds[1]);
		return error;
	}
	return 0;
}

int os_set_fd_async(int fd)
{
	int flags = darwin_uml_fcntl(fd, F_GETFL, 0);

	if (flags < 0)
		return -errno;
	/* F_SETOWN/O_ASYNC is rejected by some terminal and pipe descriptors on
	 * macOS.  The Darwin IRQ backend's notification thread stands in for
	 * SIGIO instead; see darwin_irq_set_notification().
	 */
	if (darwin_uml_fcntl(fd, F_SETFL, flags | O_NONBLOCK) < 0)
		return -errno;
	return darwin_irq_set_notification(fd, 1);
}

/*
 * A suspend only stops a descriptor's notifications: the descriptor stays
 * nonblocking, as os_set_fd_async() left it.  Its readers drain it until it
 * would block, and some still read it while interrupts are suspended: a
 * vhost-user reply wait serves its backend's requests, and the irq_work that
 * delivers what a reply wait recorded drains the request socket again.  A
 * blocking descriptor would hold that CPU in the host's recvmsg() for as long
 * as the backend kept sending.
 */
int os_clear_fd_async(int fd)
{
	return darwin_irq_set_notification(fd, 0);
}

int os_set_fd_block(int fd, int blocking)
{
	int flags = darwin_uml_fcntl(fd, F_GETFL, 0);

	if (flags < 0)
		return -errno;
	if (blocking)
		flags &= ~O_NONBLOCK;
	else
		flags |= O_NONBLOCK;
	return darwin_uml_fcntl(fd, F_SETFL, flags) < 0 ? -errno : 0;
}

int os_accept_connection(int fd)
{
	int accepted = accept(fd, NULL, NULL);
	return accepted < 0 ? -errno : accepted;
}

int os_shutdown_socket(int fd, int read_side, int write_side)
{
	int direction;

	if (read_side && write_side)
		direction = SHUT_RDWR;
	else if (read_side)
		direction = SHUT_RD;
	else if (write_side)
		direction = SHUT_WR;
	else
		return -EINVAL;
	return shutdown(fd, direction) < 0 ? -errno : 0;
}

ssize_t os_rcv_fd_msg(int fd, int *fds, unsigned int count,
		      void *data, size_t data_length)
{
	union {
		char bytes[CMSG_SPACE(sizeof(int) * 2)];
		struct cmsghdr alignment;
	} control;
	struct iovec vector = { .iov_base = data, .iov_len = data_length };
	struct msghdr message = {
		.msg_iov = &vector,
		.msg_iovlen = 1,
		.msg_control = control.bytes,
		.msg_controllen = sizeof(control.bytes),
	};
	struct cmsghdr *header;
	ssize_t result;

	if (count > 2)
		return -EINVAL;
	result = recvmsg(fd, &message, 0);
	if (result < 0)
		return -errno;
	header = CMSG_FIRSTHDR(&message);
	if (header != NULL && header->cmsg_level == SOL_SOCKET &&
	    header->cmsg_type == SCM_RIGHTS)
		memcpy(fds, CMSG_DATA(header),
		       (size_t)(header->cmsg_len - CMSG_LEN(0)) <
				count * sizeof(*fds) ?
		       (size_t)(header->cmsg_len - CMSG_LEN(0)) :
				count * sizeof(*fds));
	return result;
}

int os_create_unix_socket(const char *path, int length, int close_on_exec)
{
	struct sockaddr_un address = { .sun_family = AF_UNIX };
	int fd = socket(AF_UNIX, SOCK_DGRAM, 0);

	(void)length;
	if (fd < 0)
		return -errno;
	if (strlcpy(address.sun_path, path, sizeof(address.sun_path)) >=
	    sizeof(address.sun_path)) {
		close(fd);
		return -ENAMETOOLONG;
	}
	if (close_on_exec && os_set_exec_close(fd) < 0) {
		close(fd);
		return -errno;
	}
	if (bind(fd, (struct sockaddr *)&address, sizeof(address)) < 0) {
		int error = -errno;
		close(fd);
		return error;
	}
	return fd;
}

void os_flush_stdout(void)
{
	fflush(stdout);
}

int os_lock_file(int fd, int exclusive)
{
	struct flock lock = {
		.l_type = exclusive ? F_WRLCK : F_RDLCK,
		.l_whence = SEEK_SET,
	};

	return darwin_uml_fcntl(fd, F_SETLK, (long)&lock) < 0 ? -errno : 0;
}

unsigned os_major(unsigned long long device)
{
	return major((dev_t)device);
}

unsigned os_minor(unsigned long long device)
{
	return minor((dev_t)device);
}

unsigned long long os_makedev(unsigned major_number, unsigned minor_number)
{
	return makedev(major_number, minor_number);
}

int os_falloc_punch(int fd, unsigned long long offset, int length)
{
#ifdef F_PUNCHHOLE
	struct fpunchhole punch = {
		.fp_offset = (off_t)offset,
		.fp_length = (off_t)length,
	};
	return darwin_uml_fcntl(fd, F_PUNCHHOLE, (long)&punch) < 0 ? -errno : 0;
#else
	(void)fd;
	(void)offset;
	(void)length;
	return -EOPNOTSUPP;
#endif
}

int os_falloc_zeroes(int fd, unsigned long long offset, int length)
{
	static const unsigned char zeroes[4096];
	int remaining = length;

	while (remaining > 0) {
		int chunk = remaining < (int)sizeof(zeroes) ?
			remaining : (int)sizeof(zeroes);
		int result = os_pwrite_file(fd, zeroes, chunk, offset);

		if (result < 0)
			return result;
		if (result == 0)
			return -EIO;
		remaining -= result;
		offset += result;
	}
	return 0;
}

int os_eventfd(unsigned int initial_value, int flags)
{
	(void)initial_value;
	(void)flags;
	return -EOPNOTSUPP;
}

int os_sendmsg_fds(int fd, const void *data, unsigned int length,
		   const int *fds, unsigned int count)
{
	char control[CMSG_SPACE(sizeof(int) * OS_SENDMSG_MAX_FDS)] = { };
	struct iovec vector = { .iov_base = (void *)data, .iov_len = length };
	struct msghdr message = {
		.msg_iov = &vector,
		.msg_iovlen = 1,
		.msg_control = control,
		.msg_controllen = CMSG_SPACE(sizeof(int) * count),
	};
	struct cmsghdr *header;
	ssize_t result;

	if (count > OS_SENDMSG_MAX_FDS)
		return -EINVAL;
	header = CMSG_FIRSTHDR(&message);
	header->cmsg_level = SOL_SOCKET;
	header->cmsg_type = SCM_RIGHTS;
	header->cmsg_len = CMSG_LEN(sizeof(int) * count);
	memcpy(CMSG_DATA(header), fds, sizeof(int) * count);
	result = sendmsg(fd, &message, 0);
	return result < 0 ? -errno : (int)result;
}

int os_poll(unsigned int count, const int *fds)
{
	struct pollfd pollfds[2] = { };
	unsigned int index;
	int result;

	if (count > 2)
		return -EINVAL;
	for (index = 0; index < count; index++) {
		pollfds[index].fd = fds[index];
		pollfds[index].events = POLLIN;
	}
	result = poll(pollfds, count, -1);
	if (result < 0)
		return -errno;
	for (index = 0; index < count; index++)
		if (pollfds[index].revents != 0)
			return (int)index;
	return -EIO;
}

void *os_mmap_rw_shared(int fd, size_t size)
{
	void *mapping = mmap(NULL, size, PROT_READ | PROT_WRITE,
			     MAP_SHARED, fd, 0);
	return mapping == MAP_FAILED ? NULL : mapping;
}

void *os_mremap_rw_shared(void *old_address, size_t old_size, size_t new_size)
{
	void *mapping = mmap(NULL, new_size, PROT_READ | PROT_WRITE,
			     MAP_PRIVATE | MAP_ANON, -1, 0);

	if (mapping == MAP_FAILED)
		return NULL;
	memcpy(mapping, old_address, old_size < new_size ? old_size : new_size);
	munmap(old_address, old_size);
	return mapping;
}
