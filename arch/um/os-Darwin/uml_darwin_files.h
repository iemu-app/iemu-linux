/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef UML_DARWIN_FILES_ABI_H
#define UML_DARWIN_FILES_ABI_H

#include <stdint.h>

/*
 * Host directories: a guest filesystem whose files are the files of a host
 * directory.  The host shares a directory under a tag the guest mounts; a path
 * is relative to the share's root, '/'-separated, with no empty, "." or ".."
 * component, and the root itself is the empty path.
 *
 * The guest's file type, mode, owner and device number live in an extended
 * attribute of the host file, and the guest's own extended attributes in
 * prefixed ones, so a host file stays a plain file or directory the host can
 * read: a guest symbolic link is a file holding its target, and a guest
 * device, FIFO or socket is an empty file.  A host file without that
 * attribute reports its host type alone (DARWIN_UML_HFS_GUEST_METADATA clear)
 * and the guest applies its mount's defaults.
 *
 * Every function returns a non-negative result or a negated Linux errno.
 */

#define DARWIN_UML_HFS_PATH_MAX 4096

/* The share is read-only (darwin_uml_hfs_mount's flags, on the way out). */
#define DARWIN_UML_HFS_SHARE_READ_ONLY 0x1u
/* The mount keeps guest names that are not UTF-8, which APFS refuses, under
 * escaped host names (darwin_uml_hfs_mount's flags, on the way in). */
#define DARWIN_UML_HFS_MOUNT_ESCAPE_NAMES 0x100u
/* The mount hears what the host changes in the share (darwin_uml_hfs_mount's
 * flags, on the way in): the host queues an event for it
 * (darwin_uml_hfs_events) for each path it learns has changed. */
#define DARWIN_UML_HFS_MOUNT_COHERENT 0x200u

/* The attributes carry the guest's own type, mode, owner and device. */
#define DARWIN_UML_HFS_GUEST_METADATA 0x1u

struct darwin_uml_hfs_attributes {
	uint64_t inode;
	uint64_t size;
	/* In 512-byte units. */
	uint64_t blocks;
	int64_t atime_sec;
	int64_t mtime_sec;
	int64_t ctime_sec;
	int64_t btime_sec;
	uint32_t atime_nsec;
	uint32_t mtime_nsec;
	uint32_t ctime_nsec;
	uint32_t btime_nsec;
	/* Linux's mode, its file type included. */
	uint32_t mode;
	uint32_t uid;
	uint32_t gid;
	/* Linux's new_encode_dev() form. */
	uint32_t rdev;
	uint32_t nlink;
	uint32_t flags;
};

/* Which fields of darwin_uml_hfs_change apply. */
#define DARWIN_UML_HFS_CHANGE_MODE 0x01u
#define DARWIN_UML_HFS_CHANGE_UID 0x02u
#define DARWIN_UML_HFS_CHANGE_GID 0x04u
#define DARWIN_UML_HFS_CHANGE_SIZE 0x08u
#define DARWIN_UML_HFS_CHANGE_ATIME 0x10u
#define DARWIN_UML_HFS_CHANGE_MTIME 0x20u

struct darwin_uml_hfs_change {
	uint32_t valid;
	/* Permission bits only: a file's type never changes. */
	uint32_t mode;
	uint32_t uid;
	uint32_t gid;
	uint64_t size;
	int64_t atime_sec;
	int64_t mtime_sec;
	uint32_t atime_nsec;
	uint32_t mtime_nsec;
};

struct darwin_uml_hfs_volume {
	uint64_t block_size;
	uint64_t blocks;
	uint64_t free;
	uint64_t available;
	uint64_t files;
	uint64_t free_files;
	uint32_t name_max;
	uint32_t reserved;
};

/* One directory entry darwin_uml_hfs_readdir packs: this header, then
 * name_length bytes of name with no terminator, padded to 8 bytes. `next` is
 * the position that follows the entry. */
struct darwin_uml_hfs_dirent {
	uint64_t inode;
	uint64_t next;
	uint16_t length;
	/* Linux's DT_* value. */
	uint8_t type;
	uint8_t name_length;
	uint32_t reserved;
};

/* darwin_uml_hfs_rename flags. */
#define DARWIN_UML_HFS_RENAME_NOREPLACE 0x1u
#define DARWIN_UML_HFS_RENAME_EXCHANGE 0x2u

/* darwin_uml_hfs_setxattr flags. */
#define DARWIN_UML_HFS_XATTR_CREATE 0x1u
#define DARWIN_UML_HFS_XATTR_REPLACE 0x2u

/* darwin_uml_hfs_allocate modes, Linux's fallocate() bits. */
#define DARWIN_UML_HFS_ALLOCATE_KEEP_SIZE 0x1u
#define DARWIN_UML_HFS_ALLOCATE_PUNCH_HOLE 0x2u

/* darwin_uml_hfs_map flags. */
#define DARWIN_UML_HFS_MAP_KEEP 0x1u

/* One event darwin_uml_hfs_events packs: this header, then path_length bytes
 * of the changed path beneath the mount's share, with no terminator, padded
 * to 8 bytes. `length` is the whole record's. The path is in the mount's own
 * form of the names (DARWIN_UML_HFS_MOUNT_ESCAPE_NAMES), and a change of a
 * directory's entries names the directory. DARWIN_UML_HFS_EVENT_ALL, with
 * an empty path, says that anything in the share may have changed: the host
 * lost track of which paths did. */
