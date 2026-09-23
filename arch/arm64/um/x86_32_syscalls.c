// SPDX-License-Identifier: GPL-2.0

#include <linux/cache.h>
#include <linux/compat.h>
#include <linux/cred.h>
#include <linux/linkage.h>
#include <linux/fs.h>
#include <linux/highuid.h>
#include <linux/kdev_t.h>
#include <linux/mm.h>
#include <linux/sched.h>
#include <linux/sched/task.h>
#include <linux/stat.h>
#include <linux/string.h>
#include <linux/sys.h>
#include <linux/syscalls.h>
#include <linux/uaccess.h>
#include <asm/syscall.h>
#include <asm/unistd.h>
#include "x86_32.h"
#include "x86_syscall_abi.h"

/*
 * The i386 TLS entries of an x86-64 kernel's GDT: entries 12 to 14,
 * selectors 0x63, 0x6b and 0x73, as GDT_ENTRY_TLS_MIN places them.  Each
 * installed descriptor keeps its entry number, which is how the host finds
 * the entry a selector names.
 */
enum {
	UML_X86_32_TLS_MIN = 12,
	UML_X86_32_TLS_ENTRIES = 3,
};

struct uml_x86_32_user_desc {
	u32 entry_number;
	u32 base_addr;
	u32 limit;
	u32 seg_32bit : 1;
	u32 contents : 2;
	u32 read_exec_only : 1;
	u32 limit_in_pages : 1;
	u32 seg_not_present : 1;
	u32 useable : 1;
	u32 reserved : 25;
};

/* The guest registers carry one descriptor per compat_tls pair. */
static_assert(sizeof(struct uml_x86_32_user_desc) ==
	sizeof(((struct uml_pt_regs *)0)->compat_tls[0]));
static_assert(ARRAY_SIZE(((struct uml_pt_regs *)0)->compat_tls) ==
	UML_X86_32_TLS_ENTRIES);

static struct uml_x86_32_user_desc *
uml_x86_32_tls_slot(struct uml_pt_regs *guest, unsigned int index)
{
	return (void *)&guest->compat_tls[index][0];
}

static bool uml_x86_32_tls_zero(const struct uml_x86_32_user_desc *info)
{
	return info->base_addr == 0 && info->limit == 0 &&
		info->contents == 0 && info->read_exec_only == 0 &&
		info->seg_32bit == 0 && info->limit_in_pages == 0 &&
		info->seg_not_present == 0 && info->useable == 0;
}

static bool uml_x86_32_tls_empty(const struct uml_x86_32_user_desc *info)
{
	return info->base_addr == 0 && info->limit == 0 &&
		info->contents == 0 && info->read_exec_only == 1 &&
		info->seg_32bit == 0 && info->limit_in_pages == 0 &&
		info->seg_not_present == 1 && info->useable == 0;
}

static bool uml_x86_32_tls_valid(const struct uml_x86_32_user_desc *info)
{
	if (uml_x86_32_tls_zero(info) || uml_x86_32_tls_empty(info))
		return true;
	return info->seg_32bit && info->contents <= 1 &&
		!info->seg_not_present;
}

static int
uml_x86_32_install_tls(struct task_struct *task,
		       struct uml_x86_32_user_desc *info)
{
	struct uml_pt_regs *guest = &task->thread.regs.regs;
	unsigned int index = info->entry_number;
	unsigned int selector;
	unsigned long base;
	bool empty;

	if (index < UML_X86_32_TLS_MIN ||
	    index >= UML_X86_32_TLS_MIN + UML_X86_32_TLS_ENTRIES)
		return -EINVAL;

	info->reserved = 0;
	empty = uml_x86_32_tls_zero(info) || uml_x86_32_tls_empty(info);
	if (empty)
		memset(uml_x86_32_tls_slot(guest, index - UML_X86_32_TLS_MIN),
		       0, sizeof(*info));
	else
		*uml_x86_32_tls_slot(guest, index - UML_X86_32_TLS_MIN) = *info;

	selector = (index << 3) | 3;
	base = empty ? 0 : info->base_addr;
	if (upt_x86_64_segment_selector(guest, 4) == selector)
		UPT_X86_64_FS_BASE(guest) = base;
	if (upt_x86_64_segment_selector(guest, 5) == selector)
		UPT_X86_64_GS_BASE(guest) = base;
	return 0;
}

