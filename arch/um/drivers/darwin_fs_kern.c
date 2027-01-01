// SPDX-License-Identifier: GPL-2.0
/*
 * darwinfs: a filesystem whose files are the files of a directory the Darwin
 * host shares, as WSL1 keeps a Linux file in a Windows one.
 *
 *	mount -t darwinfs TAG DIR [-o uid=,gid=,file_mode=,dir_mode=,
 *				       escape_names,coherent,actimeo=MS]
 *
 * The host keeps each file's guest type, mode, owner and device number, and
 * the guest's extended attributes (SELinux labels and POSIX ACLs among
 * them), in extended attributes of the host file, so the host's view stays a
 * tree of plain files and directories: a symbolic link is a file holding its
 * target and a device, FIFO or socket an empty file.  A host file without
 * guest metadata takes the mount's owner and modes.
 *
 * A file's inode flags and project ID, which vold's emulated storage sets, live
 * in a guest attribute the guest cannot name (DARWINFS_FILEATTR), and a file
 * created in a directory with FS_PROJINHERIT_FL takes the directory's project.
 *
 * Every operation names its file by its path beneath the share, as hostfs
 * does, and the host resolves it without following a host symbolic link.  A
 * file that was removed while it is open has no path: its data stays the host
 * handle's, and what the guest changes of its attributes the inode's alone.
 * Data goes through the page cache: write() writes through to the host before
 * it returns, and mapped pages are written back.  An inode keeps one host
 * handle from its first open until it is evicted, so it outlives renames and
 * an unlink.
 *
 * A host worker makes every host call (asm/host_call.h), so the vCPU of the
 * task that needs one runs other tasks meanwhile.  The task sleeps until its
 * call is done, holding the locks it held, except that a read into the page
 * cache and writeback end their folios from the call's completion.  Readahead
 * reads its folios in calls of up to DARWINFS_IO_FOLIOS buffers, and write()
 * gives the host the bytes it copied in calls as large.
 *
 * An inode's attributes are the host's as of the last time the guest asked,
 * with the guest's own changes since.  A change of the guest's makes the
 * host's times, size and blocks differ from the inode's, since the host keeps
 * its own clock and allocation, so the next getattr after it asks the host
 * again.  The guest asks nothing else of a share only it changes.
 *
 * A share the host's own applications also change is mounted coherent, with
 * NFS's close-to-open consistency.  Names and attributes are trusted for
 * actimeo milliseconds (1000; 0 trusts none), after which a lookup, getattr,
 * read, mmap, SEEK_END and readdir ask again; opening a file always asks, and
 * a name that now names another host file, or none, makes the VFS look it up
 * again (-EOPENSTALE).  A host file has changed when its identity, size,
 * modification or change time has: the guest's mapped writes are written
 * back first, the guest's pages past an end the host cut excepted, and then
 * the cached pages go, or stay marked stale while some cannot.  Closing a
 * file writes its mapped pages back.  The host also says which paths it
 * changed (darwin_uml_hfs_events), which expires them at once.  Locks are the
 * guest's own.
 */

#include <linux/dcache.h>
#include <linux/fadvise.h>
#include <linux/falloc.h>
#include <linux/fs.h>
#include <linux/fileattr.h>
#include <linux/fs_context.h>
#include <linux/fs_parser.h>
#include <linux/init.h>
#include <linux/interrupt.h>
#include <linux/kdev_t.h>
#include <linux/module.h>
#include <linux/mm.h>
#include <linux/namei.h>
#include <linux/pagemap.h>
#include <linux/posix_acl.h>
#include <linux/posix_acl_xattr.h>
#include <linux/security.h>
#include <linux/seq_file.h>
#include <linux/slab.h>
#include <linux/statfs.h>
#include <linux/uio.h>
#include <linux/workqueue.h>
#include <linux/writeback.h>
#include <linux/xattr.h>
#include <asm/host_call.h>
#include <darwin_files.h>
#include <irq_kern.h>
#include <os.h>
#include "darwin_fs_window.h"

#define DARWINFS_MAGIC 0x64617277 /* "darw" */
/* No handler serves system.darwinfs.*, and listxattr leaves it out. */
#define DARWINFS_HIDDEN_PREFIX "system.darwinfs."
#define DARWINFS_FILEATTR DARWINFS_HIDDEN_PREFIX "fileattr"
/* The inode flags darwinfs keeps; none of them changes what it does. */
#define DARWINFS_FLAGS (FS_PROJINHERIT_FL | FS_NODUMP_FL | FS_NOATIME_FL)
#define DARWINFS_NAME_MAX 255
/* The folios one host call reads or writes at most. */
#define DARWINFS_IO_FOLIOS 32
/* A lookup fetches a file's SELinux label as large as this with its
 * attributes. */
#define DARWINFS_LABEL_GUESS 256
/* How long a coherent mount trusts names and attributes by default, in ms. */
#define DARWINFS_ACTIMEO 1000
/* The bytes the host's events are moved in: one holds the longest path. */
#define DARWINFS_EVENT_BUFFER (2 * PAGE_SIZE)
/* A dentry's d_fsdata that no stamp (darwinfs_stamp()) equals. */
#define DARWINFS_EXPIRED ULONG_MAX

static_assert(sizeof(struct darwin_uml_hfs_attributes) == 96);
static_assert(sizeof(struct darwin_uml_hfs_change) == 48);
static_assert(sizeof(struct darwin_uml_hfs_volume) == 56);
static_assert(sizeof(struct darwin_uml_hfs_dirent) == 24);
static_assert(sizeof(struct darwin_uml_hfs_event) == 16);
static_assert(DARWINFS_EVENT_BUFFER >= DARWIN_UML_HFS_PATH_MAX +
	      sizeof(struct darwin_uml_hfs_event));
static_assert(BITS_PER_LONG == 64);

struct darwinfs_mount {
	int share;
	kuid_t uid;
	kgid_t gid;
	umode_t file_mode;
	umode_t dir_mode;
	/* Names that are not UTF-8, which APFS refuses, are kept under escaped
	 * host names (escape_names), for a share only the guest changes; a
	 * share the host's own applications also use shows the same names on
	 * both sides and refuses them. */
	bool escape_names;
	/* The host's own applications change the share too (coherent): names
	 * and attributes are trusted for actimeo jiffies, none when it is 0. */
	bool coherent;
	bool actimeo_set;
	unsigned int actimeo_ms;
	unsigned long actimeo;
	/* An event of the whole share bumps it, which expires every name and
	 * attribute the guest took before (darwinfs_stamp()). */
	atomic_t epoch;
	/* In darwinfs_coherent_mounts while the host's events reach sb. */
	struct list_head coherent_node;
	struct super_block *sb;
};

/* A host file's version, which its pages on a coherent mount belong to. */
struct darwinfs_version {
	s64 mtime_sec;
	s64 ctime_sec;
	u64 size;
	u32 mtime_nsec;
	u32 ctime_nsec;
};

struct darwinfs_write;

struct darwinfs_inode {
	struct inode vfs;
	/* Serializes opening the host handle. */
	struct mutex lock;
	int file;
	/* The host file's birth time, part of its identity; under i_lock, since
	 * a change of the guest's can move it (darwinfs_follow_btime()). */
	struct timespec64 btime;
	/* The guest's changes to the host's file under way; those begun, and
	 * as many as had begun when the host's attributes were last taken, at
	 * checked_at in the share's epoch (darwinfs_check_end()).  An event of
	 * the host's counts as a change that has ended.  changes, checked and
	 * epoch are under i_lock. */
	atomic_t changing;
	unsigned int changes;
	unsigned int checked;
	unsigned int epoch;
	unsigned long checked_at;
	/* On a coherent mount, the version of the host's file as last seen,
	 * and the one the cached pages hold; under i_lock. */
	struct darwinfs_version seen;
	struct darwinfs_version cached;
	/* A directory's: an event of the host's in it bumps it, which expires
	 * every name in it the guest holds (darwinfs_stamp()). */
	unsigned int names;
	/* The write() under way (darwinfs_write_iter()), under i_rwsem. */
	struct darwinfs_write *write;
	/* The host's pages of the file in use (darwin_fs_window.c). */
	struct darwinfs_window_file window;
	/* DARWINFS_FILEATTR once read, under i_lock. */
	bool fileattr_known;
	u32 fileattr_flags;
	u32 fileattr_project;
	/* The SELinux label the lookup that made the inode fetched, which
	 * the label's first read takes (darwinfs_take_label()): its bytes,
	 * or the error that read gave.  Under i_lock. */
	bool label_held;
	long label_length;
	char *label;
};

struct darwinfs_directory {
	int handle;
	bool read;
	/* When the host took the snapshot. */
	unsigned long taken_at;
};

/* A read or write of up to DARWINFS_IO_FOLIOS folios from `position`: the
 * buffers are the folios' bytes, one buffer for folios that follow one
 * another in the kernel's map. */
struct darwinfs_io {
	struct os_darwinfs_call call;
	struct inode *inode;
	loff_t position;
	size_t bytes;
	unsigned int count;
	unsigned int buffers;
	struct folio *folios[DARWINFS_IO_FOLIOS];
	struct os_iovec vector[DARWINFS_IO_FOLIOS];
};

/* The bytes one write() has copied into the page cache and not yet given the
 * host, each folio with a reference (darwinfs_write_iter()). */
struct darwinfs_write {
	struct darwinfs_io io;
	int handle;
	/* The host has the write's bytes before this position. */
	loff_t done;
	int error;
};

static struct kmem_cache *darwinfs_inode_cache;

static int darwinfs_test(struct inode *inode, void *data);

static const struct inode_operations darwinfs_file_iops;
static const struct inode_operations darwinfs_dir_iops;
static const struct inode_operations darwinfs_link_iops;
static const struct inode_operations darwinfs_special_iops;
static const struct file_operations darwinfs_file_fops;
static const struct file_operations darwinfs_dir_fops;
static const struct address_space_operations darwinfs_aops;

static struct darwinfs_inode *DARWINFS_I(struct inode *inode)
{
	return container_of(inode, struct darwinfs_inode, vfs);
}

static struct darwinfs_mount *DARWINFS_M(struct super_block *sb)
{
	return sb->s_fs_info;
}

struct darwinfs_window_file *darwinfs_window_of(struct inode *inode)
{
	return &DARWINFS_I(inode)->window;
}

/* Host calls.  The task sleeps while a host worker makes each. */

static long darwinfs_call(struct os_darwinfs_call *call)
{
	call->call.run = os_darwinfs_call_run;
	return um_host_call(&call->call);
}

static int host_mount(const char *tag, u32 *flags)
{
	struct os_darwinfs_call call = {
		.op = OS_DARWINFS_MOUNT, .path = tag, .flags = *flags,
	};
	int share = darwinfs_call(&call);

	*flags = call.flags;
	return share;
}

static int host_unmount(int share)
{
	struct os_darwinfs_call call = {
		.op = OS_DARWINFS_UNMOUNT, .handle = share,
	};

	return darwinfs_call(&call);
}

static int host_statfs(int share, struct darwin_uml_hfs_volume *volume)
{
	struct os_darwinfs_call call = {
		.op = OS_DARWINFS_STATFS, .handle = share, .record = volume,
	};

	return darwinfs_call(&call);
}

static int host_getattr(int share, const char *path,
			struct darwin_uml_hfs_attributes *a)
{
	struct os_darwinfs_call call = {
		.op = OS_DARWINFS_GETATTR, .handle = share, .path = path,
		.record = a,
	};

	return darwinfs_call(&call);
}

/* The attributes of a file and, into `label`, its SELinux label; the label's
 * length or error comes back in `label_length`. */
static int host_lookup(int share, const char *path,
		       struct darwin_uml_hfs_attributes *a, char *label,
		       long *label_length)
{
	struct os_darwinfs_call call = {
		.op = OS_DARWINFS_LOOKUP, .handle = share, .path = path,
		.other = XATTR_NAME_SELINUX, .buffer = label,
		.length = label ? DARWINFS_LABEL_GUESS : 0, .record = a,
	};
	int error = darwinfs_call(&call);

	*label_length = call.error;
	return error;
}

static int host_create(int share, const char *path, u32 mode, u32 uid,
		       u32 gid, u32 rdev, const char *target,
		       struct darwin_uml_hfs_attributes *a)
{
	struct os_darwinfs_call call = {
		.op = OS_DARWINFS_CREATE, .handle = share, .path = path,
		.mode = mode, .uid = uid, .gid = gid, .rdev = rdev,
		.buffer = (void *)target, .length = target ? strlen(target) : 0,
		.record = a,
	};

	return darwinfs_call(&call);
}

static int host_setattr(int share, const char *path,
			const struct darwin_uml_hfs_change *change)
{
	struct os_darwinfs_call call = {
		.op = OS_DARWINFS_SETATTR, .handle = share, .path = path,
		.record = (void *)change,
	};

	return darwinfs_call(&call);
}

static int host_unlink(int share, const char *path, bool directory)
{
	struct os_darwinfs_call call = {
		.op = OS_DARWINFS_UNLINK, .handle = share, .path = path,
		.flags = directory,
	};

	return darwinfs_call(&call);
}

static int host_link(int share, const char *existing, const char *path)
{
	struct os_darwinfs_call call = {
		.op = OS_DARWINFS_LINK, .handle = share, .path = existing,
		.other = path,
	};

	return darwinfs_call(&call);
}

static int host_rename(int share, const char *from, const char *to,
		       unsigned int flags)
{
	struct os_darwinfs_call call = {
		.op = OS_DARWINFS_RENAME, .handle = share, .path = from,
		.other = to, .flags = flags,
	};

	return darwinfs_call(&call);
}

