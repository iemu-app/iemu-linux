/* SPDX-License-Identifier: GPL-2.0 */
#ifndef __UML_DARWIN_FILES_H
#define __UML_DARWIN_FILES_H

/*
 * The host-directory entries of the Darwin bridge, as kernel code declares
 * them.  kernel/common/abi/darwin_uml_files.h is the canonical form; the
 * layouts below must match it, which darwin_fs_kern.c checks.
 */
#define DARWIN_UML_HFS_PATH_MAX 4096
#define DARWIN_UML_HFS_SHARE_READ_ONLY 0x1u
#define DARWIN_UML_HFS_MOUNT_ESCAPE_NAMES 0x100u
#define DARWIN_UML_HFS_MOUNT_COHERENT 0x200u
#define DARWIN_UML_HFS_GUEST_METADATA 0x1u

struct darwin_uml_hfs_attributes {
	u64 inode;
	u64 size;
	u64 blocks;
	s64 atime_sec;
	s64 mtime_sec;
	s64 ctime_sec;
	s64 btime_sec;
	u32 atime_nsec;
	u32 mtime_nsec;
	u32 ctime_nsec;
	u32 btime_nsec;
	u32 mode;
	u32 uid;
	u32 gid;
	u32 rdev;
	u32 nlink;
	u32 flags;
};

#define DARWIN_UML_HFS_CHANGE_MODE 0x01u
#define DARWIN_UML_HFS_CHANGE_UID 0x02u
#define DARWIN_UML_HFS_CHANGE_GID 0x04u
#define DARWIN_UML_HFS_CHANGE_SIZE 0x08u
#define DARWIN_UML_HFS_CHANGE_ATIME 0x10u
#define DARWIN_UML_HFS_CHANGE_MTIME 0x20u

struct darwin_uml_hfs_change {
	u32 valid;
	u32 mode;
	u32 uid;
	u32 gid;
	u64 size;
	s64 atime_sec;
	s64 mtime_sec;
	u32 atime_nsec;
	u32 mtime_nsec;
};

struct darwin_uml_hfs_volume {
	u64 block_size;
	u64 blocks;
	u64 free;
	u64 available;
	u64 files;
	u64 free_files;
	u32 name_max;
	u32 reserved;
};

struct darwin_uml_hfs_dirent {
	u64 inode;
	u64 next;
	u16 length;
	u8 type;
	u8 name_length;
	u32 reserved;
};

#define DARWIN_UML_HFS_RENAME_NOREPLACE 0x1u
#define DARWIN_UML_HFS_RENAME_EXCHANGE 0x2u
#define DARWIN_UML_HFS_XATTR_CREATE 0x1u
#define DARWIN_UML_HFS_XATTR_REPLACE 0x2u
#define DARWIN_UML_HFS_ALLOCATE_KEEP_SIZE 0x1u
#define DARWIN_UML_HFS_ALLOCATE_PUNCH_HOLE 0x2u
#define DARWIN_UML_HFS_MAP_KEEP 0x1u
#define DARWIN_UML_HFS_EVENT_ALL 0x1u

struct darwin_uml_hfs_event {
	s32 share;
	u16 length;
	u16 path_length;
	u32 flags;
	u32 reserved;
};

int darwin_uml_hfs_mount(const char *tag, u32 *flags);
int darwin_uml_hfs_unmount(int share);
int darwin_uml_hfs_statfs(int share, struct darwin_uml_hfs_volume *statfs);
int darwin_uml_hfs_getattr(int share, const char *path,
			   struct darwin_uml_hfs_attributes *attributes);
int darwin_uml_hfs_create(int share, const char *path, u32 mode, u32 uid,
			  u32 gid, u32 rdev, const void *target,
			  unsigned long target_length,
			  struct darwin_uml_hfs_attributes *attributes);
int darwin_uml_hfs_setattr(int share, const char *path,
			   const struct darwin_uml_hfs_change *change);
int darwin_uml_hfs_unlink(int share, const char *path, int directory);
int darwin_uml_hfs_link(int share, const char *existing, const char *path);
int darwin_uml_hfs_rename(int share, const char *from, const char *to,
			  unsigned int flags);
int darwin_uml_hfs_open(int share, const char *path);
int darwin_uml_hfs_close(int file);
long darwin_uml_hfs_read(int file, void *buffer, unsigned long length,
			 u64 offset);
long darwin_uml_hfs_write(int file, const void *buffer, unsigned long length,
			  u64 offset);
int darwin_uml_hfs_truncate(int file, u64 size);
int darwin_uml_hfs_sync(int file);
int darwin_uml_hfs_allocate(int file, unsigned int mode, u64 offset,
			    u64 length);
int darwin_uml_hfs_fgetattr(int file,
			    struct darwin_uml_hfs_attributes *attributes);
int darwin_uml_hfs_opendir(int share, const char *path);
long darwin_uml_hfs_readdir(int directory, u64 position, void *buffer,
			    unsigned long capacity);
int darwin_uml_hfs_closedir(int directory);
long darwin_uml_hfs_getxattr(int share, const char *path, const char *name,
			     void *value, unsigned long size);
int darwin_uml_hfs_setxattr(int share, const char *path, const char *name,
			    const void *value, unsigned long size,
			    unsigned int flags);
long darwin_uml_hfs_listxattr(int share, const char *path, char *list,
			      unsigned long size);
int darwin_uml_hfs_removexattr(int share, const char *path, const char *name);
int darwin_uml_hfs_irq_fd(void);
long darwin_uml_hfs_events(void *buffer, unsigned long capacity);

#endif