/* PTRACE_GET_THREAD_AREA and PTRACE_SET_THREAD_AREA name the entry by
 * their address argument; Linux reads a descriptor's own entry number only
 * when that is -1.
 */
int ptrace_get_thread_area(struct task_struct *child, int index,
			   void __user *address)
{
	struct uml_x86_32_user_desc info;

	if (index < UML_X86_32_TLS_MIN ||
	    index >= UML_X86_32_TLS_MIN + UML_X86_32_TLS_ENTRIES)
		return -EINVAL;
	info = *uml_x86_32_tls_slot(&child->thread.regs.regs,
				    index - UML_X86_32_TLS_MIN);
	info.entry_number = index;
	return copy_to_user(address, &info, sizeof(info)) ? -EFAULT : 0;
}

int ptrace_set_thread_area(struct task_struct *child, int index,
			   void __user *address)
{
	struct uml_x86_32_user_desc info;

	if (copy_from_user(&info, address, sizeof(info)))
		return -EFAULT;
	if (!uml_x86_32_tls_valid(&info))
		return -EINVAL;
	if (index != -1)
		info.entry_number = index;
	return uml_x86_32_install_tls(child, &info);
}

int uml_x86_32_set_task_tls(struct task_struct *task,
			    unsigned long descriptor_address)
{
	struct uml_x86_32_user_desc __user *user_desc =
		(void __user *)descriptor_address;
	struct uml_x86_32_user_desc info;

	if (copy_from_user(&info, user_desc, sizeof(info)))
		return -EFAULT;
	if (!uml_x86_32_tls_valid(&info))
		return -EINVAL;

	/* clone(2) must name an existing TLS slot; it never allocates one. */
	if (info.entry_number == (u32)-1)
		return -EINVAL;
	return uml_x86_32_install_tls(task, &info);
}

asmlinkage long
uml_x86_32_set_thread_area(unsigned long descriptor_address,
			   unsigned long unused1, unsigned long unused2,
			   unsigned long unused3, unsigned long unused4,
			   unsigned long unused5)
{
	struct uml_x86_32_user_desc __user *user_desc =
		(void __user *)descriptor_address;
	struct uml_x86_32_user_desc info;
	struct uml_pt_regs *guest = &current->thread.regs.regs;
	unsigned int index;

	(void)unused1;
	(void)unused2;
	(void)unused3;
	(void)unused4;
	(void)unused5;
	if (copy_from_user(&info, user_desc, sizeof(info)))
		return -EFAULT;
	if (!uml_x86_32_tls_valid(&info))
		return -EINVAL;

	index = info.entry_number;
	if (index == (u32)-1) {
		for (index = 0; index < UML_X86_32_TLS_ENTRIES; ++index) {
			if (guest->compat_tls[index][0] == 0 &&
			    guest->compat_tls[index][1] == 0)
				break;
		}
		if (index == UML_X86_32_TLS_ENTRIES)
			return -ESRCH;
		index += UML_X86_32_TLS_MIN;
		if (put_user(index, &user_desc->entry_number))
			return -EFAULT;
	}
	info.entry_number = index;
	return uml_x86_32_install_tls(current, &info);
}

asmlinkage long
uml_x86_32_openat(unsigned long dfd, unsigned long filename,
		  unsigned long x86_flags, unsigned long mode,
		  unsigned long unused4, unsigned long unused5)
{
	int flags = uml_x86_to_native_open_flags((u32)x86_flags);

	(void)unused4;
	(void)unused5;
	return do_sys_open((int)dfd, (const char __user *)filename, flags,
			   (umode_t)mode);
}

asmlinkage long
uml_x86_32_open(unsigned long filename, unsigned long x86_flags,
		unsigned long mode, unsigned long unused3,
		unsigned long unused4, unsigned long unused5)
{
	(void)unused3;
	(void)unused4;
	(void)unused5;
	return uml_x86_32_openat(AT_FDCWD, filename, x86_flags, mode, 0, 0);
}

struct uml_x86_32_mmap_args {
	u32 address;
	u32 length;
	u32 protection;
	u32 flags;
	u32 fd;
	u32 offset;
};

