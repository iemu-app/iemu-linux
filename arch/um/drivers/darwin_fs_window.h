/* SPDX-License-Identifier: GPL-2.0 */
#ifndef __UM_DARWIN_FS_WINDOW_H
#define __UM_DARWIN_FS_WINDOW_H

#include <linux/fs.h>
#include <linux/mm.h>
#include <linux/mutex.h>

struct darwinfs_window_map;

/* What an inode keeps of its file's place in the window. */
struct darwinfs_window_file {
	/* Serializes changes of the map, and those with a writer's open. */
	struct mutex lock;
	struct darwinfs_window_map __rcu *map;
	int handle;
};

/* The inode's; the file system embeds it. */
struct darwinfs_window_file *darwinfs_window_of(struct inode *inode);

static inline void darwinfs_window_init_file(struct darwinfs_window_file *file)
{
	mutex_init(&file->lock);
	RCU_INIT_POINTER(file->map, NULL);
	file->handle = -1;
}

/* Whether the file's pages are used in place from now on.  The share is the
 * guest's alone, and @handle stays open until the inode goes. */
bool darwinfs_window_start(struct inode *inode, int handle);

/* Before the file changes: nothing uses its pages in place afterwards.  A
 * writer's open calls it, after which no start succeeds until it is closed. */
void darwinfs_window_stop(struct inode *inode);

/* As the inode goes. */
void darwinfs_window_evict(struct inode *inode);

/* Whether the file is used in place now. */
static inline bool darwinfs_window_started(struct inode *inode)
{
	return rcu_access_pointer(darwinfs_window_of(inode)->map);
}

ssize_t darwinfs_window_read_iter(struct kiocb *iocb, struct iov_iter *to);

/* Has the host begin to read a part of a file that is used in place. */
void darwinfs_window_read_ahead(struct inode *inode, loff_t offset,
				loff_t length);

/* For a mapping that no write reaches the file through. */
extern const struct vm_operations_struct darwinfs_window_vm_ops;

#endif
