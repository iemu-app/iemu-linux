// SPDX-License-Identifier: GPL-2.0

/*
 * The host's side of darwinfs's calls (struct os_darwinfs_call): a host
 * worker makes each through the bridge's host directories, so the vCPU of
 * the task that needs it runs other tasks meanwhile.
 */

#include <errno.h>
#include <os.h>
#include "bridge.h"

/*
 * Reads or writes the buffers of a vector one after another from the call's
 * position.  A read that comes back short has met the end of the file; a
 * write that comes back short is made again from where it stopped, which
 * gives the error that stopped it.
 */
static long transfer(struct os_darwinfs_call *call)
{
	const struct os_iovec *vector = call->buffer;
	unsigned long long offset = call->offset;
	unsigned long index;
	long total = 0;

	call->error = 0;
	for (index = 0; index < call->length; index++) {
		char *base = vector[index].base;
		unsigned long length = vector[index].length;

		while (length > 0) {
			long moved = call->op == OS_DARWINFS_READ ?
				darwin_uml_hfs_read(call->handle, base, length,
						    offset) :
				darwin_uml_hfs_write(call->handle, base, length,
						     offset);

			if (moved < 0) {
				call->error = moved;
				return total;
			}
			if (moved == 0) {
				if (call->op == OS_DARWINFS_WRITE)
					call->error = -EIO;
				return total;
			}
			total += moved;
			offset += moved;
			base += moved;
			length -= moved;
			if (call->op == OS_DARWINFS_READ && length > 0)
				return total;
		}
	}
	return total;
}

/* A file's attributes and, when it is there, an extended attribute of it. */
static long lookup(struct os_darwinfs_call *call)
{
	long result = darwin_uml_hfs_getattr(call->handle, call->path,
					     call->record);

	call->error = 0;
	if (result == 0 && call->buffer)
		call->error = darwin_uml_hfs_getxattr(call->handle, call->path,
						      call->other, call->buffer,
						      call->length);
	return result;
}

long os_darwinfs_call_run(struct os_host_call *host_call)
{
	struct os_darwinfs_call *call = (struct os_darwinfs_call *)host_call;

	switch (call->op) {
	case OS_DARWINFS_MOUNT:
		return darwin_uml_hfs_mount(call->path, &call->flags);
	case OS_DARWINFS_UNMOUNT:
		return darwin_uml_hfs_unmount(call->handle);
	case OS_DARWINFS_STATFS:
		return darwin_uml_hfs_statfs(call->handle, call->record);
	case OS_DARWINFS_GETATTR:
		return darwin_uml_hfs_getattr(call->handle, call->path,
					      call->record);
	case OS_DARWINFS_LOOKUP:
		return lookup(call);
	case OS_DARWINFS_CREATE:
		return darwin_uml_hfs_create(call->handle, call->path,
					     call->mode, call->uid, call->gid,
					     call->rdev, call->buffer,
					     call->length, call->record);
	case OS_DARWINFS_SETATTR:
		return darwin_uml_hfs_setattr(call->handle, call->path,
					      call->record);
	case OS_DARWINFS_UNLINK:
		return darwin_uml_hfs_unlink(call->handle, call->path,
					     call->flags != 0);
	case OS_DARWINFS_LINK:
		return darwin_uml_hfs_link(call->handle, call->path,
					   call->other);
	case OS_DARWINFS_RENAME:
		return darwin_uml_hfs_rename(call->handle, call->path,
					     call->other, call->flags);
	case OS_DARWINFS_OPEN:
		return darwin_uml_hfs_open(call->handle, call->path);
	case OS_DARWINFS_CLOSE:
		return darwin_uml_hfs_close(call->handle);
	case OS_DARWINFS_READ:
	case OS_DARWINFS_WRITE:
		return transfer(call);
	case OS_DARWINFS_TRUNCATE:
		return darwin_uml_hfs_truncate(call->handle, call->offset);
	case OS_DARWINFS_SYNC:
		return darwin_uml_hfs_sync(call->handle);
	case OS_DARWINFS_ALLOCATE:
		return darwin_uml_hfs_allocate(call->handle, call->flags,
					       call->offset, call->length);
	case OS_DARWINFS_OPENDIR:
		return darwin_uml_hfs_opendir(call->handle, call->path);
	case OS_DARWINFS_GETXATTR:
		return darwin_uml_hfs_getxattr(call->handle, call->path,
					       call->other, call->buffer,
					       call->length);
	case OS_DARWINFS_SETXATTR:
		return darwin_uml_hfs_setxattr(call->handle, call->path,
					       call->other, call->buffer,
					       call->length, call->flags);
	case OS_DARWINFS_LISTXATTR:
		return darwin_uml_hfs_listxattr(call->handle, call->path,
						call->buffer, call->length);
	case OS_DARWINFS_REMOVEXATTR:
		return darwin_uml_hfs_removexattr(call->handle, call->path,
						  call->other);
	case OS_DARWINFS_FGETATTR:
		return darwin_uml_hfs_fgetattr(call->handle, call->record);
	case OS_DARWINFS_LOAD:
		return darwin_uml_hfs_load(call->handle, call->length,
					   call->offset);
	case OS_DARWINFS_ADVISE:
		return darwin_uml_hfs_advise(call->handle, call->length,
					     call->offset);
	}
	return -EINVAL;
}

int os_darwinfs_map(int file, void *address, unsigned long length,
		    unsigned long long offset, int keep)
{
	return darwin_uml_hfs_map(file, address, length, offset,
				  keep ? DARWIN_UML_HFS_MAP_KEEP : 0);
}

int os_darwinfs_resident(int file, const void *address, unsigned long length,
			 unsigned long long offset)
{
	return darwin_uml_hfs_resident(file, address, length, offset);
}