asmlinkage long
uml_x86_32_mmap(unsigned long args_address, unsigned long unused1,
		unsigned long unused2, unsigned long unused3,
		unsigned long unused4, unsigned long unused5)
{
	struct uml_x86_32_mmap_args args;

	(void)unused1;
	(void)unused2;
	(void)unused3;
	(void)unused4;
	(void)unused5;
	if (copy_from_user(&args, (const void __user *)args_address,
			   sizeof(args)))
		return -EFAULT;
	if (args.offset & ~PAGE_MASK)
		return -EINVAL;
	return ksys_mmap_pgoff(args.address, args.length, args.protection,
		args.flags, args.fd, args.offset >> PAGE_SHIFT);
}

asmlinkage long
uml_x86_32_clone(unsigned long clone_flags, unsigned long stack,
		 unsigned long parent_tid, unsigned long tls,
		 unsigned long child_tid, unsigned long unused5)
{
	struct kernel_clone_args args = {
		.flags = clone_flags & ~CSIGNAL,
		.pidfd = (int __user *)parent_tid,
		.child_tid = (int __user *)child_tid,
		.parent_tid = (int __user *)parent_tid,
		.exit_signal = clone_flags & CSIGNAL,
		.stack = stack,
		.tls = tls,
	};

	(void)unused5;
	return kernel_clone(&args);
}

static u64 uml_x86_32_join_u64(unsigned long low, unsigned long high)
{
	return ((u64)(u32)high << 32) | (u32)low;
}

asmlinkage long
uml_x86_32_truncate64(unsigned long filename, unsigned long offset_low,
		     unsigned long offset_high, unsigned long unused3,
		     unsigned long unused4, unsigned long unused5)
{
	(void)unused3;
	(void)unused4;
	(void)unused5;
	return ksys_truncate((const char __user *)filename,
		uml_x86_32_join_u64(offset_low, offset_high));
}

asmlinkage long
uml_x86_32_ftruncate64(unsigned long fd, unsigned long offset_low,
		      unsigned long offset_high, unsigned long unused3,
		      unsigned long unused4, unsigned long unused5)
{
	(void)unused3;
	(void)unused4;
	(void)unused5;
	return ksys_ftruncate(fd,
		uml_x86_32_join_u64(offset_low, offset_high));
}

asmlinkage long
uml_x86_32_pread64(unsigned long fd, unsigned long buffer,
		   unsigned long count, unsigned long offset_low,
		   unsigned long offset_high, unsigned long unused5)
{
	(void)unused5;
	return ksys_pread64(fd, (char __user *)buffer, (u32)count,
		uml_x86_32_join_u64(offset_low, offset_high));
}

asmlinkage long
uml_x86_32_pwrite64(unsigned long fd, unsigned long buffer,
		    unsigned long count, unsigned long offset_low,
		    unsigned long offset_high, unsigned long unused5)
{
	(void)unused5;
	return ksys_pwrite64(fd, (const char __user *)buffer, (u32)count,
		uml_x86_32_join_u64(offset_low, offset_high));
}

asmlinkage long
uml_x86_32_readahead(unsigned long fd, unsigned long offset_low,
		     unsigned long offset_high, unsigned long count,
		     unsigned long unused4, unsigned long unused5)
{
	(void)unused4;
	(void)unused5;
	return ksys_readahead(fd,
		uml_x86_32_join_u64(offset_low, offset_high), (u32)count);
}

asmlinkage long
uml_x86_32_fadvise64(unsigned long fd, unsigned long offset_low,
		    unsigned long offset_high, unsigned long length,
		    unsigned long advice, unsigned long unused5)
{
	(void)unused5;
	return ksys_fadvise64_64(fd,
		uml_x86_32_join_u64(offset_low, offset_high), (u32)length,
		(int)advice);
}

asmlinkage long
uml_x86_32_fadvise64_64(unsigned long fd, unsigned long offset_low,
		       unsigned long offset_high, unsigned long length_low,
		       unsigned long length_high, unsigned long advice)
{
	return ksys_fadvise64_64(fd,
		uml_x86_32_join_u64(offset_low, offset_high),
		uml_x86_32_join_u64(length_low, length_high), (int)advice);
}