struct darwin_uml_hfs_event {
	int32_t share;
	uint16_t length;
	uint16_t path_length;
	uint32_t flags;
	uint32_t reserved;
};

#define DARWIN_UML_HFS_EVENT_ALL 0x1u

#ifdef __cplusplus
extern "C" {
#endif

/* Mounts the share tagged `tag` and returns the mount's identifier, which
 * every other call takes as `share`. `flags` gives DARWIN_UML_HFS_MOUNT_* on
 * the way in and receives DARWIN_UML_HFS_SHARE_* on the way out. */
int darwin_uml_hfs_mount(const char *tag, uint32_t *flags);
int darwin_uml_hfs_unmount(int share);
int darwin_uml_hfs_statfs(int share, struct darwin_uml_hfs_volume *statfs);
int darwin_uml_hfs_getattr(int share, const char *path,
			   struct darwin_uml_hfs_attributes *attributes);
/* Creates a file of `mode`'s type, which must not exist. A symbolic link
 * holds `target`; a device keeps `rdev`. */
int darwin_uml_hfs_create(int share, const char *path, uint32_t mode,
			  uint32_t uid, uint32_t gid, uint32_t rdev,
			  const void *target, unsigned long target_length,
			  struct darwin_uml_hfs_attributes *attributes);
int darwin_uml_hfs_setattr(int share, const char *path,
			  const struct darwin_uml_hfs_change *change);
int darwin_uml_hfs_unlink(int share, const char *path, int directory);
int darwin_uml_hfs_link(int share, const char *existing, const char *path);
int darwin_uml_hfs_rename(int share, const char *from, const char *to,
			  unsigned int flags);

/* Opens a file's data for reading and writing (for reading alone on a
 * read-only share) and returns its handle, which outlives renames and an
 * unlink of the file. */
int darwin_uml_hfs_open(int share, const char *path);
int darwin_uml_hfs_close(int file);
long darwin_uml_hfs_read(int file, void *buffer, unsigned long length,
			 uint64_t offset);
long darwin_uml_hfs_write(int file, const void *buffer, unsigned long length,
			  uint64_t offset);
int darwin_uml_hfs_truncate(int file, uint64_t size);
int darwin_uml_hfs_sync(int file);
int darwin_uml_hfs_allocate(int file, unsigned int mode, uint64_t offset,
			    uint64_t length);
/* Puts the file's pages from `offset` in guest RAM at `address`, in place of
 * what is there, shared and read-only; what lies past the file's end in its last
 * page reads as zeros. With DARWIN_UML_HFS_MAP_KEEP they become a copy, at no
 * moment different from the file as it is now, which nothing done to the file
 * afterwards changes. A negative `file` leaves the range without access. Address,
 * length and offset are whole host pages. */
int darwin_uml_hfs_map(int file, void *address, unsigned long length,
		       uint64_t offset, unsigned int flags);
/* Whether the host has the file's `length` bytes from `offset` in memory, which
 * are mapped at `address`: 1, or 0 when to touch them would wait for the disk.
 * Does not wait itself. */
int darwin_uml_hfs_resident(int file, const void *address, unsigned long length,
			    uint64_t offset);
/* Reads the bytes into the host's memory alone and returns how many there are. */
long darwin_uml_hfs_load(int file, unsigned long length, uint64_t offset);
/* Asks the host to begin reading them, and does not wait until it has. */
int darwin_uml_hfs_advise(int file, unsigned long length, uint64_t offset);
/* The attributes of the file a handle has open, wherever it now is. */
int darwin_uml_hfs_fgetattr(int file,
			    struct darwin_uml_hfs_attributes *attributes);

/* Takes a snapshot of a directory's entries and returns its handle. */
int darwin_uml_hfs_opendir(int share, const char *path);
/* Packs entries from `position` into `buffer` and returns the bytes packed,
 * 0 at the end. */
long darwin_uml_hfs_readdir(int directory, uint64_t position, void *buffer,
			    unsigned long capacity);
int darwin_uml_hfs_closedir(int directory);

/* The guest's extended attributes, by their full Linux names. getxattr and
 * listxattr return the size needed when `size` is 0. */
long darwin_uml_hfs_getxattr(int share, const char *path, const char *name,
			     void *value, unsigned long size);
int darwin_uml_hfs_setxattr(int share, const char *path, const char *name,
			    const void *value, unsigned long size,
			    unsigned int flags);
long darwin_uml_hfs_listxattr(int share, const char *path, char *list,
			      unsigned long size);
int darwin_uml_hfs_removexattr(int share, const char *path, const char *name);

/* The notification descriptor, readable while events of the coherent mounts
 * wait, or a negated errno when the run shares no directory. */
int darwin_uml_hfs_irq_fd(void);
/* Moves the waiting events that fit into `buffer` and returns the bytes
 * packed, 0 when none waits; one event never takes more than
 * DARWIN_UML_HFS_PATH_MAX plus its header. With no buffer it moves none and
 * makes the descriptor unreadable until another event arrives. Events of one
 * path are merged, and an event says only that the path is worth asking
 * about again. */
long darwin_uml_hfs_events(void *buffer, unsigned long capacity);

#ifdef __cplusplus
}
#endif

#endif