static int host_open(int share, const char *path)
{
	struct os_darwinfs_call call = {
		.op = OS_DARWINFS_OPEN, .handle = share, .path = path,
	};

	return darwinfs_call(&call);
}

static void host_close_done(struct os_host_call *call)
{
	kfree(container_of(call, struct os_darwinfs_call, call));
}

/* Closes a host file without waiting for the host. */
static void host_close(int file)
{
	struct os_darwinfs_call *call;

	call = kmalloc(sizeof(*call), GFP_NOFS | __GFP_NOWARN);
	if (!call) {
		struct os_darwinfs_call now = {
			.op = OS_DARWINFS_CLOSE, .handle = file,
		};

		darwinfs_call(&now);
		return;
	}
	*call = (struct os_darwinfs_call){
		.call = { .run = os_darwinfs_call_run,
			  .done = host_close_done },
		.op = OS_DARWINFS_CLOSE, .handle = file,
	};
	um_host_call_submit(&call->call);
}

static int host_truncate(int file, u64 size)
{
	struct os_darwinfs_call call = {
		.op = OS_DARWINFS_TRUNCATE, .handle = file, .offset = size,
	};

	return darwinfs_call(&call);
}

static int host_sync(int file)
{
	struct os_darwinfs_call call = {
		.op = OS_DARWINFS_SYNC, .handle = file,
	};

	return darwinfs_call(&call);
}

static int host_allocate(int file, unsigned int mode, u64 offset, u64 length)
{
	struct os_darwinfs_call call = {
		.op = OS_DARWINFS_ALLOCATE, .handle = file, .flags = mode,
		.offset = offset, .length = length,
	};

	return darwinfs_call(&call);
}

static int host_fgetattr(int file, struct darwin_uml_hfs_attributes *a)
{
	struct os_darwinfs_call call = {
		.op = OS_DARWINFS_FGETATTR, .handle = file, .record = a,
	};

	return darwinfs_call(&call);
}

/* Reads or writes `count` bytes at `buffer` and returns the bytes moved and,
 * in `error`, what stopped them short (0 at the end of the file). */
static long host_transfer(enum os_darwinfs_op op, int file, void *buffer,
			  size_t count, loff_t position, long *error)
{
	struct os_iovec vector = { .base = buffer, .length = count };
	struct os_darwinfs_call call = {
		.op = op, .handle = file, .buffer = &vector, .length = 1,
		.offset = position,
	};
	long moved = darwinfs_call(&call);

	*error = call.error;
	if (moved < 0) {
		*error = moved;
		moved = 0;
	}
	return moved;
}

static int host_opendir(int share, const char *path)
{
	struct os_darwinfs_call call = {
		.op = OS_DARWINFS_OPENDIR, .handle = share, .path = path,
	};

	return darwinfs_call(&call);
}

static long host_getxattr(int share, const char *path, const char *name,
			  void *value, size_t size)
{
	struct os_darwinfs_call call = {
		.op = OS_DARWINFS_GETXATTR, .handle = share, .path = path,
		.other = name, .buffer = value, .length = size,
	};

	return darwinfs_call(&call);
}

static int host_setxattr(int share, const char *path, const char *name,
			 const void *value, size_t size, unsigned int flags)
{
	struct os_darwinfs_call call = {
		.op = OS_DARWINFS_SETXATTR, .handle = share, .path = path,
		.other = name, .buffer = (void *)value, .length = size,
		.flags = flags,
	};

	return darwinfs_call(&call);
}

static long host_listxattr(int share, const char *path, char *list,
			   size_t size)
{
	struct os_darwinfs_call call = {
		.op = OS_DARWINFS_LISTXATTR, .handle = share, .path = path,
		.buffer = list, .length = size,
	};

	return darwinfs_call(&call);
}

static int host_removexattr(int share, const char *path, const char *name)
{
	struct os_darwinfs_call call = {
		.op = OS_DARWINFS_REMOVEXATTR, .handle = share, .path = path,
		.other = name,
	};

	return darwinfs_call(&call);
}

/* The dentry's path beneath the share in a __getname() buffer, without the
 * leading '/': the empty string for the root. */
static char *darwinfs_name(struct dentry *dentry, char **buffer)
{
	char *path;

	*buffer = __getname();
	if (!*buffer)
		return ERR_PTR(-ENOMEM);
	path = dentry_path_raw(dentry, *buffer, PATH_MAX);
	if (IS_ERR(path)) {
		__putname(*buffer);
		*buffer = NULL;
		return path;
	}
	return path + 1;
}

static void darwinfs_put_path(char *buffer)
{
	if (buffer)
		__putname(buffer);
}

/*
 * The path of the file `dentry` names.  A file that is open outlives its name:
 * once it is removed, or a rename puts another in its place, the dentry's path
 * names no file, or that other one.  The path is then another link's that the
 * guest holds, or the dentry's own where the host says it is still the file's,
 * since the VFS also drops a name that could not be checked; without either
 * the file has no path to use, which is -ENOENT.
 */
static char *darwinfs_path(struct dentry *dentry, char **buffer)
{
	struct inode *inode = d_inode(dentry);
	struct darwin_uml_hfs_attributes a;
	struct dentry *alias = NULL;
	char *path;

	if (!inode || !d_unlinked(dentry))
		return darwinfs_name(dentry, buffer);
	*buffer = NULL;
	if (!inode->i_nlink)
		return ERR_PTR(-ENOENT);
	/* A directory has one dentry, which d_find_alias() finds unhashed. */
	if (!S_ISDIR(inode->i_mode))
		alias = d_find_alias(inode);
	if (alias) {
		path = darwinfs_name(alias, buffer);
		dput(alias);
		return path;
	}
	path = darwinfs_name(dentry, buffer);
	if (IS_ERR(path))
		return path;
	if (host_getattr(DARWINFS_M(dentry->d_sb)->share, path, &a) ||
	    !darwinfs_test(inode, &a)) {
		darwinfs_put_path(*buffer);
		*buffer = NULL;
		return ERR_PTR(-ENOENT);
	}
	return path;
}

/* Attributes */

/*
 * The guest begins to change the host's file of `inode`, its data, its
 * metadata or, for a directory, its names.  Until the change ends no
 * attributes the host reports replace the inode's, and after it the host's
 * times, size and blocks may differ from what the inode holds, so the next
 * getattr asks the host again.
 */
static void darwinfs_change_begin(struct inode *inode)
{
	struct darwinfs_inode *info = DARWINFS_I(inode);

	spin_lock(&inode->i_lock);
	atomic_inc(&info->changing);
	info->changes++;
	spin_unlock(&inode->i_lock);
}

/* The change has ended, and the inode holds what it made of it. */
static void darwinfs_change_end(struct inode *inode)
{
	spin_lock(&inode->i_lock);
	atomic_dec(&DARWINFS_I(inode)->changing);
	spin_unlock(&inode->i_lock);
}

/* The same from a completion interrupt, for writeback, which leaves the inode
 * as it was and cannot take i_lock there. */
static void darwinfs_change_ended(struct inode *inode)
{
	smp_mb__before_atomic();
	atomic_dec(&DARWINFS_I(inode)->changing);
}

/* The host changed the file, or for a directory its names: what the guest
 * holds of them is asked for again, and attributes the host reported before
 * this are not taken. */
static void darwinfs_host_changed(struct inode *inode, bool names)
{
	struct darwinfs_inode *info = DARWINFS_I(inode);

	spin_lock(&inode->i_lock);
	info->changes++;
	if (names)
		info->names++;
	spin_unlock(&inode->i_lock);
}

/* What darwinfs_check_end() needs to know that the host's attributes are not
 * older than a change of the guest's or an event of the host's. */
struct darwinfs_check {
	unsigned int changes;
	unsigned int epoch;
	bool quiet;
};

static void darwinfs_check_begin(struct inode *inode,
				 struct darwinfs_check *check)
{
	struct darwinfs_inode *info = DARWINFS_I(inode);

	check->epoch = atomic_read(&DARWINFS_M(inode->i_sb)->epoch);
	spin_lock(&inode->i_lock);
	check->changes = info->changes;
	check->quiet = !atomic_read(&info->changing);
	spin_unlock(&inode->i_lock);
}

/* Whether the attributes need asking for again before they are reported: a
 * change of the guest's or an event of the host's has ended since they were
 * taken, or, on a coherent mount, they are older than actimeo.  While a
 * change is under way the inode's own attributes are the answer. */
static bool darwinfs_attributes_stale(struct inode *inode)
{
	struct darwinfs_inode *info = DARWINFS_I(inode);
	struct darwinfs_mount *m = DARWINFS_M(inode->i_sb);

	if (atomic_read(&info->changing))
		return false;
	if (READ_ONCE(info->changes) != READ_ONCE(info->checked))
		return true;
	if (!m->coherent)
		return false;
	if (READ_ONCE(info->epoch) != (unsigned int)atomic_read(&m->epoch))
		return true;
	return !m->actimeo ||
	       !time_before(jiffies, READ_ONCE(info->checked_at) + m->actimeo);
}

/* What a name in `dir` is checked against, besides its age: the share's
 * epoch and the directory's names (struct darwinfs_inode). */
static unsigned long darwinfs_stamp(struct inode *dir)
{
	unsigned int epoch = atomic_read(&DARWINFS_M(dir->i_sb)->epoch);

	return (unsigned long)(epoch & INT_MAX) << 32 |
	       READ_ONCE(DARWINFS_I(dir)->names);
}

/* The name was checked with the host at `stamp`, now. */
static void darwinfs_name_checked(struct dentry *dentry, unsigned long stamp)
{
	WRITE_ONCE(dentry->d_time, jiffies);
	WRITE_ONCE(dentry->d_fsdata, (void *)stamp);
}

/* The name is asked about again before it is used. */
static void darwinfs_expire(struct dentry *dentry)
{
	WRITE_ONCE(dentry->d_fsdata, (void *)DARWINFS_EXPIRED);
}

static void darwinfs_version_of(struct darwinfs_version *version,
				const struct darwin_uml_hfs_attributes *a)
{
	version->mtime_sec = a->mtime_sec;
	version->mtime_nsec = a->mtime_nsec;
	version->ctime_sec = a->ctime_sec;
	version->ctime_nsec = a->ctime_nsec;
	version->size = a->size;
}

static bool darwinfs_version_same(const struct darwinfs_version *a,
				  const struct darwinfs_version *b)
{
	return a->mtime_sec == b->mtime_sec && a->mtime_nsec == b->mtime_nsec &&
	       a->ctime_sec == b->ctime_sec && a->ctime_nsec == b->ctime_nsec &&
	       a->size == b->size;
}

static void darwinfs_update(struct inode *inode,
			    const struct darwin_uml_hfs_attributes *a)
{
	struct darwinfs_mount *m = DARWINFS_M(inode->i_sb);
	umode_t mode = a->mode;

	if (a->flags & DARWIN_UML_HFS_GUEST_METADATA) {
		i_uid_write(inode, a->uid);
		i_gid_write(inode, a->gid);
	} else {
		mode = S_ISDIR(mode) ? S_IFDIR | m->dir_mode :
				       S_IFREG | m->file_mode;
		inode->i_uid = m->uid;
		inode->i_gid = m->gid;
	}
	inode->i_mode = (inode->i_mode & S_IFMT) | (mode & ~S_IFMT);
	set_nlink(inode, a->nlink);
	inode_set_atime(inode, a->atime_sec, a->atime_nsec);
	inode_set_mtime(inode, a->mtime_sec, a->mtime_nsec);
	inode_set_ctime(inode, a->ctime_sec, a->ctime_nsec);
	if (!S_ISREG(inode->i_mode) || !mapping_tagged(inode->i_mapping,
						       PAGECACHE_TAG_DIRTY))
		i_size_write(inode, a->size);
	inode->i_blocks = a->blocks;
	darwinfs_version_of(&DARWINFS_I(inode)->seen, a);
}

static umode_t darwinfs_file_type(const struct darwin_uml_hfs_attributes *a)
{
	if (a->flags & DARWIN_UML_HFS_GUEST_METADATA)
		return a->mode & S_IFMT;
	return S_ISDIR(a->mode) ? S_IFDIR : S_IFREG;
}

static struct timespec64 darwinfs_btime(struct inode *inode)
{
	struct timespec64 btime;

	spin_lock(&inode->i_lock);
	btime = DARWINFS_I(inode)->btime;
	spin_unlock(&inode->i_lock);
	return btime;
}

static int darwinfs_test(struct inode *inode, void *data)
{
	const struct darwin_uml_hfs_attributes *a = data;
	struct timespec64 btime = darwinfs_btime(inode);

	return inode->i_ino == a->inode &&
	       (inode->i_mode & S_IFMT) == darwinfs_file_type(a) &&
	       btime.tv_sec == a->btime_sec && btime.tv_nsec == a->btime_nsec;
}