asmlinkage long
uml_x86_32_sync_file_range(unsigned long fd, unsigned long offset_low,
			   unsigned long offset_high, unsigned long length_low,
			   unsigned long length_high, unsigned long flags)
{
	return ksys_sync_file_range(fd,
		uml_x86_32_join_u64(offset_low, offset_high),
		uml_x86_32_join_u64(length_low, length_high), flags);
}

asmlinkage long
uml_x86_32_fallocate(unsigned long fd, unsigned long mode,
		     unsigned long offset_low, unsigned long offset_high,
		     unsigned long length_low, unsigned long length_high)
{
	return ksys_fallocate(fd, mode,
		uml_x86_32_join_u64(offset_low, offset_high),
		uml_x86_32_join_u64(length_low, length_high));
}

struct uml_x86_32_old_stat {
	u16 dev;
	u16 ino;
	u16 mode;
	u16 nlink;
	u16 uid;
	u16 gid;
	u16 rdev;
	u32 size;
	u32 atime;
	u32 mtime;
	u32 ctime;
};

static_assert(sizeof(struct uml_x86_32_old_stat) == 32);

static long uml_x86_32_copy_old_stat(const struct kstat *stat,
				     unsigned long destination)
{
	struct uml_x86_32_old_stat result = {
		.dev = old_encode_dev(stat->dev),
		.ino = stat->ino,
		.mode = stat->mode,
		.nlink = stat->nlink,
		.rdev = old_encode_dev(stat->rdev),
		.size = stat->size,
		.atime = stat->atime.tv_sec,
		.mtime = stat->mtime.tv_sec,
		.ctime = stat->ctime.tv_sec,
	};

	if (result.ino != stat->ino || result.nlink != stat->nlink ||
	    (u64)stat->size > U32_MAX)
		return -EOVERFLOW;
	SET_UID(result.uid, from_kuid_munged(current_user_ns(), stat->uid));
	SET_GID(result.gid, from_kgid_munged(current_user_ns(), stat->gid));
	return copy_to_user((void __user *)destination, &result,
			    sizeof(result)) ? -EFAULT : 0;
}

static long uml_x86_32_old_stat_call(unsigned long arg1,
				     unsigned long destination, bool follow)
{
	struct kstat stat;
	long error;

	if (follow)
		error = vfs_stat((const char __user *)arg1, &stat);
	else
		error = vfs_lstat((const char __user *)arg1, &stat);
	if (error)
		return error;
	return uml_x86_32_copy_old_stat(&stat, destination);
}

asmlinkage long
uml_x86_32_old_stat(unsigned long filename, unsigned long destination,
		    unsigned long unused2, unsigned long unused3,
		    unsigned long unused4, unsigned long unused5)
{
	(void)unused2;
	(void)unused3;
	(void)unused4;
	(void)unused5;
	return uml_x86_32_old_stat_call(filename, destination, true);
}

asmlinkage long
uml_x86_32_old_lstat(unsigned long filename, unsigned long destination,
		     unsigned long unused2, unsigned long unused3,
		     unsigned long unused4, unsigned long unused5)
{
	(void)unused2;
	(void)unused3;
	(void)unused4;
	(void)unused5;
	return uml_x86_32_old_stat_call(filename, destination, false);
}

asmlinkage long
uml_x86_32_old_fstat(unsigned long fd, unsigned long destination,
		     unsigned long unused2, unsigned long unused3,
		     unsigned long unused4, unsigned long unused5)
{
	struct kstat stat;
	long error;

	(void)unused2;
	(void)unused3;
	(void)unused4;
	(void)unused5;
	error = vfs_fstat(fd, &stat);
	if (error)
		return error;
	return uml_x86_32_copy_old_stat(&stat, destination);
}

struct uml_x86_32_stat64 {
	u64 dev;
	u8 pad0[4];
	u32 broken_ino;
	u32 mode;
	u32 nlink;
	u32 uid;
	u32 gid;
	u64 rdev;
	u8 pad3[4];
	s64 size;
	u32 blksize;
	s64 blocks;
	u32 atime;
	u32 atime_nsec;
	u32 mtime;
	u32 mtime_nsec;
	u32 ctime;
	u32 ctime_nsec;
	u64 ino;
} __packed;

