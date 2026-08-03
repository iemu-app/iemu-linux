// SPDX-License-Identifier: GPL-2.0

#include <fcntl.h>
#include <stdarg.h>
#include <stddef.h>
#include <string.h>
#include <unistd.h>
#include "bridge.h"

int vscnprintf(char *buffer, size_t size, const char *format, va_list args);

/* Darwin's secure string header defines function-call syntax for memcpy as
 * __builtin___memcpy_chk().  This file supplies that ELF compatibility symbol,
 * so retaining the macro would make its success path call itself.  The UML
 * user-object build already uses -fno-builtin; expose the real libc symbol for
 * the checked wrappers below while retaining their explicit bounds checks.
 */
#undef memcpy

static void *darwin_compat_copy(void *destination, const void *source,
				size_t length)
{
	return memcpy(destination, source, length);
}

int darwin_elf_open(const char *path, int flags, ...) __asm("_open");
int darwin_elf_close(int fd) __asm("_close");

int darwin_elf_open(const char *path, int flags, ...)
{
	int mode = 0;

	if (flags & O_CREAT) {
		va_list args;
		va_start(args, flags);
		mode = va_arg(args, int);
		va_end(args);
	}
	return darwin_uml_open(path, flags, mode);
}

int darwin_elf_close(int fd)
{
	return darwin_uml_close(fd);
}

int ioctl(int fd, unsigned long command, ...)
{
	va_list args;
	void *argument;

	va_start(args, command);
	argument = va_arg(args, void *);
	va_end(args);
	return darwin_uml_ioctl(fd, command, argument);
}

int printf(const char *format, ...)
{
	char buffer[1024];
	va_list args;
	int length;

	va_start(args, format);
	length = vscnprintf(buffer, sizeof(buffer), format, args);
	va_end(args);
	if (length > 0)
		(void)write(STDOUT_FILENO, buffer, (size_t)length);
	return length;
}

void exit(int status)
{
	darwin_uml_exit(status, __builtin_return_address(0));
}

void darwin_elf__exit(int status) __asm("_exit");

void darwin_elf__exit(int status)
{
	darwin_uml_exit(status, __builtin_return_address(0));
}

int __sprintf_chk(char *destination, int flag, size_t size,
		  const char *format, ...)
{
	va_list args;
	int length;

	(void)flag;
	va_start(args, format);
	length = vscnprintf(destination, size, format, args);
	va_end(args);
	return length;
}

void *__memcpy_chk(void *destination, const void *source,
		   size_t length, size_t destination_size)
{
	if (length > destination_size)
		darwin_uml_abort();
	return darwin_compat_copy(destination, source, length);
}

char *__strcpy_chk(char *destination, const char *source,
		   size_t destination_size)
{
	size_t length = strlen(source) + 1;

	if (length > destination_size)
		darwin_uml_abort();
	return darwin_compat_copy(destination, source, length);
}

char *__strcat_chk(char *destination, const char *source,
		   size_t destination_size)
{
	size_t used = strlen(destination);
	size_t length = strlen(source) + 1;

	if (used + length > destination_size)
		darwin_uml_abort();
	darwin_compat_copy(destination + used, source, length);
	return destination;
}