static int darwinfs_set(struct inode *inode, void *data)
{
	const struct darwin_uml_hfs_attributes *a = data;
	umode_t type = darwinfs_file_type(a);

	inode->i_ino = a->inode;
	inode->i_mode = type;
	DARWINFS_I(inode)->btime.tv_sec = a->btime_sec;
	DARWINFS_I(inode)->btime.tv_nsec = a->btime_nsec;
	darwinfs_version_of(&DARWINFS_I(inode)->cached, a);
	switch (type) {
	case S_IFDIR:
		inode->i_op = &darwinfs_dir_iops;
		inode->i_fop = &darwinfs_dir_fops;
		break;
	case S_IFLNK:
		inode->i_op = &darwinfs_link_iops;
		inode_nohighmem(inode);
		inode->i_mapping->a_ops = &darwinfs_aops;
		break;
	case S_IFREG:
		inode->i_op = &darwinfs_file_iops;
		inode->i_fop = &darwinfs_file_fops;
		inode->i_mapping->a_ops = &darwinfs_aops;
		break;
	default:
		inode->i_op = &darwinfs_special_iops;
		init_special_inode(inode, type, new_decode_dev(a->rdev));
		break;
	}
	return 0;
}

/* The inode of the host file `a` describes.  A new inode takes the
 * attributes, and the label in *label (or the error that fetching it gave)
 * when there is one; one the guest already has keeps its own, which getattr
 * checks when they are stale. */
static struct inode *darwinfs_iget(struct super_block *sb,
				   struct darwin_uml_hfs_attributes *a,
				   char **label, long label_length)
{
	struct inode *inode;

	inode = iget5_locked(sb, a->inode, darwinfs_test, darwinfs_set, a);
	if (!inode)
		return ERR_PTR(-ENOMEM);
	if (inode->i_state & I_NEW) {
		struct darwinfs_inode *info = DARWINFS_I(inode);

		darwinfs_update(inode, a);
		info->checked_at = jiffies;
		info->epoch = atomic_read(&DARWINFS_M(sb)->epoch);
		if (label && *label &&
		    (label_length >= 0 || label_length == -ENODATA)) {
			info->label = *label;
			info->label_length = label_length;
			info->label_held = true;
			*label = NULL;
		}
		unlock_new_inode(inode);
	}
	return inode;
}

/* A read of the SELinux label the lookup fetched: true, with the read's
 * result in *result, while the inode holds it.  A read that returns the
 * label, or the error fetching it gave, takes it. */
static bool darwinfs_take_label(struct inode *inode, void *value, size_t size,
				long *result)
{
	struct darwinfs_inode *info = DARWINFS_I(inode);
	char *taken = NULL;
	bool held;

	spin_lock(&inode->i_lock);
	held = info->label_held;
	if (held) {
		long length = info->label_length;

		if (length >= 0 && size == 0) {
			*result = length;
		} else if (length >= 0 && size < (size_t)length) {
			*result = -ERANGE;
		} else {
			*result = length;
			if (length > 0)
				memcpy(value, info->label, length);
			taken = info->label;
			info->label = NULL;
			info->label_held = false;
		}
	}
	spin_unlock(&inode->i_lock);
	kfree(taken);
	return held;
}

/* A change of the inode's extended attributes drops a held label. */
static void darwinfs_drop_label(struct inode *inode)
{
	struct darwinfs_inode *info = DARWINFS_I(inode);
	char *dropped;

	spin_lock(&inode->i_lock);
	dropped = info->label;
	info->label = NULL;
	info->label_held = false;
	spin_unlock(&inode->i_lock);
	kfree(dropped);
}

/* Takes the attributes `a` the host reported for the inode's file since
 * `check` began, unless a change of the guest's or an event of the host's
 * began meanwhile, or a change was under way then: the host's may be older
 * than that change, and the inode holds its result. */
static void darwinfs_check_end(struct inode *inode,
			       const struct darwinfs_check *check,
			       const struct darwin_uml_hfs_attributes *a)
{
	struct darwinfs_inode *info = DARWINFS_I(inode);

	spin_lock(&inode->i_lock);
	if (check->quiet && !atomic_read(&info->changing) &&
	    info->changes == check->changes) {
		darwinfs_update(inode, a);
		info->checked = check->changes;
		info->checked_at = jiffies;
		info->epoch = check->epoch;
	}
	spin_unlock(&inode->i_lock);
}

/*
 * The inode's host handle, opened through `dentry` (or an alias) once.  On a
 * coherent mount the file the handle opened must be the inode's, which the
 * host may have replaced since the name was looked up: -ESTALE otherwise,
 * and its attributes are taken.
 */
static int darwinfs_handle(struct inode *inode, struct dentry *dentry)
{
	struct darwinfs_inode *info = DARWINFS_I(inode);
	struct darwinfs_mount *m = DARWINFS_M(inode->i_sb);
	struct darwin_uml_hfs_attributes a;
	struct darwinfs_check check;
	struct dentry *alias = NULL;
	char *buffer;
	char *path;
	int file;
	int error;

	file = READ_ONCE(info->file);
	if (file >= 0)
		return file;
	mutex_lock(&info->lock);
	file = info->file;
	if (file >= 0)
		goto out;
	if (!dentry) {
		alias = d_find_alias(inode);
		if (!alias) {
			file = -ESTALE;
			goto out;
		}
		dentry = alias;
	}
	path = darwinfs_path(dentry, &buffer);
	if (IS_ERR(path)) {
		file = PTR_ERR(path);
		goto out;
	}
	darwinfs_check_begin(inode, &check);
	file = host_open(m->share, path);
	darwinfs_put_path(buffer);
	if (file >= 0 && m->coherent) {
		error = host_fgetattr(file, &a);
		if (error || !darwinfs_test(inode, &a)) {
			host_close(file);
			file = error ? error : -ESTALE;
			goto out;
		}
		darwinfs_check_end(inode, &check, &a);
	}
	if (file >= 0)
		WRITE_ONCE(info->file, file);
out:
	mutex_unlock(&info->lock);
	dput(alias);
	return file;
}

/* Asks the host for the attributes of the file `dentry` names: 1 when it is
 * the inode's file, whose attributes the inode takes, 0 when it is another
 * one, or the error. */
static int darwinfs_refresh(struct dentry *dentry)
{
	struct darwin_uml_hfs_attributes a;
	struct inode *inode = d_inode(dentry);
	struct darwinfs_check check;
	char *buffer;
	char *path;
	int error;

	path = darwinfs_path(dentry, &buffer);
	if (IS_ERR(path))
		return PTR_ERR(path);
	darwinfs_check_begin(inode, &check);
	error = host_getattr(DARWINFS_M(inode->i_sb)->share, path, &a);
	darwinfs_put_path(buffer);
	if (error)
		return error;
	if (!darwinfs_test(inode, &a))
		return 0;
	darwinfs_check_end(inode, &check, &a);
	return 1;
}

/* The same through the inode's host handle, which keeps to its file whatever
 * the host does to its name. */
static int darwinfs_refresh_file(struct inode *inode, int handle)
{
	struct darwin_uml_hfs_attributes a;
	struct darwinfs_check check;
	int error;

	darwinfs_check_begin(inode, &check);
	error = host_fgetattr(handle, &a);
	if (error)
		return error;
	if (darwinfs_test(inode, &a))
		darwinfs_check_end(inode, &check, &a);
	return 0;
}

/* Whether the cached pages hold the host's file as last seen. */
static bool darwinfs_data_current(struct inode *inode)
{
	struct darwinfs_inode *info = DARWINFS_I(inode);
	bool same;

	spin_lock(&inode->i_lock);
	same = darwinfs_version_same(&info->seen, &info->cached);
	spin_unlock(&inode->i_lock);
	return same;
}

/*
 * On a coherent mount, brings the cached pages to the host's file as last
 * seen, in NFS's order: the guest's mapped writes reach the host first, and
 * then the version after them is the one the pages hold, after the pages of
 * the older one have gone.  A host that cut the file cuts the cache first,
 * as a truncation does, so that no write of the guest's extends it again.  A
 * page that cannot go, mapped and written again meanwhile, leaves the pages
 * stale, and the next access tries again.
 */
static void darwinfs_sync_data(struct inode *inode)
{
	struct darwinfs_inode *info = DARWINFS_I(inode);
	struct address_space *mapping = inode->i_mapping;
	struct darwinfs_version seen;
	int tries;

	if (!S_ISREG(inode->i_mode) || darwinfs_data_current(inode))
		return;
	filemap_invalidate_lock(mapping);
	for (tries = 0; tries < 2; tries++) {
		bool same;
		int handle;

		spin_lock(&inode->i_lock);
		seen = info->seen;
		same = darwinfs_version_same(&seen, &info->cached);
		spin_unlock(&inode->i_lock);
		if (same)
			break;
		if (mapping_tagged(mapping, PAGECACHE_TAG_DIRTY)) {
			if ((loff_t)seen.size < i_size_read(inode)) {
				i_size_write(inode, seen.size);
				truncate_pagecache(inode, seen.size);
			}
			filemap_write_and_wait(mapping);
			handle = READ_ONCE(info->file);
			if (handle >= 0)
				darwinfs_refresh_file(inode, handle);
			continue;
		}
		if (invalidate_inode_pages2(mapping))
			break;
		spin_lock(&inode->i_lock);
		info->cached = seen;
		spin_unlock(&inode->i_lock);
		break;
	}
	filemap_invalidate_unlock(mapping);
}

/* On a coherent mount, an open file's attributes older than actimeo are
 * asked for again through its handle, and its pages brought to them.  With
 * `nowait` nothing waits: -EAGAIN when that would be needed. */
static int darwinfs_revalidate_file(struct file *file, bool nowait)
{
	struct inode *inode = file_inode(file);
	int handle;

	if (!DARWINFS_M(inode->i_sb)->coherent)
		return 0;
	handle = READ_ONCE(DARWINFS_I(inode)->file);
	if (nowait && ((handle >= 0 && darwinfs_attributes_stale(inode)) ||
		       !darwinfs_data_current(inode)))
		return -EAGAIN;
	if (handle >= 0 && darwinfs_attributes_stale(inode))
		darwinfs_refresh_file(inode, handle);
	darwinfs_sync_data(inode);
	return 0;
}

/* Data */

static struct darwinfs_io *darwinfs_io_alloc(struct inode *inode,
					     loff_t position, gfp_t gfp)
{
	struct darwinfs_io *io = kmalloc(sizeof(*io), gfp);

	if (io) {
		io->inode = inode;
		io->position = position;
		io->bytes = 0;
		io->count = 0;
		io->buffers = 0;
	}
	return io;
}

/* Adds `length` bytes of `folio` from `offset` to the end of the transfer. */
static void darwinfs_io_add(struct darwinfs_io *io, struct folio *folio,
			    size_t offset, size_t length)
{
	char *base = (char *)folio_address(folio) + offset;
	struct os_iovec *last = io->buffers ? &io->vector[io->buffers - 1] :
					      NULL;

	if (last && (char *)last->base + last->length == base) {
		last->length += length;
	} else {
		io->vector[io->buffers].base = base;
		io->vector[io->buffers].length = length;
		io->buffers++;
	}
	io->folios[io->count++] = folio;
	io->bytes += length;
}

/* Ends the reads of `count` folios, of which the host filled `read` bytes
 * before it stopped: at the end of the file, whose folios read as zeros past
 * it, or at `error`, which fails the folios it left short. */
static void darwinfs_end_reads(struct folio **folios, unsigned int count,
			       long read, long error)
{
	unsigned int index;
	size_t at = 0;

	if (read < 0) {
		error = read;
		read = 0;
	}
	for (index = 0; index < count; index++) {
		struct folio *folio = folios[index];
		size_t size = folio_size(folio);
		bool uptodate = true;

		if ((size_t)read < at + size) {
			if (error)
				uptodate = false;
			else
				folio_zero_segment(folio, (size_t)read > at ?
						   read - at : 0, size);
		}
		folio_end_read(folio, uptodate);
		at += size;
	}
}

static void darwinfs_read_done(struct os_host_call *call)
{
	struct darwinfs_io *io = container_of(call, struct darwinfs_io,
					      call.call);

	darwinfs_end_reads(io->folios, io->count, call->result,
			   io->call.error);
	kfree(io);
}

static void darwinfs_read_submit(struct darwinfs_io *io, int handle)
{
	io->call = (struct os_darwinfs_call){
		.call = { .run = os_darwinfs_call_run,
			  .done = darwinfs_read_done },
		.op = OS_DARWINFS_READ, .handle = handle, .buffer = io->vector,
		.length = io->buffers, .offset = io->position,
	};
	um_host_call_submit(&io->call.call);
}

static int darwinfs_read_folio(struct file *file, struct folio *folio)
{
	struct inode *inode = folio->mapping->host;
	struct darwinfs_io *io;
	long error;
	long read;
	int handle;

	handle = darwinfs_handle(inode, file ? file->f_path.dentry : NULL);
	if (handle < 0) {
		folio_end_read(folio, false);
		return handle;
	}
	io = darwinfs_io_alloc(inode, folio_pos(folio),
			       GFP_NOFS | __GFP_NOWARN);
	if (io) {
		darwinfs_io_add(io, folio, 0, folio_size(folio));
		darwinfs_read_submit(io, handle);
		return 0;
	}
	read = host_transfer(OS_DARWINFS_READ, handle, folio_address(folio),
			     folio_size(folio), folio_pos(folio), &error);
	darwinfs_end_reads(&folio, 1, read, error);
	return (size_t)read < folio_size(folio) ? error : 0;
}

/* Reads the folios in calls of up to DARWINFS_IO_FOLIOS, which end them as
 * they complete.  Folios left for want of memory are read when needed. */