static_assert(sizeof(struct uml_x86_32_stat64) == 96);

static long uml_x86_32_copy_stat64(const struct kstat *stat,
				 unsigned long destination)
{
	struct uml_x86_32_stat64 result = {
		.dev = huge_encode_dev(stat->dev),
		.broken_ino = stat->ino,
		.mode = stat->mode,
		.nlink = stat->nlink,
		.uid = from_kuid_munged(current_user_ns(), stat->uid),
		.gid = from_kgid_munged(current_user_ns(), stat->gid),
		.rdev = huge_encode_dev(stat->rdev),
		.size = stat->size,
		.blksize = stat->blksize,
		.blocks = stat->blocks,
		.atime = stat->atime.tv_sec,
		.atime_nsec = stat->atime.tv_nsec,
		.mtime = stat->mtime.tv_sec,
		.mtime_nsec = stat->mtime.tv_nsec,
		.ctime = stat->ctime.tv_sec,
		.ctime_nsec = stat->ctime.tv_nsec,
		.ino = stat->ino,
	};

	return copy_to_user((void __user *)destination, &result,
			    sizeof(result)) ? -EFAULT : 0;
}

asmlinkage long
uml_x86_32_stat64(unsigned long filename, unsigned long destination,
		  unsigned long unused2, unsigned long unused3,
		  unsigned long unused4, unsigned long unused5)
{
	struct kstat stat;
	long error;

	(void)unused2;
	(void)unused3;
	(void)unused4;
	(void)unused5;
	error = vfs_stat((const char __user *)filename, &stat);
	return error ? error : uml_x86_32_copy_stat64(&stat, destination);
}

asmlinkage long
uml_x86_32_lstat64(unsigned long filename, unsigned long destination,
		   unsigned long unused2, unsigned long unused3,
		   unsigned long unused4, unsigned long unused5)
{
	struct kstat stat;
	long error;

	(void)unused2;
	(void)unused3;
	(void)unused4;
	(void)unused5;
	error = vfs_lstat((const char __user *)filename, &stat);
	return error ? error : uml_x86_32_copy_stat64(&stat, destination);
}

asmlinkage long
uml_x86_32_fstat64(unsigned long fd, unsigned long destination,
		   unsigned long unused2, unsigned long unused3,
		   unsigned long unused4, unsigned long unused5)
{
	struct kstat stat;
	long error;

	(void)unused2;
	(void)unused3;
	(void)unused4;
	(void)unused5;
	error = vfs_fstat(fd, &stat);
	return error ? error : uml_x86_32_copy_stat64(&stat, destination);
}

asmlinkage long
uml_x86_32_fstatat64(unsigned long dfd, unsigned long filename,
		     unsigned long destination, unsigned long flags,
		     unsigned long unused4, unsigned long unused5)
{
	struct kstat stat;
	long error;

	(void)unused4;
	(void)unused5;
	error = vfs_fstatat(dfd, (const char __user *)filename, &stat, flags);
	return error ? error : uml_x86_32_copy_stat64(&stat, destination);
}

asmlinkage long
uml_x86_32_get_thread_area(unsigned long descriptor_address,
			   unsigned long unused1, unsigned long unused2,
			   unsigned long unused3, unsigned long unused4,
			   unsigned long unused5)
{
	struct uml_x86_32_user_desc __user *user_desc =
		(void __user *)descriptor_address;
	struct uml_x86_32_user_desc info;
	struct uml_pt_regs *guest = &current->thread.regs.regs;
	u32 entry;

	(void)unused1;
	(void)unused2;
	(void)unused3;
	(void)unused4;
	(void)unused5;
	if (get_user(entry, &user_desc->entry_number))
		return -EFAULT;
	if (entry < UML_X86_32_TLS_MIN ||
	    entry >= UML_X86_32_TLS_MIN + UML_X86_32_TLS_ENTRIES)
		return -EINVAL;
	info = *uml_x86_32_tls_slot(guest, entry - UML_X86_32_TLS_MIN);
	info.entry_number = entry;
	return copy_to_user(user_desc, &info, sizeof(info)) ? -EFAULT : 0;
}