static void darwinfs_readahead(struct readahead_control *ractl)
{
	struct inode *inode = ractl->mapping->host;
	struct folio *folio;
	int handle;

	handle = darwinfs_handle(inode, ractl->file ?
				 ractl->file->f_path.dentry : NULL);
	if (handle < 0)
		return;
	while (readahead_count(ractl)) {
		struct darwinfs_io *io = darwinfs_io_alloc(inode,
			readahead_pos(ractl),
			GFP_NOFS | __GFP_NORETRY | __GFP_NOWARN);

		if (!io)
			return;
		while (io->count < DARWINFS_IO_FOLIOS &&
		       (folio = readahead_folio(ractl)))
			darwinfs_io_add(io, folio, 0, folio_size(folio));
		if (!io->count) {
			kfree(io);
			return;
		}
		darwinfs_read_submit(io, handle);
	}
}

static void darwinfs_write_done(struct os_host_call *call)
{
	struct darwinfs_io *io = container_of(call, struct darwinfs_io,
					      call.call);
	struct inode *inode = io->inode;
	long written = call->result;
	long error = io->call.error;
	unsigned int index;

	if (written < 0) {
		error = written;
		written = 0;
	}
	if (!error && (size_t)written < io->bytes)
		error = -EIO;
	if (error)
		mapping_set_error(inode->i_mapping, error);
	/* The inode lives while its folios are under writeback. */
	darwinfs_change_ended(inode);
	for (index = 0; index < io->count; index++)
		folio_end_writeback(io->folios[index]);
	kfree(io);
}

static void darwinfs_write_submit(struct darwinfs_io *io, int handle)
{
	darwinfs_change_begin(io->inode);
	io->call = (struct os_darwinfs_call){
		.call = { .run = os_darwinfs_call_run,
			  .done = darwinfs_write_done },
		.op = OS_DARWINFS_WRITE, .handle = handle, .buffer = io->vector,
		.length = io->buffers, .offset = io->position,
	};
	um_host_call_submit(&io->call.call);
}

/* Writes a folio while it is locked, when there is no memory for more. */
static int darwinfs_write_folio_now(struct inode *inode, int handle,
				    struct folio *folio, size_t count)
{
	long written;
	long error;

	darwinfs_change_begin(inode);
	written = host_transfer(OS_DARWINFS_WRITE, handle, folio_address(folio),
				count, folio_pos(folio), &error);
	darwinfs_change_end(inode);
	if ((size_t)written < count)
		return error ? error : -EIO;
	return 0;
}

/* Writes dirty folios back in calls of up to DARWINFS_IO_FOLIOS folios that
 * follow one another in the file; each call's completion ends their
 * writeback. */
static int darwinfs_writepages(struct address_space *mapping,
			       struct writeback_control *wbc)
{
	struct inode *inode = mapping->host;
	int handle = READ_ONCE(DARWINFS_I(inode)->file);
	struct darwinfs_io *io = NULL;
	struct folio *folio = NULL;
	int error = 0;

	while ((folio = writeback_iter(mapping, wbc, folio, &error))) {
		loff_t size = i_size_read(inode);
		loff_t position = folio_pos(folio);
		size_t count = folio_size(folio);

		/* A folio past the end is one a truncation removes. */
		if (position >= size) {
			folio_unlock(folio);
			continue;
		}
		if (count > size - position)
			count = size - position;
		if (handle < 0) {
			error = -EBADF;
			mapping_set_error(mapping, error);
			folio_unlock(folio);
			continue;
		}
		if (io && (io->count == DARWINFS_IO_FOLIOS ||
			   io->position + io->bytes != position)) {
			darwinfs_write_submit(io, handle);
			io = NULL;
		}
		if (!io)
			io = darwinfs_io_alloc(inode, position,
					       GFP_NOFS | __GFP_NOWARN);
		if (!io) {
			error = darwinfs_write_folio_now(inode, handle, folio,
							 count);
			if (error)
				mapping_set_error(mapping, error);
			folio_unlock(folio);
			continue;
		}
		folio_start_writeback(folio);
		folio_unlock(folio);
		darwinfs_io_add(io, folio, 0, count);
	}
	if (io)
		darwinfs_write_submit(io, handle);
	return error;
}

/* Gives the host the bytes the write holds, and lets their folios go.  After
 * a failure the write gives nothing more. */
static void darwinfs_write_flush(struct darwinfs_write *write)
{
	struct darwinfs_io *io = &write->io;
	unsigned int index;

	if (!io->count)
		return;
	if (!write->error) {
		struct os_darwinfs_call call = {
			.op = OS_DARWINFS_WRITE, .handle = write->handle,
			.buffer = io->vector, .length = io->buffers,
			.offset = io->position,
		};
		long written = darwinfs_call(&call);

		if (written < 0) {
			write->error = written;
			written = 0;
		} else if ((size_t)written < io->bytes) {
			write->error = call.error ? call.error : -EIO;
		}
		write->done = io->position + written;
	}
	for (index = 0; index < io->count; index++)
		folio_put(io->folios[index]);
	io->position += io->bytes;
	io->bytes = 0;
	io->count = 0;
	io->buffers = 0;
}

static int darwinfs_write_begin(const struct kiocb *iocb,
				struct address_space *mapping, loff_t position,
				unsigned int length, struct folio **foliop,
				void **fsdata)
{
	struct inode *inode = mapping->host;
	struct darwinfs_write *write = DARWINFS_I(inode)->write;
	struct folio *folio;

	if (write && write->error)
		return write->error;
	folio = __filemap_get_folio(mapping, position >> PAGE_SHIFT,
				    FGP_WRITEBEGIN, mapping_gfp_mask(mapping));
	if (IS_ERR(folio))
		return PTR_ERR(folio);
	/* Past the end of the file every byte is zero or this write's. */
	if (!folio_test_uptodate(folio) &&
	    folio_pos(folio) >= i_size_read(inode)) {
		folio_zero_range(folio, 0, folio_size(folio));
		folio_mark_uptodate(folio);
	}
	*foliop = folio;
	return 0;
}

static int darwinfs_write_end(const struct kiocb *iocb,
			      struct address_space *mapping, loff_t position,
			      unsigned int length, unsigned int copied,
			      struct folio *folio, void *fsdata)
{
	struct inode *inode = mapping->host;
	struct darwinfs_write *write = DARWINFS_I(inode)->write;
	size_t from = offset_in_folio(folio, position);
	long written = copied;
	long error;

	if (!copied) {
		folio_unlock(folio);
		folio_put(folio);
		return 0;
	}
	if (!folio_test_uptodate(folio) && from == 0 &&
	    copied == folio_size(folio))
		folio_mark_uptodate(folio);
	if (!write) {
		/* Not darwinfs_write_iter()'s: the bytes go through now. */
		written = host_transfer(OS_DARWINFS_WRITE,
					READ_ONCE(DARWINFS_I(inode)->file),
					(char *)folio_address(folio) + from,
					copied, position, &error);
		if (!written && error)
			written = error;
		if (written > 0 && position + written > i_size_read(inode))
			i_size_write(inode, position + written);
		folio_unlock(folio);
		folio_put(folio);
		return written;
	}
	if (position + copied > i_size_read(inode))
		i_size_write(inode, position + copied);
	/* The write keeps the folio's reference until the host has its
	 * bytes. */
	darwinfs_io_add(&write->io, folio, from, copied);
	/*
	 * A reader of a folio that is not up to date reads it from the host,
	 * over the bytes just copied, once the folio is unlocked: the host has
	 * them first.
	 */
	if (!folio_test_uptodate(folio) ||
	    write->io.count == DARWINFS_IO_FOLIOS)
		darwinfs_write_flush(write);
	folio_unlock(folio);
	return copied;
}

static const struct address_space_operations darwinfs_aops = {
	.read_folio = darwinfs_read_folio,
	.readahead = darwinfs_readahead,
	.writepages = darwinfs_writepages,
	.dirty_folio = filemap_dirty_folio,
	.write_begin = darwinfs_write_begin,
	.write_end = darwinfs_write_end,
	.migrate_folio = filemap_migrate_folio,
};

/*
 * write(): the bytes go into the page cache and, before write() returns, to
 * the host, in calls of up to DARWINFS_IO_FOLIOS folios.  What the host
 * refuses is not the file's: its bytes leave the cache, the size they gave
 * the file goes back, and write() reports the bytes before them.
 */
static ssize_t darwinfs_write_iter(struct kiocb *iocb, struct iov_iter *from)
{
	struct file *file = iocb->ki_filp;
	struct inode *inode = file_inode(file);
	struct darwinfs_write *write;
	loff_t start;
	loff_t size;
	ssize_t result;
	int handle;

	handle = darwinfs_handle(inode, file->f_path.dentry);
	if (handle < 0)
		return handle;
	/* An append goes at the end of the host's file as it now is. */
	if (iocb->ki_flags & IOCB_APPEND) {
		result = darwinfs_revalidate_file(file,
				iocb->ki_flags & IOCB_NOWAIT);
		if (result)
			return result;
	}
	write = kzalloc(sizeof(*write), GFP_KERNEL);
	if (!write)
		return -ENOMEM;
	inode_lock(inode);
	result = generic_write_checks(iocb, from);
	if (result <= 0)
		goto out;
	result = file_modified(file);
	if (result)
		goto out;
	start = iocb->ki_pos;
	size = i_size_read(inode);
	write->io.inode = inode;
	write->io.position = start;
	write->handle = handle;
	write->done = start;
	darwinfs_change_begin(inode);
	DARWINFS_I(inode)->write = write;
	result = generic_perform_write(iocb, from);
	darwinfs_write_flush(write);
	DARWINFS_I(inode)->write = NULL;
	if (result > 0 && write->done < start + result) {
		loff_t kept = max(size, write->done);

		if (i_size_read(inode) > kept)
			i_size_write(inode, kept);
		invalidate_inode_pages2_range(inode->i_mapping,
			write->done >> PAGE_SHIFT,
			(start + result - 1) >> PAGE_SHIFT);
		iocb->ki_pos = write->done;
		result = write->done > start ? write->done - start :
					       write->error;
	}
	darwinfs_change_end(inode);
out:
	inode_unlock(inode);
	kfree(write);
	if (result > 0)
		result = generic_write_sync(iocb, result);
	return result;
}

/* Whether an error of asking the host about a name says that the name now
 * names no file, so that the VFS should look it up again. */
static bool darwinfs_name_gone(int error)
{
	return error == -ENOENT || error == -ENOTDIR || error == -ELOOP ||
	       error == -ESTALE;
}

/*
 * Close-to-open on a coherent mount: the host's attributes as they now are,
 * whatever their age, from the file the name now names.  When that is not
 * the inode's file the VFS looks the name up again.  The handle of an inode
 * that has one stays with its file; an inode without one gets one that
 * darwinfs_handle() checks.
 */
static int darwinfs_open(struct inode *inode, struct file *file)
{
	struct dentry *dentry = file->f_path.dentry;
	int handle = READ_ONCE(DARWINFS_I(inode)->file);
	int error;

	if (!DARWINFS_M(inode->i_sb)->coherent || !S_ISREG(inode->i_mode)) {
		handle = darwinfs_handle(inode, dentry);
		if (handle < 0)
			return handle;
		if (file->f_mode & FMODE_WRITE)
			darwinfs_window_stop(inode);
		return 0;
	}
	if (handle >= 0 && d_unhashed(dentry)) {
		darwinfs_refresh_file(inode, handle);
	} else if (handle >= 0) {
		error = darwinfs_refresh(dentry);
		if (error == 0 || darwinfs_name_gone(error)) {
			darwinfs_expire(dentry);
			return -EOPENSTALE;
		}
		if (error < 0)
			return error;
	} else {
		handle = darwinfs_handle(inode, dentry);
		if (darwinfs_name_gone(handle)) {
			darwinfs_expire(dentry);
			return -EOPENSTALE;
		}
		if (handle < 0)
			return handle;
	}
	darwinfs_sync_data(inode);
	return 0;
}

/* On a coherent mount, closing a file the guest may have written through a
 * mapping writes the mapped pages back before close() returns. */
static int darwinfs_flush(struct file *file, fl_owner_t id)
{
	if (!DARWINFS_M(file_inode(file)->i_sb)->coherent ||
	    !(file->f_mode & FMODE_WRITE))
		return 0;
	return filemap_write_and_wait(file->f_mapping);
}

static ssize_t darwinfs_read_iter(struct kiocb *iocb, struct iov_iter *to)
{
	int error = darwinfs_revalidate_file(iocb->ki_filp,
					     iocb->ki_flags & IOCB_NOWAIT);

	if (error)
		return error;
	if (darwinfs_window_started(file_inode(iocb->ki_filp)) &&
	    !(iocb->ki_flags & IOCB_DIRECT))
		return darwinfs_window_read_iter(iocb, to);
	return generic_file_read_iter(iocb, to);
}

static ssize_t darwinfs_splice_read(struct file *in, loff_t *position,
				    struct pipe_inode_info *pipe, size_t length,
				    unsigned int flags)
{
	darwinfs_revalidate_file(in, false);
	if (darwinfs_window_started(file_inode(in)))
		return copy_splice_read(in, position, pipe, length, flags);
	return filemap_splice_read(in, position, pipe, length, flags);
}

/* What is used in place is read ahead into the host's memory alone. */
static int darwinfs_fadvise(struct file *file, loff_t offset, loff_t length,
			    int advice)
{
	if (advice == POSIX_FADV_WILLNEED && offset >= 0 && length >= 0 &&
	    darwinfs_window_started(file_inode(file))) {
		darwinfs_window_read_ahead(file_inode(file), offset, length);
		return 0;
	}
	return generic_fadvise(file, offset, length, advice);
}

static int darwinfs_mmap_prepare(struct vm_area_desc *desc)
{
	struct inode *inode = file_inode(desc->file);
	int handle = READ_ONCE(DARWINFS_I(inode)->file);
	int error;

	darwinfs_revalidate_file(desc->file, false);
	error = generic_file_mmap_prepare(desc);
	if (error || handle < 0 || DARWINFS_M(inode->i_sb)->coherent ||
	    !S_ISREG(inode->i_mode) ||
	    ((desc->vm_flags & VM_SHARED) && (desc->vm_flags & VM_MAYWRITE)))
		return error;
	if (darwinfs_window_start(inode, handle))
		desc->vm_ops = &darwinfs_window_vm_ops;
	return 0;
}

/* A seek from the end, or to data or a hole, needs the host's size. */
static loff_t darwinfs_llseek(struct file *file, loff_t offset, int whence)
{
	if (whence == SEEK_END || whence == SEEK_DATA || whence == SEEK_HOLE)
		darwinfs_revalidate_file(file, false);
	return generic_file_llseek(file, offset, whence);
}

static int darwinfs_fsync(struct file *file, loff_t start, loff_t end,
			  int datasync)
{
	struct inode *inode = file_inode(file);
	int error = file_write_and_wait_range(file, start, end);
	int handle;

	if (error)
		return error;
	handle = READ_ONCE(DARWINFS_I(inode)->file);
	if (handle < 0)
		return 0;
	return host_sync(handle);
}

static long darwinfs_fallocate(struct file *file, int mode, loff_t offset,
			       loff_t length)
{
	struct inode *inode = file_inode(file);
	unsigned int host = 0;
	int handle;
	long error;

	if (mode & ~(FALLOC_FL_KEEP_SIZE | FALLOC_FL_PUNCH_HOLE))
		return -EOPNOTSUPP;
	if ((mode & FALLOC_FL_PUNCH_HOLE) && !(mode & FALLOC_FL_KEEP_SIZE))
		return -EOPNOTSUPP;
	handle = darwinfs_handle(inode, file->f_path.dentry);
	if (handle < 0)
		return handle;
	if (mode & FALLOC_FL_KEEP_SIZE)
		host |= DARWIN_UML_HFS_ALLOCATE_KEEP_SIZE;
	if (mode & FALLOC_FL_PUNCH_HOLE)
		host |= DARWIN_UML_HFS_ALLOCATE_PUNCH_HOLE;
	inode_lock(inode);
	error = filemap_write_and_wait_range(inode->i_mapping, offset,
					     offset + length - 1);
	if (!error && (mode & FALLOC_FL_PUNCH_HOLE))
		truncate_pagecache_range(inode, offset, offset + length - 1);
	if (!error) {
		darwinfs_change_begin(inode);
		error = host_allocate(handle, host, offset, length);
		if (!error && !(mode & FALLOC_FL_KEEP_SIZE) &&
		    offset + length > i_size_read(inode))
			i_size_write(inode, offset + length);
		darwinfs_change_end(inode);
	}
	inode_unlock(inode);
	return error;
}

static const struct file_operations darwinfs_file_fops = {
	.llseek = darwinfs_llseek,
	.read_iter = darwinfs_read_iter,
	.write_iter = darwinfs_write_iter,
	.splice_read = darwinfs_splice_read,
	.splice_write = iter_file_splice_write,
	.mmap_prepare = darwinfs_mmap_prepare,
	.open = darwinfs_open,
	.flush = darwinfs_flush,
	.fsync = darwinfs_fsync,
	.fallocate = darwinfs_fallocate,
	.fadvise = darwinfs_fadvise,
};

/* Directories */

static int darwinfs_dir_open(struct inode *inode, struct file *file)
{
	struct darwinfs_directory *directory;
	char *buffer;
	char *path;

	directory = kzalloc(sizeof(*directory), GFP_KERNEL);
	if (!directory)
		return -ENOMEM;
	path = darwinfs_path(file->f_path.dentry, &buffer);
	if (IS_ERR(path)) {
		kfree(directory);
		return PTR_ERR(path);
	}
	directory->handle = host_opendir(DARWINFS_M(inode->i_sb)->share, path);
	directory->taken_at = jiffies;
	darwinfs_put_path(buffer);
	if (directory->handle < 0) {
		int error = directory->handle;

		kfree(directory);
		return error;
	}
	file->private_data = directory;
	return 0;
}

/* A directory handle is a snapshot the host took: reading and closing it
 * copy and free memory, and no call waits for the host's file system. */
static int darwinfs_dir_release(struct inode *inode, struct file *file)
{
	struct darwinfs_directory *directory = file->private_data;

	darwin_uml_hfs_closedir(directory->handle);
	kfree(directory);
	return 0;
}

/* A coherent mount's listing names `name` with inode number `ino`: a name
 * the guest holds that names no file, or another, is asked about again. */
static void darwinfs_listed(struct dentry *dir, const char *name,
			    unsigned int length, u64 ino)
{
	struct qstr qstr = QSTR_INIT(name, length);
	struct dentry *child = try_lookup_noperm(&qstr, dir);

	if (IS_ERR_OR_NULL(child))
		return;
	if (d_really_is_negative(child) || d_inode(child)->i_ino != ino)
		darwinfs_expire(child);
	dput(child);
}

static int darwinfs_readdir(struct file *file, struct dir_context *context)
{
	struct darwinfs_directory *directory = file->private_data;
	struct inode *inode = file_inode(file);
	struct darwinfs_mount *m = DARWINFS_M(inode->i_sb);
	u8 *buffer;
	long packed;
	long at;

	/* A walk that starts again reads the directory as it now is, as does
	 * one of an older listing than actimeo on a coherent mount. */
	if (context->pos == 0 &&
	    (directory->read ||
	     (m->coherent &&
	      time_after(jiffies, directory->taken_at + m->actimeo)))) {
		char *path_buffer;
		char *path = darwinfs_path(file->f_path.dentry, &path_buffer);
		int handle;

		if (IS_ERR(path))
			return PTR_ERR(path);
		handle = host_opendir(m->share, path);
		darwinfs_put_path(path_buffer);
		if (handle < 0)
			return handle;
		darwin_uml_hfs_closedir(directory->handle);
		directory->handle = handle;
		directory->taken_at = jiffies;
	}
	directory->read = true;
	if (!dir_emit_dots(file, context))
		return 0;
	buffer = kmalloc(PAGE_SIZE, GFP_KERNEL);
	if (!buffer)
		return -ENOMEM;
	for (;;) {
		packed = darwin_uml_hfs_readdir(directory->handle,
						context->pos - 2, buffer,
						PAGE_SIZE);
		if (packed <= 0)
			break;
		for (at = 0; at < packed;) {
			struct darwin_uml_hfs_dirent entry;

			memcpy(&entry, buffer + at, sizeof(entry));
			if (m->coherent)
				darwinfs_listed(file->f_path.dentry,
						(char *)buffer + at + sizeof(entry),
						entry.name_length, entry.inode);
			if (!dir_emit(context, buffer + at + sizeof(entry),
				      entry.name_length, entry.inode, entry.type))
				goto out;
			context->pos = entry.next + 2;
			at += entry.length;
		}
	}
out:
	kfree(buffer);
	return packed < 0 ? packed : 0;
}

static const struct file_operations darwinfs_dir_fops = {
	.llseek = generic_file_llseek,
	.read = generic_read_dir,
	.iterate_shared = darwinfs_readdir,
	.open = darwinfs_dir_open,
	.release = darwinfs_dir_release,
	.fsync = noop_fsync,
};

/* Extended attributes, and the POSIX ACLs stored as them */

static int darwinfs_set_xattr(struct inode *inode, struct dentry *dentry,
			      const char *name, const void *value, size_t size,
			      int flags)
{
	char *buffer;
	char *path;
	int error;

	path = darwinfs_path(dentry, &buffer);
	if (IS_ERR(path))
		return PTR_ERR(path);
	darwinfs_drop_label(inode);
	darwinfs_change_begin(inode);
	if (value)
		error = host_setxattr(DARWINFS_M(inode->i_sb)->share,
			path, name, value, size,
			(flags & XATTR_CREATE ? DARWIN_UML_HFS_XATTR_CREATE : 0) |
			(flags & XATTR_REPLACE ? DARWIN_UML_HFS_XATTR_REPLACE : 0));
	else
		error = host_removexattr(DARWINFS_M(inode->i_sb)->share, path,
					 name);
	darwinfs_put_path(buffer);
	if (!error)
		inode_set_ctime_current(inode);
	darwinfs_change_end(inode);
	return error;
}

static const struct xattr_handler darwinfs_security_xattr;

static int darwinfs_xattr_get(const struct xattr_handler *handler,
			      struct dentry *dentry, struct inode *inode,
			      const char *name, void *value, size_t size)
{
	const char *full;
	char *buffer;
	char *path;
	long result;

	if (!dentry)
		return -ECHILD;
	if (handler == &darwinfs_security_xattr &&
	    !strcmp(name, XATTR_SELINUX_SUFFIX) &&
	    darwinfs_take_label(inode, value, size, &result))
		return result;
	full = xattr_full_name(handler, name);
	path = darwinfs_path(dentry, &buffer);
	if (IS_ERR(path))
		return PTR_ERR(path);
	result = host_getxattr(DARWINFS_M(inode->i_sb)->share, path, full,
			       value, size);
	darwinfs_put_path(buffer);
	return result;
}

static int darwinfs_xattr_set(const struct xattr_handler *handler,
			      struct mnt_idmap *idmap, struct dentry *dentry,
			      struct inode *inode, const char *name,
			      const void *value, size_t size, int flags)
{
	return darwinfs_set_xattr(inode, dentry, xattr_full_name(handler, name),
				  value, size, flags);
}

static bool darwinfs_trusted_list(struct dentry *dentry)
{
	return capable(CAP_SYS_ADMIN);
}

static const struct xattr_handler darwinfs_user_xattr = {
	.prefix = XATTR_USER_PREFIX,
	.get = darwinfs_xattr_get,
	.set = darwinfs_xattr_set,
};

static const struct xattr_handler darwinfs_trusted_xattr = {
	.prefix = XATTR_TRUSTED_PREFIX,
	.list = darwinfs_trusted_list,
	.get = darwinfs_xattr_get,
	.set = darwinfs_xattr_set,
};

static const struct xattr_handler darwinfs_security_xattr = {
	.prefix = XATTR_SECURITY_PREFIX,
	.get = darwinfs_xattr_get,
	.set = darwinfs_xattr_set,
};

static const struct xattr_handler * const darwinfs_xattr_handlers[] = {
	&darwinfs_user_xattr,
	&darwinfs_trusted_xattr,
	&darwinfs_security_xattr,
	NULL,
};

static ssize_t darwinfs_listxattr(struct dentry *dentry, char *list,
				  size_t size)
{
	struct inode *inode = d_inode(dentry);
	bool trusted = capable(CAP_SYS_ADMIN);
	char *names;
	char *buffer;
	char *path;
	long length;
	long at;
	size_t total = 0;

	path = darwinfs_path(dentry, &buffer);
	if (IS_ERR(path))
		return PTR_ERR(path);
	length = host_listxattr(DARWINFS_M(inode->i_sb)->share, path, NULL, 0);
	if (length <= 0) {
		darwinfs_put_path(buffer);
		return length;
	}
	names = kvmalloc(length, GFP_KERNEL);
	if (!names) {
		darwinfs_put_path(buffer);
		return -ENOMEM;
	}
	length = host_listxattr(DARWINFS_M(inode->i_sb)->share, path, names,
				length);
	darwinfs_put_path(buffer);
	for (at = 0; length > 0 && at < length;) {
		size_t name_length = strnlen(names + at, length - at) + 1;

		if ((trusted || strncmp(names + at, XATTR_TRUSTED_PREFIX,
					XATTR_TRUSTED_PREFIX_LEN) != 0) &&
		    strncmp(names + at, DARWINFS_HIDDEN_PREFIX,
			    strlen(DARWINFS_HIDDEN_PREFIX)) != 0) {
			if (size) {
				if (total + name_length > size) {
					kvfree(names);
					return -ERANGE;
				}
				memcpy(list + total, names + at, name_length);
			}
			total += name_length;
		}
		at += name_length;
	}
	kvfree(names);
	return length < 0 ? length : total;
}

/* An ACL as large as this is read in one call. */
#define DARWINFS_ACL_GUESS 256

static struct posix_acl *darwinfs_get_inode_acl(struct inode *inode, int type,
						bool rcu)
{
	const char *name = posix_acl_xattr_name(type);
	int share = DARWINFS_M(inode->i_sb)->share;
	struct posix_acl *acl;
	struct dentry *dentry;
	char *buffer;
	char *path;
	void *value;
	long size;

	if (rcu)
		return ERR_PTR(-ECHILD);
	dentry = d_find_alias(inode);
	if (!dentry)
		return NULL;
	path = darwinfs_path(dentry, &buffer);
	if (IS_ERR(path)) {
		dput(dentry);
		return ERR_CAST(path);
	}
	value = kmalloc(DARWINFS_ACL_GUESS, GFP_KERNEL);
	size = value ? host_getxattr(share, path, name, value,
				     DARWINFS_ACL_GUESS) : -ENOMEM;
	if (size == -ERANGE) {
		kfree(value);
		value = NULL;
		size = host_getxattr(share, path, name, NULL, 0);
		if (size > 0) {
			value = kmalloc(size, GFP_KERNEL);
			size = value ? host_getxattr(share, path, name, value,
						     size) : -ENOMEM;
		}
	}
	darwinfs_put_path(buffer);
	dput(dentry);
	if (size == -ENODATA || size == 0)
		acl = NULL;
	else if (size < 0)
		acl = ERR_PTR(size);
	else
		acl = posix_acl_from_xattr(&init_user_ns, value, size);
	kfree(value);
	return acl;
}

static int darwinfs_store_acl(struct inode *inode, struct dentry *dentry,
			      struct posix_acl *acl, int type)
{
	const char *name = posix_acl_xattr_name(type);
	size_t size;
	void *value;
	int error;

	if (!acl) {
		error = darwinfs_set_xattr(inode, dentry, name, NULL, 0, 0);
		return error == -ENODATA ? 0 : error;
	}
	size = posix_acl_xattr_size(acl->a_count);
	value = kmalloc(size, GFP_KERNEL);
	if (!value)
		return -ENOMEM;
	error = posix_acl_to_xattr(&init_user_ns, acl, value, size);
	if (error >= 0)
		error = darwinfs_set_xattr(inode, dentry, name, value, size, 0);
	kfree(value);
	return error;
}

/*
 * Changes the host's file.  A removed file has nobody left to read the
 * attributes from the host, so they are the inode's alone.
 */
static int darwinfs_change(struct dentry *dentry,
			   const struct darwin_uml_hfs_change *change)
{
	char *buffer;
	char *path;
	int error;

	path = darwinfs_path(dentry, &buffer);
	if (path == ERR_PTR(-ENOENT) && !d_inode(dentry)->i_nlink &&
	    !(change->valid & DARWIN_UML_HFS_CHANGE_SIZE))
		return 0;
	if (IS_ERR(path))
		return PTR_ERR(path);
	error = host_setattr(DARWINFS_M(dentry->d_sb)->share, path, change);
	darwinfs_put_path(buffer);
	return error;
}

/*
 * The host moves a file's birth time back to any earlier modification time it
 * is given.  A guest whose clock is behind the host's gives one when it first
 * truncates a file it has just made, and a guest that copies a file's times
 * gives older ones.  The inode takes the host's new birth time, or the next
 * open would find the name naming another file (-EOPENSTALE).  An open that
 * can look the name up again survives that; the backing file of a FUSE
 * passthrough open, which the kernel reopens by its path, does not.
 */
static void darwinfs_follow_btime(struct inode *inode, struct dentry *dentry,
				  int handle)
{
	struct darwin_uml_hfs_attributes a;
	char *buffer;
	char *path;
	int error;

	if (handle >= 0) {
		error = host_fgetattr(handle, &a);
	} else {
		path = darwinfs_path(dentry, &buffer);
		if (IS_ERR(path))
			return;
		error = host_getattr(DARWINFS_M(inode->i_sb)->share, path, &a);
		darwinfs_put_path(buffer);
	}
	if (error || inode->i_ino != a.inode ||
	    (inode->i_mode & S_IFMT) != darwinfs_file_type(&a))
		return;
	spin_lock(&inode->i_lock);
	DARWINFS_I(inode)->btime.tv_sec = a.btime_sec;
	DARWINFS_I(inode)->btime.tv_nsec = a.btime_nsec;
	spin_unlock(&inode->i_lock);
}

/* The full mode, owner and group a change of any of them stores. */
static void darwinfs_ownership(struct inode *inode,
			       struct darwin_uml_hfs_change *change,
			       umode_t mode, kuid_t uid, kgid_t gid)
{
	change->valid |= DARWIN_UML_HFS_CHANGE_MODE | DARWIN_UML_HFS_CHANGE_UID |
			 DARWIN_UML_HFS_CHANGE_GID;
	change->mode = mode & 07777;
	change->uid = from_kuid(&init_user_ns, uid);
	change->gid = from_kgid(&init_user_ns, gid);
}

static int darwinfs_set_acl(struct mnt_idmap *idmap, struct dentry *dentry,
			    struct posix_acl *acl, int type)
{
	struct inode *inode = d_inode(dentry);
	umode_t mode = inode->i_mode;
	int error = 0;

	darwinfs_change_begin(inode);
	if (type == ACL_TYPE_ACCESS && acl) {
		error = posix_acl_update_mode(idmap, inode, &mode, &acl);
		if (error)
			goto out;
		if (mode != inode->i_mode) {
			struct darwin_uml_hfs_change change = {};

			darwinfs_ownership(inode, &change, mode, inode->i_uid,
					   inode->i_gid);
			error = darwinfs_change(dentry, &change);
			if (error)
				goto out;
			inode->i_mode = mode;
		}
	}
	error = darwinfs_store_acl(inode, dentry, acl, type);
	if (!error)
		set_cached_acl(inode, type, acl);
out:
	darwinfs_change_end(inode);
	return error;
}

/* Inode flags and project IDs */

struct darwinfs_fileattr {
	__le32 flags;
	__le32 project;
};

static int darwinfs_read_fileattr(struct dentry *dentry, u32 *flags,
				  u32 *project)
{
	struct darwinfs_inode *info = DARWINFS_I(d_inode(dentry));
	struct darwinfs_fileattr stored;
	char *buffer;
	char *path;
	long size;

	spin_lock(&info->vfs.i_lock);
	if (info->fileattr_known) {
		*flags = info->fileattr_flags;
		*project = info->fileattr_project;
		spin_unlock(&info->vfs.i_lock);
		return 0;
	}
	spin_unlock(&info->vfs.i_lock);
	*flags = 0;
	*project = 0;
	path = darwinfs_path(dentry, &buffer);
	if (IS_ERR(path))
		return PTR_ERR(path);
	size = host_getxattr(DARWINFS_M(dentry->d_sb)->share, path,
			     DARWINFS_FILEATTR, &stored, sizeof(stored));
	darwinfs_put_path(buffer);
	if (size == -ENODATA)
		size = 0;
	else if (size < 0)
		return size;
	else if (size != sizeof(stored))
		return -EIO;
	if (size) {
		*flags = le32_to_cpu(stored.flags);
		*project = le32_to_cpu(stored.project);
	}
	spin_lock(&info->vfs.i_lock);
	if (!info->fileattr_known) {
		info->fileattr_flags = *flags;
		info->fileattr_project = *project;
		info->fileattr_known = true;
	}
	spin_unlock(&info->vfs.i_lock);
	return 0;
}

static int darwinfs_write_fileattr(struct dentry *dentry, u32 flags,
				   u32 project)
{
	struct darwinfs_inode *info = DARWINFS_I(d_inode(dentry));
	struct darwinfs_fileattr stored = {
		.flags = cpu_to_le32(flags),
		.project = cpu_to_le32(project),
	};
	int error;

	spin_lock(&info->vfs.i_lock);
	info->fileattr_known = false;
	spin_unlock(&info->vfs.i_lock);
	error = darwinfs_set_xattr(d_inode(dentry), dentry, DARWINFS_FILEATTR,
				   &stored, sizeof(stored), 0);
	if (!error) {
		spin_lock(&info->vfs.i_lock);
		info->fileattr_flags = flags;
		info->fileattr_project = project;
		info->fileattr_known = true;
		spin_unlock(&info->vfs.i_lock);
	}
	return error;
}

static int darwinfs_fileattr_get(struct dentry *dentry, struct file_kattr *fa)
{
	u32 flags;
	u32 project;
	int error = darwinfs_read_fileattr(dentry, &flags, &project);

	if (error)
		return error;
	fileattr_fill_flags(fa, flags);
	fa->fsx_projid = project;
	return 0;
}

static int darwinfs_fileattr_set(struct mnt_idmap *idmap, struct dentry *dentry,
				 struct file_kattr *fa)
{
	u32 flags;
	u32 project;
	int error = darwinfs_read_fileattr(dentry, &flags, &project);

	if (error)
		return error;
	if (fa->flags & ~DARWINFS_FLAGS)
		return -EOPNOTSUPP;
	if (fa->fsx_valid) {
		if (fa->fsx_extsize || fa->fsx_cowextsize)
			return -EOPNOTSUPP;
		project = fa->fsx_projid;
	}
	error = darwinfs_write_fileattr(dentry, fa->flags, project);
	if (!error)
		inode_set_ctime_current(d_inode(dentry));
	return error;
}

/* A file created in a directory with FS_PROJINHERIT_FL takes its project, and
 * a directory the flag too, as ext4 does. */
static int darwinfs_inherit_fileattr(struct dentry *dentry, umode_t mode)
{
	struct dentry *parent = dget_parent(dentry);
	u32 flags;
	u32 project;
	int error = darwinfs_read_fileattr(parent, &flags, &project);

	dput(parent);
	if (error || !(flags & FS_PROJINHERIT_FL))
		return error;
	return darwinfs_write_fileattr(dentry,
				       S_ISDIR(mode) ? FS_PROJINHERIT_FL : 0,
				       project);
}

/* Inodes */

static int darwinfs_setattr(struct mnt_idmap *idmap, struct dentry *dentry,
			    struct iattr *attr)
{
	struct inode *inode = d_inode(dentry);
	struct darwin_uml_hfs_change change = {};
	unsigned int valid = attr->ia_valid;
	int handle = READ_ONCE(DARWINFS_I(inode)->file);
	loff_t size = i_size_read(inode);
	bool shrunk = false;
	int error;

	error = setattr_prepare(idmap, dentry, attr);
	if (error)
		return error;
	if (valid & (ATTR_MODE | ATTR_UID | ATTR_GID))
		darwinfs_ownership(inode, &change,
				   valid & ATTR_MODE ? attr->ia_mode : inode->i_mode,
				   valid & ATTR_UID ? attr->ia_uid : inode->i_uid,
				   valid & ATTR_GID ? attr->ia_gid : inode->i_gid);
	if (valid & ATTR_ATIME) {
		change.valid |= DARWIN_UML_HFS_CHANGE_ATIME;
		change.atime_sec = attr->ia_atime.tv_sec;
		change.atime_nsec = attr->ia_atime.tv_nsec;
	}
	if (valid & ATTR_MTIME) {
		change.valid |= DARWIN_UML_HFS_CHANGE_MTIME;
		change.mtime_sec = attr->ia_mtime.tv_sec;
		change.mtime_nsec = attr->ia_mtime.tv_nsec;
	}
	if (valid & ATTR_SIZE)
		darwinfs_window_stop(inode);
	darwinfs_change_begin(inode);
	if (valid & ATTR_SIZE) {
		if (handle >= 0) {
			/*
			 * The cache ends at the new size first: the writeback
			 * of folios past it has ended then, and none starts
			 * again, so nothing extends the host's file after it
			 * is cut.
			 */
			if (attr->ia_size < size) {
				truncate_setsize(inode, attr->ia_size);
				shrunk = true;
			}
			error = host_truncate(handle, attr->ia_size);
			if (error) {
				if (shrunk)
					i_size_write(inode, size);
				goto out;
			}
			/* The size holds even if the rest fails. */
			if (attr->ia_size != i_size_read(inode))
				truncate_setsize(inode, attr->ia_size);
		} else {
			change.valid |= DARWIN_UML_HFS_CHANGE_SIZE;
			change.size = attr->ia_size;
		}
	}
	if (change.valid) {
		struct timespec64 btime = darwinfs_btime(inode);

		error = darwinfs_change(dentry, &change);
		/*
		 * Without a path, as when the only link left is one the guest
		 * does not hold, the file has the time the host cut it.
		 */
		if (error == -ENOENT && (valid & ATTR_SIZE) && handle >= 0 &&
		    !(valid & (ATTR_MODE | ATTR_UID | ATTR_GID |
			       ATTR_ATIME_SET | ATTR_MTIME_SET)))
			error = 0;
		if (error)
			goto out;
		if ((change.valid & DARWIN_UML_HFS_CHANGE_MTIME) &&
		    timespec64_compare(&attr->ia_mtime, &btime) < 0)
			darwinfs_follow_btime(inode, dentry, handle);
	}
	if ((valid & ATTR_SIZE) && attr->ia_size != i_size_read(inode))
		truncate_setsize(inode, attr->ia_size);
	setattr_copy(idmap, inode, attr);
	if (valid & ATTR_MODE)
		error = posix_acl_chmod(idmap, dentry, inode->i_mode);
out:
	darwinfs_change_end(inode);
	return error;
}

static int darwinfs_getattr(struct mnt_idmap *idmap, const struct path *path,
			    struct kstat *stat, u32 request_mask,
			    unsigned int flags)
{
	struct inode *inode = d_inode(path->dentry);
	bool coherent = DARWINFS_M(inode->i_sb)->coherent;
	unsigned int sync = flags & AT_STATX_SYNC_TYPE;
	int handle = READ_ONCE(DARWINFS_I(inode)->file);

	/* On a coherent mount a file the guest has opened is asked about
	 * through its handle, a name that now names another file expires, and
	 * the pages follow the size and times reported. */
	if (sync == AT_STATX_FORCE_SYNC ||
	    (sync != AT_STATX_DONT_SYNC && darwinfs_attributes_stale(inode))) {
		if (coherent && handle >= 0)
			darwinfs_refresh_file(inode, handle);
		else if (darwinfs_refresh(path->dentry) == 0)
			darwinfs_expire(path->dentry);
	}
	if (coherent && sync != AT_STATX_DONT_SYNC)
		darwinfs_sync_data(inode);
	generic_fillattr(idmap, request_mask, inode, stat);
	stat->result_mask |= STATX_BTIME;
	stat->btime = darwinfs_btime(inode);
	return 0;
}

static int darwinfs_init_xattrs(struct inode *inode,
				const struct xattr *xattrs, void *data)
{
	struct dentry *dentry = data;
	const struct xattr *xattr;
	char *name;
	int error = 0;

	for (xattr = xattrs; xattr->name && !error; xattr++) {
		name = kasprintf(GFP_KERNEL, XATTR_SECURITY_PREFIX "%s",
				 xattr->name);
		if (!name)
			return -ENOMEM;
		error = darwinfs_set_xattr(inode, dentry, name, xattr->value,
					   xattr->value_len, 0);
		kfree(name);
	}
	return error;
}

/* Creates a file of `mode`'s type beneath `dir` and instantiates `dentry`. */
static int darwinfs_make(struct inode *dir, struct dentry *dentry,
			 umode_t mode, dev_t rdev, const char *target)
{
	struct darwin_uml_hfs_attributes a;
	struct posix_acl *default_acl = NULL;
	struct posix_acl *acl = NULL;
	struct inode *inode;
	kuid_t uid = current_fsuid();
	kgid_t gid = current_fsgid();
	char *buffer;
	char *path;
	int error;

	if (dentry->d_name.len > DARWINFS_NAME_MAX)
		return -ENAMETOOLONG;
	if (dir->i_mode & S_ISGID) {
		gid = dir->i_gid;
		if (S_ISDIR(mode))
			mode |= S_ISGID;
	}
	if (!S_ISLNK(mode)) {
		error = posix_acl_create(dir, &mode, &default_acl, &acl);
		if (error)
			return error;
	}
	path = darwinfs_path(dentry, &buffer);
	if (IS_ERR(path)) {
		error = PTR_ERR(path);
		goto out;
	}
	darwinfs_change_begin(dir);
	error = host_create(DARWINFS_M(dir->i_sb)->share, path, mode,
			    from_kuid(&init_user_ns, uid),
			    from_kgid(&init_user_ns, gid),
			    new_encode_dev(rdev), target, &a);
	darwinfs_put_path(buffer);
	if (error)
		goto end;
	inode = darwinfs_iget(dir->i_sb, &a, NULL, 0);
	if (IS_ERR(inode)) {
		error = PTR_ERR(inode);
		goto end;
	}
	d_instantiate(dentry, inode);
	if (default_acl)
		error = darwinfs_store_acl(inode, dentry, default_acl,
					   ACL_TYPE_DEFAULT);
	if (!error && acl)
		error = darwinfs_store_acl(inode, dentry, acl, ACL_TYPE_ACCESS);
	if (!error)
		error = darwinfs_inherit_fileattr(dentry, mode);
	if (!error)
		error = security_inode_init_security(inode, dir, &dentry->d_name,
						     darwinfs_init_xattrs, dentry);
	if (error == -EOPNOTSUPP)
		error = 0;
	inode_set_mtime_to_ts(dir, inode_set_ctime_current(dir));
end:
	darwinfs_change_end(dir);
out:
	posix_acl_release(default_acl);
	posix_acl_release(acl);
	return error;
}

static int darwinfs_create(struct mnt_idmap *idmap, struct inode *dir,
			   struct dentry *dentry, umode_t mode, bool excl)
{
	return darwinfs_make(dir, dentry, mode | S_IFREG, 0, NULL);
}

static int darwinfs_mknod(struct mnt_idmap *idmap, struct inode *dir,
			  struct dentry *dentry, umode_t mode, dev_t rdev)
{
	return darwinfs_make(dir, dentry, mode, rdev, NULL);
}

static struct dentry *darwinfs_mkdir(struct mnt_idmap *idmap,
				     struct inode *dir, struct dentry *dentry,
				     umode_t mode)
{
	int error = darwinfs_make(dir, dentry, mode | S_IFDIR, 0, NULL);

	return error ? ERR_PTR(error) : NULL;
}

static int darwinfs_symlink(struct mnt_idmap *idmap, struct inode *dir,
			    struct dentry *dentry, const char *target)
{
	return darwinfs_make(dir, dentry, S_IFLNK | 0777, 0, target);
}

static struct dentry *darwinfs_lookup(struct inode *dir, struct dentry *dentry,
				      unsigned int flags)
{
	struct darwin_uml_hfs_attributes a;
	struct inode *inode = NULL;
	unsigned long stamp = darwinfs_stamp(dir);
	long label_length = 0;
	char *label = NULL;
	char *buffer;
	char *path;
	int error;

	if (dentry->d_name.len > DARWINFS_NAME_MAX)
		return ERR_PTR(-ENAMETOOLONG);
	path = darwinfs_path(dentry, &buffer);
	if (IS_ERR(path))
		return ERR_CAST(path);
	/* SELinux reads a new inode's label as the dentry is spliced. */
	if (security_ismaclabel(XATTR_SELINUX_SUFFIX))
		label = kmalloc(DARWINFS_LABEL_GUESS, GFP_KERNEL);
	error = host_lookup(DARWINFS_M(dir->i_sb)->share, path, &a, label,
			    &label_length);
	darwinfs_put_path(buffer);
	if (error == 0)
		inode = darwinfs_iget(dir->i_sb, &a, &label, label_length);
	else if (error != -ENOENT)
		inode = ERR_PTR(error);
	kfree(label);
	darwinfs_name_checked(dentry, stamp);
	return d_splice_alias(inode, dentry);
}

/*
 * On a coherent mount, a name, or the absence of one, that is older than
 * actimeo, or that an event of the host's expired, asks the host again
 * whether it still names the same file, or still none; otherwise the VFS
 * looks it up afresh.  LOOKUP_REVAL, which the VFS sets when an open found
 * the name stale, always asks.
 */
static int darwinfs_d_revalidate(struct inode *dir, const struct qstr *name,
				 struct dentry *dentry, unsigned int flags)
{
	struct darwinfs_mount *m = DARWINFS_M(dentry->d_sb);
	unsigned long stamp = darwinfs_stamp(dir);
	struct darwin_uml_hfs_attributes a;
	struct darwinfs_check check;
	struct inode *inode;
	char *buffer;
	char *path;
	int error;

	if (!(flags & LOOKUP_REVAL) && m->actimeo &&
	    time_before(jiffies, READ_ONCE(dentry->d_time) + m->actimeo) &&
	    READ_ONCE(dentry->d_fsdata) == (void *)stamp)
		return 1;
	if (flags & LOOKUP_RCU)
		return -ECHILD;
	path = darwinfs_path(dentry, &buffer);
	if (IS_ERR(path))
		return 0;
	inode = d_inode(dentry);
	if (inode)
		darwinfs_check_begin(inode, &check);
	error = host_getattr(m->share, path, &a);
	darwinfs_put_path(buffer);
	if (!inode) {
		if (error != -ENOENT)
			return 0;
	} else {
		if (error || !darwinfs_test(inode, &a))
			return 0;
		darwinfs_check_end(inode, &check, &a);
	}
	darwinfs_name_checked(dentry, stamp);
	return 1;
}

static const struct dentry_operations darwinfs_revalidating_dops = {
	.d_revalidate = darwinfs_d_revalidate,
};

static int darwinfs_link(struct dentry *existing, struct inode *dir,
			 struct dentry *dentry)
{
	struct inode *inode = d_inode(existing);
	char *from_buffer;
	char *to_buffer;
	char *from;
	char *to;
	int error;

	from = darwinfs_path(existing, &from_buffer);
	if (IS_ERR(from))
		return PTR_ERR(from);
	to = darwinfs_path(dentry, &to_buffer);
	if (IS_ERR(to)) {
		darwinfs_put_path(from_buffer);
		return PTR_ERR(to);
	}
	darwinfs_change_begin(dir);
	darwinfs_change_begin(inode);
	error = host_link(DARWINFS_M(dir->i_sb)->share, from, to);
	darwinfs_put_path(from_buffer);
	darwinfs_put_path(to_buffer);
	if (!error) {
		inc_nlink(inode);
		inode_set_ctime_current(inode);
		inode_set_mtime_to_ts(dir, inode_set_ctime_current(dir));
		ihold(inode);
		d_instantiate(dentry, inode);
	}
	darwinfs_change_end(inode);
	darwinfs_change_end(dir);
	return error;
}

static int darwinfs_remove(struct inode *dir, struct dentry *dentry,
			   bool directory)
{
	struct inode *inode = d_inode(dentry);
	char *buffer;
	char *path;
	int error;

	path = darwinfs_path(dentry, &buffer);
	if (IS_ERR(path))
		return PTR_ERR(path);
	darwinfs_change_begin(dir);
	darwinfs_change_begin(inode);
	error = host_unlink(DARWINFS_M(dir->i_sb)->share, path, directory);
	darwinfs_put_path(buffer);
	if (!error) {
		if (directory)
			clear_nlink(inode);
		else
			drop_nlink(inode);
		inode_set_ctime_current(inode);
		inode_set_mtime_to_ts(dir, inode_set_ctime_current(dir));
	}
	darwinfs_change_end(inode);
	darwinfs_change_end(dir);
	return error;
}

static int darwinfs_unlink(struct inode *dir, struct dentry *dentry)
{
	return darwinfs_remove(dir, dentry, false);
}

static int darwinfs_rmdir(struct inode *dir, struct dentry *dentry)
{
	return darwinfs_remove(dir, dentry, true);
}

static int darwinfs_rename(struct mnt_idmap *idmap, struct inode *old_dir,
			   struct dentry *old_dentry, struct inode *new_dir,
			   struct dentry *new_dentry, unsigned int flags)
{
	struct inode *changed[4] = {
		old_dir, new_dir, d_inode(old_dentry), d_inode(new_dentry),
	};
	unsigned int host = 0;
	char *from_buffer;
	char *to_buffer;
	char *from;
	char *to;
	int error;
	int index;

	if (flags & ~(RENAME_NOREPLACE | RENAME_EXCHANGE))
		return -EINVAL;
	if (flags & RENAME_NOREPLACE)
		host |= DARWIN_UML_HFS_RENAME_NOREPLACE;
	if (flags & RENAME_EXCHANGE)
		host |= DARWIN_UML_HFS_RENAME_EXCHANGE;
	from = darwinfs_path(old_dentry, &from_buffer);
	if (IS_ERR(from))
		return PTR_ERR(from);
	to = darwinfs_path(new_dentry, &to_buffer);
	if (IS_ERR(to)) {
		darwinfs_put_path(from_buffer);
		return PTR_ERR(to);
	}
	for (index = 0; index < ARRAY_SIZE(changed); index++)
		if (changed[index])
			darwinfs_change_begin(changed[index]);
	error = host_rename(DARWINFS_M(old_dir->i_sb)->share, from, to, host);
	darwinfs_put_path(from_buffer);
	darwinfs_put_path(to_buffer);
	if (!error) {
		if (!(flags & RENAME_EXCHANGE) &&
		    d_really_is_positive(new_dentry)) {
			struct inode *replaced = d_inode(new_dentry);

			if (d_is_dir(new_dentry))
				clear_nlink(replaced);
			else
				drop_nlink(replaced);
		}
		inode_set_mtime_to_ts(old_dir,
				      inode_set_ctime_current(old_dir));
		inode_set_mtime_to_ts(new_dir,
				      inode_set_ctime_current(new_dir));
	}
	for (index = 0; index < ARRAY_SIZE(changed); index++)
		if (changed[index])
			darwinfs_change_end(changed[index]);
	return error;
}

static const char *darwinfs_get_link(struct dentry *dentry,
				     struct inode *inode,
				     struct delayed_call *done)
{
	return page_get_link(dentry, inode, done);
}

#define DARWINFS_COMMON_IOPS \
	.setattr = darwinfs_setattr, \
	.getattr = darwinfs_getattr, \
	.listxattr = darwinfs_listxattr, \
	.get_inode_acl = darwinfs_get_inode_acl, \
	.set_acl = darwinfs_set_acl, \
	.fileattr_get = darwinfs_fileattr_get, \
	.fileattr_set = darwinfs_fileattr_set

static const struct inode_operations darwinfs_file_iops = {
	DARWINFS_COMMON_IOPS,
};

static const struct inode_operations darwinfs_special_iops = {
	DARWINFS_COMMON_IOPS,
};

static const struct inode_operations darwinfs_link_iops = {
	.get_link = darwinfs_get_link,
	.setattr = darwinfs_setattr,
	.getattr = darwinfs_getattr,
	.listxattr = darwinfs_listxattr,
};

static const struct inode_operations darwinfs_dir_iops = {
	DARWINFS_COMMON_IOPS,
	.lookup = darwinfs_lookup,
	.create = darwinfs_create,
	.mknod = darwinfs_mknod,
	.mkdir = darwinfs_mkdir,
	.symlink = darwinfs_symlink,
	.link = darwinfs_link,
	.unlink = darwinfs_unlink,
	.rmdir = darwinfs_rmdir,
	.rename = darwinfs_rename,
};

/* The host's events, on coherent mounts */

/* The mounts the host's events reach, and the buffer they are moved into
 * once the interrupt is set up. */
static DEFINE_MUTEX(darwinfs_coherent_lock);
static LIST_HEAD(darwinfs_coherent_mounts);
static u8 *darwinfs_event_buffer;

/*
 * The host changed `path` beneath the share: the deepest name of it the
 * guest holds is asked about again, as is every name in that name's
 * directory, and when the guest holds the path itself, its attributes and,
 * for a file with cached pages, its data at once.
 */
static void darwinfs_path_changed(struct super_block *sb, const char *path,
				  size_t length)
{
	struct dentry *parent = dget(sb->s_root);
	struct dentry *found = NULL;
	const char *end = path + length;
	const char *at = path;

	while (at < end) {
		const char *slash = memchr(at, '/', end - at);
		struct qstr name = QSTR_INIT(at, (slash ? slash : end) - at);
		struct dentry *child = try_lookup_noperm(&name, parent);

		if (IS_ERR_OR_NULL(child))
			break;
		if (d_really_is_negative(child)) {
			dput(child);
			break;
		}
		if (!slash || !d_can_lookup(child)) {
			found = child;
			break;
		}
		dput(parent);
		parent = child;
		at = slash + 1;
	}
	if (!length) {
		found = parent;
		parent = NULL;
	}
	if (parent)
		darwinfs_host_changed(d_inode(parent), true);
	if (found) {
		struct inode *inode = d_inode(found);
		int handle = READ_ONCE(DARWINFS_I(inode)->file);

		darwinfs_host_changed(inode, S_ISDIR(inode->i_mode));
		if (S_ISREG(inode->i_mode) && inode->i_mapping->nrpages) {
			if (handle >= 0)
				darwinfs_refresh_file(inode, handle);
			else
				darwinfs_refresh(found);
			darwinfs_sync_data(inode);
		}
		dput(found);
	}
	dput(parent);
}

static void darwinfs_event(const struct darwin_uml_hfs_event *event,
			   const char *path)
{
	struct darwinfs_mount *m;
	struct super_block *sb = NULL;

	mutex_lock(&darwinfs_coherent_lock);
	list_for_each_entry(m, &darwinfs_coherent_mounts, coherent_node) {
		if (m->share == event->share &&
		    atomic_inc_not_zero(&m->sb->s_active)) {
			sb = m->sb;
			break;
		}
	}
	mutex_unlock(&darwinfs_coherent_lock);
	if (!sb)
		return;
	if (event->flags & DARWIN_UML_HFS_EVENT_ALL)
		atomic_inc(&m->epoch);
	else
		darwinfs_path_changed(sb, path, event->path_length);
	deactivate_super(sb);
}

static void darwinfs_events(struct work_struct *work)
{
	u8 *buffer = darwinfs_event_buffer;
	long packed;

	while ((packed = darwin_uml_hfs_events(buffer,
					       DARWINFS_EVENT_BUFFER)) > 0) {
		struct darwin_uml_hfs_event event;
		long at;

		for (at = 0; at + (long)sizeof(event) <= packed;
		     at += event.length) {
			memcpy(&event, buffer + at, sizeof(event));
			if (event.length < sizeof(event) ||
			    event.length > packed - at ||
			    event.path_length > event.length - sizeof(event))
				break;
			darwinfs_event(&event, (char *)buffer + at +
						   sizeof(event));
		}
	}
}

static DECLARE_WORK(darwinfs_event_work, darwinfs_events);

static irqreturn_t darwinfs_event_interrupt(int irq, void *data)
{
	/* Moving no events quiets the descriptor; the work moves them. */
	darwin_uml_hfs_events(NULL, 0);
	queue_work(system_unbound_wq, &darwinfs_event_work);
	return IRQ_HANDLED;
}

/* The host's events reach the coherent mount from now on.  Without them,
 * names and attributes still expire after actimeo. */
static void darwinfs_listen(struct darwinfs_mount *m, struct super_block *sb)
{
	int descriptor;
	int irq;

	m->sb = sb;
	mutex_lock(&darwinfs_coherent_lock);
	if (!darwinfs_event_buffer) {
		u8 *buffer = kmalloc(DARWINFS_EVENT_BUFFER, GFP_KERNEL);

		descriptor = darwin_uml_hfs_irq_fd();
		irq = descriptor;
		if (buffer && descriptor >= 0)
			irq = um_request_irq(UM_IRQ_ALLOC, descriptor, IRQ_READ,
					     darwinfs_event_interrupt, 0,
					     "darwinfs", NULL);
		if (buffer && irq >= 0)
			darwinfs_event_buffer = buffer;
		else
			kfree(buffer);
		if (!darwinfs_event_buffer)
			pr_warn("darwinfs: the host's changes reach no mount "
				"(%d)\n", buffer ? irq : -ENOMEM);
	}
	list_add(&m->coherent_node, &darwinfs_coherent_mounts);
	mutex_unlock(&darwinfs_coherent_lock);
}

/* The superblock */

static struct inode *darwinfs_alloc_inode(struct super_block *sb)
{
	struct darwinfs_inode *info;

	info = alloc_inode_sb(sb, darwinfs_inode_cache, GFP_KERNEL);
	if (!info)
		return NULL;
	info->file = -1;
	mutex_init(&info->lock);
	atomic_set(&info->changing, 0);
	info->changes = 0;
	info->checked = 0;
	info->epoch = 0;
	info->checked_at = jiffies;
	info->names = 0;
	info->write = NULL;
	darwinfs_window_init_file(&info->window);
	info->fileattr_known = false;
	info->label_held = false;
	info->label = NULL;
	return &info->vfs;
}

static void darwinfs_free_inode(struct inode *inode)
{
	kfree(DARWINFS_I(inode)->label);
	kmem_cache_free(darwinfs_inode_cache, DARWINFS_I(inode));
}

static void darwinfs_evict_inode(struct inode *inode)
{
	truncate_inode_pages_final(&inode->i_data);
	darwinfs_window_evict(inode);
	clear_inode(inode);
	if (DARWINFS_I(inode)->file >= 0) {
		host_close(DARWINFS_I(inode)->file);
		DARWINFS_I(inode)->file = -1;
	}
}

static int darwinfs_statfs(struct dentry *dentry, struct kstatfs *statfs)
{
	struct darwin_uml_hfs_volume volume;
	int error;

	error = host_statfs(DARWINFS_M(dentry->d_sb)->share, &volume);
	if (error)
		return error;
	statfs->f_type = DARWINFS_MAGIC;
	statfs->f_bsize = volume.block_size;
	statfs->f_frsize = volume.block_size;
	statfs->f_blocks = volume.blocks;
	statfs->f_bfree = volume.free;
	statfs->f_bavail = volume.available;
	statfs->f_files = volume.files;
	statfs->f_ffree = volume.free_files;
	statfs->f_namelen = volume.name_max;
	return 0;
}

static int darwinfs_show_options(struct seq_file *seq, struct dentry *root)
{
	struct darwinfs_mount *m = DARWINFS_M(root->d_sb);

	if (!uid_eq(m->uid, GLOBAL_ROOT_UID))
		seq_printf(seq, ",uid=%u", from_kuid(&init_user_ns, m->uid));
	if (!gid_eq(m->gid, GLOBAL_ROOT_GID))
		seq_printf(seq, ",gid=%u", from_kgid(&init_user_ns, m->gid));
	seq_printf(seq, ",file_mode=%o,dir_mode=%o", m->file_mode, m->dir_mode);
	if (m->escape_names)
		seq_puts(seq, ",escape_names");
	if (m->coherent)
		seq_printf(seq, ",coherent,actimeo=%u", m->actimeo_ms);
	return 0;
}

static const struct super_operations darwinfs_sops = {
	.alloc_inode = darwinfs_alloc_inode,
	.free_inode = darwinfs_free_inode,
	.evict_inode = darwinfs_evict_inode,
	.statfs = darwinfs_statfs,
	.show_options = darwinfs_show_options,
};

static int darwinfs_fill_super(struct super_block *sb, struct fs_context *fc)
{
	struct darwinfs_mount *m = sb->s_fs_info;
	struct darwin_uml_hfs_attributes a;
	struct inode *root;
	u32 flags = (m->escape_names ? DARWIN_UML_HFS_MOUNT_ESCAPE_NAMES : 0) |
		    (m->coherent ? DARWIN_UML_HFS_MOUNT_COHERENT : 0);
	int error;

	if (!fc->source)
		return invalfc(fc, "darwinfs needs the tag of a host directory");
	if (m->actimeo_set && !m->coherent)
		return invalfc(fc, "actimeo= is an option of a coherent mount");
	m->share = host_mount(fc->source, &flags);
	if (m->share < 0)
		return invalfc(fc, "the host shares no directory tagged %s",
			       fc->source);
	if (flags & DARWIN_UML_HFS_SHARE_READ_ONLY)
		sb->s_flags |= SB_RDONLY;
	sb->s_flags |= SB_POSIXACL;
	sb->s_magic = DARWINFS_MAGIC;
	sb->s_op = &darwinfs_sops;
	sb->s_xattr = darwinfs_xattr_handlers;
	sb->s_blocksize = PAGE_SIZE;
	sb->s_blocksize_bits = PAGE_SHIFT;
	sb->s_maxbytes = MAX_LFS_FILESIZE;
	sb->s_time_gran = 1;
	if (m->coherent)
		set_default_d_op(sb, &darwinfs_revalidating_dops);
	error = super_setup_bdi(sb);
	if (error)
		return error;
	error = host_getattr(m->share, "", &a);
	if (error)
		return error;
	if (!S_ISDIR(a.mode))
		return -ENOTDIR;
	root = darwinfs_iget(sb, &a, NULL, 0);
	if (IS_ERR(root))
		return PTR_ERR(root);
	sb->s_root = d_make_root(root);
	if (!sb->s_root)
		return -ENOMEM;
	if (m->coherent)
		darwinfs_listen(m, sb);
	return 0;
}

enum {
	Opt_uid, Opt_gid, Opt_file_mode, Opt_dir_mode, Opt_escape_names,
	Opt_coherent, Opt_actimeo,
};

static const struct fs_parameter_spec darwinfs_parameters[] = {
	fsparam_u32("uid", Opt_uid),
	fsparam_u32("gid", Opt_gid),
	fsparam_u32oct("file_mode", Opt_file_mode),
	fsparam_u32oct("dir_mode", Opt_dir_mode),
	fsparam_flag("escape_names", Opt_escape_names),
	fsparam_flag("coherent", Opt_coherent),
	fsparam_u32("actimeo", Opt_actimeo),
	{}
};

static int darwinfs_parse_param(struct fs_context *fc,
				struct fs_parameter *param)
{
	struct darwinfs_mount *m = fc->s_fs_info;
	struct fs_parse_result result;
	int option;

	option = fs_parse(fc, darwinfs_parameters, param, &result);
	if (option < 0)
		return option;
	switch (option) {
	case Opt_uid:
		m->uid = make_kuid(&init_user_ns, result.uint_32);
		if (!uid_valid(m->uid))
			return invalfc(fc, "invalid uid");
		break;
	case Opt_gid:
		m->gid = make_kgid(&init_user_ns, result.uint_32);
		if (!gid_valid(m->gid))
			return invalfc(fc, "invalid gid");
		break;
	case Opt_file_mode:
		m->file_mode = result.uint_32 & 07777;
		break;
	case Opt_dir_mode:
		m->dir_mode = result.uint_32 & 07777;
		break;
	case Opt_escape_names:
		m->escape_names = true;
		break;
	case Opt_coherent:
		m->coherent = true;
		break;
	case Opt_actimeo:
		m->actimeo_ms = result.uint_32;
		m->actimeo = msecs_to_jiffies(result.uint_32);
		m->actimeo_set = true;
		break;
	}
	return 0;
}

static int darwinfs_get_tree(struct fs_context *fc)
{
	return get_tree_nodev(fc, darwinfs_fill_super);
}

static void darwinfs_free_fc(struct fs_context *fc)
{
	kfree(fc->s_fs_info);
}

static const struct fs_context_operations darwinfs_context_ops = {
	.parse_param = darwinfs_parse_param,
	.get_tree = darwinfs_get_tree,
	.free = darwinfs_free_fc,
};

static int darwinfs_init_fs_context(struct fs_context *fc)
{
	struct darwinfs_mount *m = kzalloc(sizeof(*m), GFP_KERNEL);

	if (!m)
		return -ENOMEM;
	m->share = -1;
	m->uid = GLOBAL_ROOT_UID;
	m->gid = GLOBAL_ROOT_GID;
	m->file_mode = 0644;
	m->dir_mode = 0755;
	m->actimeo_ms = DARWINFS_ACTIMEO;
	m->actimeo = msecs_to_jiffies(DARWINFS_ACTIMEO);
	atomic_set(&m->epoch, 0);
	INIT_LIST_HEAD(&m->coherent_node);
	fc->s_fs_info = m;
	fc->ops = &darwinfs_context_ops;
	return 0;
}

static void darwinfs_kill_sb(struct super_block *sb)
{
	struct darwinfs_mount *m = sb->s_fs_info;

	if (m) {
		mutex_lock(&darwinfs_coherent_lock);
		list_del_init(&m->coherent_node);
		mutex_unlock(&darwinfs_coherent_lock);
	}
	kill_anon_super(sb);
	if (m) {
		if (m->share >= 0)
			host_unmount(m->share);
		kfree(m);
	}
}

static struct file_system_type darwinfs_type = {
	.owner = THIS_MODULE,
	.name = "darwinfs",
	.init_fs_context = darwinfs_init_fs_context,
	.parameters = darwinfs_parameters,
	.kill_sb = darwinfs_kill_sb,
};

static void darwinfs_init_once(void *data)
{
	struct darwinfs_inode *info = data;

	inode_init_once(&info->vfs);
}

static int __init darwinfs_init(void)
{
	int error;

	darwinfs_inode_cache = kmem_cache_create("darwinfs_inode",
		sizeof(struct darwinfs_inode), 0,
		SLAB_RECLAIM_ACCOUNT | SLAB_ACCOUNT, darwinfs_init_once);
	if (!darwinfs_inode_cache)
		return -ENOMEM;
	error = register_filesystem(&darwinfs_type);
	if (error)
		kmem_cache_destroy(darwinfs_inode_cache);
	return error;
}
fs_initcall(darwinfs_init);
