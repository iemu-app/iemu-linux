// SPDX-License-Identifier: GPL-2.0

#include <linux/errno.h>
#include <linux/audit.h>
#include <linux/cred.h>
#include <linux/fcntl.h>
#include <linux/fs.h>
#include <linux/eventpoll.h>
#include <linux/ipc.h>
#include <linux/kdev_t.h>
#include <linux/loop.h>
#include <linux/prctl.h>
#include <linux/sched/signal.h>
#include <linux/sched/task.h>
#include <linux/sem.h>
#include <linux/syscalls.h>
#include <linux/timekeeping.h>
#include <linux/uaccess.h>
#include <linux/utsname.h>
#include <asm/ptrace.h>
#include <asm/syscall.h>
#include <asm/unistd.h>

struct uml_x86_64_epoll_event {
	__u32 events;
	__u64 data;
} __packed;

static_assert(sizeof(struct uml_x86_64_epoll_event) == 12);

#define UML_X86_64_O_DIRECT	00040000ULL
#define UML_X86_64_O_LARGEFILE	00100000ULL
#define UML_X86_64_O_DIRECTORY	00200000ULL
#define UML_X86_64_O_NOFOLLOW	00400000ULL
#define UML_X86_64_OPEN_ARCH_MASK	00740000ULL

static u64 uml_x86_64_to_native_open_flags(u64 x86_flags)
{
	u64 flags = x86_flags & ~UML_X86_64_OPEN_ARCH_MASK;

	if (x86_flags & UML_X86_64_O_DIRECT)
		flags |= O_DIRECT;
	if (x86_flags & UML_X86_64_O_LARGEFILE)
		flags |= O_LARGEFILE;
	if (x86_flags & UML_X86_64_O_DIRECTORY)
		flags |= O_DIRECTORY;
	if (x86_flags & UML_X86_64_O_NOFOLLOW)
		flags |= O_NOFOLLOW;
	return flags;
}

static u64 uml_native_to_x86_64_open_flags(u64 native_flags)
{
	u64 flags = native_flags & ~UML_X86_64_OPEN_ARCH_MASK;

	if (native_flags & O_DIRECT)
		flags |= UML_X86_64_O_DIRECT;
	if (native_flags & O_LARGEFILE)
		flags |= UML_X86_64_O_LARGEFILE;
	if (native_flags & O_DIRECTORY)
		flags |= UML_X86_64_O_DIRECTORY;
	if (native_flags & O_NOFOLLOW)
		flags |= UML_X86_64_O_NOFOLLOW;
	return flags;
}

unsigned int uml_x86_64_epoll_event_size(void)
{
	return sizeof(struct uml_x86_64_epoll_event);
}

struct epoll_event __user *
uml_x86_64_epoll_put_uevent(__poll_t revents, __u64 data,
			    struct epoll_event __user *uevent)
{
	struct uml_x86_64_epoll_event value = {
		.events = (__force __u32)revents,
		.data = data,
	};
	struct uml_x86_64_epoll_event __user *x86_event =
		(void __user *)uevent;

	if (copy_to_user(x86_event, &value, sizeof(value)))
		return NULL;
	return (struct epoll_event __user *)(x86_event + 1);
}

static long uml_x86_64_epoll_ctl(struct uml_pt_regs *regs)
{
#ifdef CONFIG_EPOLL
	struct uml_x86_64_epoll_event user_event;
	struct epoll_event event = { };
	int operation = UPT_SYSCALL_ARG2(regs);

	if (ep_op_has_event(operation)) {
		if (copy_from_user(&user_event,
				   (const void __user *)UPT_SYSCALL_ARG4(regs),
				   sizeof(user_event)))
			return -EFAULT;
		event.events = (__force __poll_t)user_event.events;
		event.data = user_event.data;
	}
	return do_epoll_ctl(UPT_SYSCALL_ARG1(regs), operation,
			    UPT_SYSCALL_ARG3(regs), &event, false);
#else
	return -ENOSYS;
#endif
}

struct uml_x86_64_stat {
	__u64 dev;
	__u64 ino;
	__u64 nlink;
	__u32 mode;
	__u32 uid;
	__u32 gid;
	__u32 pad0;
	__u64 rdev;
	__s64 size;
	__s64 blksize;
	__s64 blocks;
	__u64 atime;
	__u64 atime_nsec;
	__u64 mtime;
	__u64 mtime_nsec;
	__u64 ctime;
	__u64 ctime_nsec;
	__s64 unused[3];
};

static long uml_x86_64_copy_stat(const struct kstat *stat,
				 unsigned long destination)
{
	struct uml_x86_64_stat result = {
		.dev = new_encode_dev(stat->dev),
		.ino = stat->ino,
		.nlink = stat->nlink,
		.mode = stat->mode,
		.uid = from_kuid_munged(current_user_ns(), stat->uid),
		.gid = from_kgid_munged(current_user_ns(), stat->gid),
		.rdev = new_encode_dev(stat->rdev),
		.size = stat->size,
		.blksize = stat->blksize,
		.blocks = stat->blocks,
		.atime = stat->atime.tv_sec,
		.atime_nsec = stat->atime.tv_nsec,
		.mtime = stat->mtime.tv_sec,
		.mtime_nsec = stat->mtime.tv_nsec,
		.ctime = stat->ctime.tv_sec,
		.ctime_nsec = stat->ctime.tv_nsec,
	};

	static_assert(sizeof(result) == 144);
	return copy_to_user((void __user *)destination, &result, sizeof(result)) ?
		-EFAULT : 0;
}

static long uml_x86_64_stat_call(struct uml_pt_regs *regs, int syscall)
{
	struct kstat stat;
	long error;

	switch (syscall) {
	case 4:
		error = vfs_stat((const char __user *)UPT_SYSCALL_ARG1(regs),
				 &stat);
		break;
	case 5:
		error = vfs_fstat(UPT_SYSCALL_ARG1(regs), &stat);
		break;
	case 6:
		error = vfs_lstat((const char __user *)UPT_SYSCALL_ARG1(regs),
				  &stat);
		break;
	case 262:
		error = vfs_fstatat(UPT_SYSCALL_ARG1(regs),
				    (const char __user *)UPT_SYSCALL_ARG2(regs),
				    &stat, UPT_SYSCALL_ARG4(regs));
		break;
	default:
		return -ENOSYS;
	}
	if (error)
		return error;
	return uml_x86_64_copy_stat(&stat,
		syscall == 262 ? UPT_SYSCALL_ARG3(regs) :
		UPT_SYSCALL_ARG2(regs));
}

static long uml_x86_64_clone(struct uml_pt_regs *regs)
{
	unsigned long flags = UPT_SYSCALL_ARG1(regs);
	int __user *parent_tid =
		(int __user *)UPT_SYSCALL_ARG3(regs);
	struct kernel_clone_args args = {
		.flags = lower_32_bits(flags) & ~CSIGNAL,
		.pidfd = parent_tid,
		.child_tid = (int __user *)UPT_SYSCALL_ARG4(regs),
		.parent_tid = parent_tid,
		.exit_signal = lower_32_bits(flags) & CSIGNAL,
		.stack = UPT_SYSCALL_ARG2(regs),
		.tls = UPT_SYSCALL_ARG5(regs),
	};

	return kernel_clone(&args);
}

static long uml_x86_64_pause(void)
{
	while (!signal_pending(current)) {
		__set_current_state(TASK_INTERRUPTIBLE);
		schedule();
	}
	return -ERESTARTNOHAND;
}

static long uml_x86_64_openat(int dfd, const char __user *path,
			      unsigned long x86_flags, umode_t mode)
{
	int flags = uml_x86_64_to_native_open_flags((unsigned int)x86_flags);

	return sys_openat(dfd, path, flags, mode);
}

static long uml_x86_64_fcntl(struct uml_pt_regs *regs)
{
	unsigned int command = UPT_SYSCALL_ARG2(regs);
	unsigned long argument = UPT_SYSCALL_ARG3(regs);
	long result;

	if (command == F_SETFL)
		argument = uml_x86_64_to_native_open_flags((unsigned int)argument);
	result = sys_fcntl(UPT_SYSCALL_ARG1(regs), command, argument);
	if (command == F_GETFL && result >= 0)
		result = uml_native_to_x86_64_open_flags((unsigned int)result);
	return result;
}

static long uml_x86_64_openat2(struct uml_pt_regs *regs)
{
	struct open_how how;
	const void __user *user_how =
		(const void __user *)UPT_SYSCALL_ARG3(regs);
	size_t size = UPT_SYSCALL_ARG4(regs);
	int error;

	BUILD_BUG_ON(sizeof(struct open_how) < OPEN_HOW_SIZE_VER0);
	BUILD_BUG_ON(sizeof(struct open_how) != OPEN_HOW_SIZE_LATEST);
	if (unlikely(size < OPEN_HOW_SIZE_VER0))
		return -EINVAL;
	if (unlikely(size > PAGE_SIZE))
		return -E2BIG;
	error = copy_struct_from_user(&how, sizeof(how), user_how, size);
	if (error)
		return error;
	how.flags = uml_x86_64_to_native_open_flags(how.flags);
	audit_openat2_how(&how);
	if (!(how.flags & O_PATH) && force_o_largefile())
		how.flags |= O_LARGEFILE;
	return do_sys_openat2(UPT_SYSCALL_ARG1(regs),
		(const char __user *)UPT_SYSCALL_ARG2(regs), &how);
}

static long uml_x86_64_open_by_handle_at(struct uml_pt_regs *regs)
{
	unsigned int x86_flags = UPT_SYSCALL_ARG3(regs);
	int flags = uml_x86_64_to_native_open_flags(x86_flags);

	return sys_open_by_handle_at(UPT_SYSCALL_ARG1(regs),
		(struct file_handle __user *)UPT_SYSCALL_ARG2(regs), flags);
}

static long uml_x86_64_pipe2(struct uml_pt_regs *regs)
{
	unsigned int x86_flags = UPT_SYSCALL_ARG2(regs);
	int flags = uml_x86_64_to_native_open_flags(x86_flags);

	return sys_pipe2((int __user *)UPT_SYSCALL_ARG1(regs), flags);
}

static long uml_x86_64_fanotify_init(struct uml_pt_regs *regs)
{
	unsigned int x86_flags = UPT_SYSCALL_ARG2(regs);
	unsigned int flags = uml_x86_64_to_native_open_flags(x86_flags);

	return sys_fanotify_init(UPT_SYSCALL_ARG1(regs), flags);
}

static long uml_x86_64_mq_open(struct uml_pt_regs *regs)
{
	unsigned int x86_flags = UPT_SYSCALL_ARG2(regs);
	int flags = uml_x86_64_to_native_open_flags(x86_flags);

	return sys_mq_open((const char __user *)UPT_SYSCALL_ARG1(regs), flags,
		UPT_SYSCALL_ARG3(regs),
		(struct mq_attr __user *)UPT_SYSCALL_ARG4(regs));
}

/* x86-64's __kernel_old_dev_t is an unsigned long, so its legacy loop_info
 * is 168 bytes where the generic one the loop driver copies is 160. Both
 * requests rewrite the caller's buffer in place, which the larger x86 layout
 * always covers; LOOP_SET_STATUS restores the caller's bytes afterwards.
 */
struct uml_x86_64_loop_info {
	int lo_number;
	__u64 lo_device;
	__u64 lo_inode;
	__u64 lo_rdevice;
	int lo_offset;
	int lo_encrypt_type;
	int lo_encrypt_key_size;
	int lo_flags;
	char lo_name[LO_NAME_SIZE];
	unsigned char lo_encrypt_key[LO_KEY_SIZE];
	__u64 lo_init[2];
	char reserved[4];
};

static void uml_x86_64_loop_info_to_generic(
	const struct uml_x86_64_loop_info *x86, struct loop_info *generic)
{
	memset(generic, 0, sizeof(*generic));
	generic->lo_number = x86->lo_number;
	generic->lo_device = x86->lo_device;
	generic->lo_inode = x86->lo_inode;
	generic->lo_rdevice = x86->lo_rdevice;
	generic->lo_offset = x86->lo_offset;
	generic->lo_encrypt_type = x86->lo_encrypt_type;
	generic->lo_encrypt_key_size = x86->lo_encrypt_key_size;
	generic->lo_flags = x86->lo_flags;
	memcpy(generic->lo_name, x86->lo_name, sizeof(generic->lo_name));
	memcpy(generic->lo_encrypt_key, x86->lo_encrypt_key,
	       sizeof(generic->lo_encrypt_key));
	generic->lo_init[0] = x86->lo_init[0];
	generic->lo_init[1] = x86->lo_init[1];
	memcpy(generic->reserved, x86->reserved, sizeof(generic->reserved));
}

static void uml_x86_64_loop_info_from_generic(
	const struct loop_info *generic, struct uml_x86_64_loop_info *x86)
{
	memset(x86, 0, sizeof(*x86));
	x86->lo_number = generic->lo_number;
	x86->lo_device = generic->lo_device;
	x86->lo_inode = generic->lo_inode;
	x86->lo_rdevice = generic->lo_rdevice;
	x86->lo_offset = generic->lo_offset;
	x86->lo_encrypt_type = generic->lo_encrypt_type;
	x86->lo_encrypt_key_size = generic->lo_encrypt_key_size;
	x86->lo_flags = generic->lo_flags;
	memcpy(x86->lo_name, generic->lo_name, sizeof(x86->lo_name));
	memcpy(x86->lo_encrypt_key, generic->lo_encrypt_key,
	       sizeof(x86->lo_encrypt_key));
	x86->lo_init[0] = generic->lo_init[0];
	x86->lo_init[1] = generic->lo_init[1];
	memcpy(x86->reserved, generic->reserved, sizeof(x86->reserved));
}

static long uml_x86_64_loop_status(unsigned int fd, unsigned int command,
				   unsigned long address)
{
	void __user *user = (void __user *)address;
	struct uml_x86_64_loop_info x86;
	struct loop_info generic;
	long ret;

	static_assert(sizeof(x86) == 168);
	static_assert(sizeof(generic) < sizeof(x86));
	if (command == LOOP_GET_STATUS) {
		ret = sys_ioctl(fd, command, address);
		if (ret < 0)
			return ret;
		if (copy_from_user(&generic, user, sizeof(generic)))
			return -EFAULT;
		uml_x86_64_loop_info_from_generic(&generic, &x86);
		return copy_to_user(user, &x86, sizeof(x86)) ? -EFAULT : ret;
	}
	if (copy_from_user(&x86, user, sizeof(x86)))
		return -EFAULT;
	uml_x86_64_loop_info_to_generic(&x86, &generic);
	if (copy_to_user(user, &generic, sizeof(generic)))
		return -EFAULT;
	ret = sys_ioctl(fd, command, address);
	if (copy_to_user(user, &x86, sizeof(x86)))
		return -EFAULT;
	return ret;
}

/* x86-64 keeps the i386 semid64_ds padding words; the generic layout that
 * sys_semctl writes has none, so sem_nsems lands two words early.
 */
struct uml_x86_64_semid64_ds {
	struct ipc64_perm sem_perm;
	__s64 sem_otime;
	__u64 unused1;
	__s64 sem_ctime;
	__u64 unused2;
	__u64 sem_nsems;
	__u64 unused3;
	__u64 unused4;
};

static long uml_x86_64_semctl(struct uml_pt_regs *regs)
{
	unsigned long address = UPT_SYSCALL_ARG4(regs);
	struct uml_x86_64_semid64_ds result = { };
	struct semid64_ds generic;
	long ret;

	static_assert(sizeof(result) == 104);
	static_assert(sizeof(generic) < sizeof(result));
	ret = sys_semctl(UPT_SYSCALL_ARG1(regs), UPT_SYSCALL_ARG2(regs),
			 UPT_SYSCALL_ARG3(regs), address);
	if (ret < 0)
		return ret;
	switch (UPT_SYSCALL_ARG3(regs) & ~IPC_64) {
	case IPC_STAT:
	case SEM_STAT:
	case SEM_STAT_ANY:
		break;
	default:
		return ret;
	}
	if (copy_from_user(&generic, (void __user *)address, sizeof(generic)))
		return -EFAULT;
	result.sem_perm = generic.sem_perm;
	result.sem_otime = generic.sem_otime;
	result.sem_ctime = generic.sem_ctime;
	result.sem_nsems = generic.sem_nsems;
	return copy_to_user((void __user *)address, &result, sizeof(result)) ?
		-EFAULT : ret;
}

static long uml_x86_64_time(__kernel_old_time_t __user *tloc)
{
	__kernel_old_time_t seconds =
		(__kernel_old_time_t)ktime_get_real_seconds();

	if (tloc && put_user(seconds, tloc))
		return -EFAULT;
	force_successful_syscall_return();
	return seconds;
}

int uml_x86_64_special_syscall(struct uml_pt_regs *regs, long *result)
{
	unsigned long arg1 = UPT_SYSCALL_ARG1(regs);
	unsigned long arg2 = UPT_SYSCALL_ARG2(regs);
	unsigned long arg3 = UPT_SYSCALL_ARG3(regs);
	unsigned long arg4 = UPT_SYSCALL_ARG4(regs);
	const char __user *path1 =
		(const char __user *)arg1;
	const char __user *path2 =
		(const char __user *)arg2;

	switch (UPT_SYSCALL_NR(regs)) {
	case 2:
		*result = uml_x86_64_openat(AT_FDCWD, path1, arg2, arg3);
		break;
	case 4:
	case 5:
	case 6:
	case 262:
		*result = uml_x86_64_stat_call(regs, UPT_SYSCALL_NR(regs));
		break;
	case 7:
		*result = sys_poll((struct pollfd __user *)UPT_SYSCALL_ARG1(regs),
				   UPT_SYSCALL_ARG2(regs),
				   UPT_SYSCALL_ARG3(regs));
		break;
	case 16:
		if (arg2 != LOOP_SET_STATUS && arg2 != LOOP_GET_STATUS)
			return 0;
		*result = uml_x86_64_loop_status(arg1, arg2, arg3);
		break;
	case 21:
		*result = sys_faccessat(AT_FDCWD,
					(const char __user *)UPT_SYSCALL_ARG1(regs),
					UPT_SYSCALL_ARG2(regs));
		break;
	case 22:
		*result = sys_pipe2((int __user *)UPT_SYSCALL_ARG1(regs), 0);
		break;
	case 23:
		*result = sys_select(UPT_SYSCALL_ARG1(regs),
				     (fd_set __user *)UPT_SYSCALL_ARG2(regs),
				     (fd_set __user *)UPT_SYSCALL_ARG3(regs),
				     (fd_set __user *)UPT_SYSCALL_ARG4(regs),
				     (struct __kernel_old_timeval __user *)
					UPT_SYSCALL_ARG5(regs));
		break;
	case 33:
		*result = sys_dup2(UPT_SYSCALL_ARG1(regs),
				   UPT_SYSCALL_ARG2(regs));
		break;
	case 34:
		*result = uml_x86_64_pause();
		break;
	case 37:
		*result = sys_alarm(UPT_SYSCALL_ARG1(regs));
		break;
	case 56:
		*result = uml_x86_64_clone(regs);
		break;
	case 57:
	{
		struct kernel_clone_args args = { .exit_signal = SIGCHLD };

		*result = kernel_clone(&args);
		break;
	}
	case 58:
	{
		struct kernel_clone_args args = {
			.flags = CLONE_VFORK | CLONE_VM,
			.exit_signal = SIGCHLD,
		};

		*result = kernel_clone(&args);
		break;
	}
	case 66:
		*result = uml_x86_64_semctl(regs);
		break;
	case 72:
		*result = uml_x86_64_fcntl(regs);
		break;
	case 78:
		*result = sys_getdents(arg1, (struct linux_dirent __user *)arg2, arg3);
		break;
	case 82:
		*result = sys_rename(path1, path2);
		break;
	case 83:
		*result = sys_mkdir(path1, UPT_SYSCALL_ARG2(regs));
		break;
	case 84:
		*result = sys_rmdir(path1);
		break;
	case 85:
		*result = sys_creat(path1, UPT_SYSCALL_ARG2(regs));
		break;
	case 86:
		*result = sys_link(path1, path2);
		break;
	case 87:
		*result = sys_unlink(path1);
		break;
	case 88:
		*result = sys_symlink(path1, path2);
		break;
	case 89:
		*result = sys_readlink(path1, (char __user *)arg2, arg3);
		break;
	case 90:
		*result = sys_chmod(path1, UPT_SYSCALL_ARG2(regs));
		break;
	case 91:
		*result = sys_fchmod(arg1, arg2);
		break;
	case 92:
		*result = sys_chown(path1, UPT_SYSCALL_ARG2(regs),
				    UPT_SYSCALL_ARG3(regs));
		break;
	case 93:
		*result = sys_fchown(arg1, arg2, arg3);
		break;
	case 94:
		*result = sys_lchown(path1, UPT_SYSCALL_ARG2(regs),
				     UPT_SYSCALL_ARG3(regs));
		break;
	case 111:
		*result = sys_getpgid(0);
		break;
	case 133:
		*result = sys_mknod(path1, arg2, arg3);
		break;
	case 201:
		*result = uml_x86_64_time((__kernel_old_time_t __user *)arg1);
		break;
	case 213:
		*result = sys_epoll_create(UPT_SYSCALL_ARG1(regs));
		break;
	case 232:
		*result = sys_epoll_wait(UPT_SYSCALL_ARG1(regs),
					 (struct epoll_event __user *)
						UPT_SYSCALL_ARG2(regs),
					 UPT_SYSCALL_ARG3(regs),
					 UPT_SYSCALL_ARG4(regs));
		break;
	case 233:
		*result = uml_x86_64_epoll_ctl(regs);
		break;
	case 240:
		*result = uml_x86_64_mq_open(regs);
		break;
	case 253:
		*result = sys_inotify_init();
		break;
	case 257:
		*result = uml_x86_64_openat(arg1, path2, arg3, arg4);
		break;
	case 282:
		*result = sys_signalfd(arg1, (sigset_t __user *)arg2, arg3);
		break;
	case 284:
		*result = sys_eventfd(arg1);
		break;
	case 293:
		*result = uml_x86_64_pipe2(regs);
		break;
	case 300:
		*result = uml_x86_64_fanotify_init(regs);
		break;
	case 304:
		*result = uml_x86_64_open_by_handle_at(regs);
		break;
	case 437:
		*result = uml_x86_64_openat2(regs);
		break;
	default:
		return 0;
	}
	return 1;
}

/* Long-mode INT 0x80 enters the i386 syscall numbering and register ABI, but
 * does not turn the task into a 32-bit ELF personality.  Translate calls whose
 * pointed-to UAPI data is identical on i386 and arm64.  Calls with time32,
 * compat iovec, compat signal-frame, or split 64-bit arguments remain rejected
 * until they have an explicit adapter.
 */
int uml_x86_32_syscall_number(int syscall)
{
	switch (syscall) {
	case 1: return __NR_exit;
	case 3: return __NR_read;
	case 4: return __NR_write;
	case 6: return __NR_close;
	case 20: return __NR_getpid;
	case 21: return __NR_mount;
	case 36: return __NR_sync;
	case 37: return __NR_kill;
	case 41: return __NR_dup;
	case 45: return __NR_brk;
	case 57: return __NR_setpgid;
	case 60: return __NR_umask;
	case 61: return __NR_chroot;
	case 64: return __NR_getppid;
	case 66: return __NR_setsid;
	case 88: return __NR_reboot;
	case 91: return __NR_munmap;
	case 96: return __NR_getpriority;
	case 97: return __NR_setpriority;
	case 118: return __NR_fsync;
	case 122: return __NR_uname;
	case 125: return __NR_mprotect;
	case 132: return __NR_getpgid;
	case 133: return __NR_fchdir;
	case 143: return __NR_flock;
	case 144: return __NR_msync;
	case 147: return __NR_getsid;
	case 148: return __NR_fdatasync;
	case 158: return __NR_sched_yield;
	case 163: return __NR_mremap;
	case 172: return __NR_prctl;
	case 183: return __NR_getcwd;
	case 184: return __NR_capget;
	case 185: return __NR_capset;
	case 218: return __NR_mincore;
	case 219: return __NR_madvise;
	case 220: return __NR_getdents64;
	case 224: return __NR_gettid;
	case 238: return __NR_tkill;
	case 241: return __NR_sched_setaffinity;
	case 242: return __NR_sched_getaffinity;
	case 252: return __NR_exit_group;
	case 258: return __NR_set_tid_address;
	case 270: return __NR_tgkill;
	case 295: return __NR_openat;
	case 296: return __NR_mkdirat;
	case 297: return __NR_mknodat;
	case 298: return __NR_fchownat;
	case 301: return __NR_unlinkat;
	case 303: return __NR_linkat;
	case 304: return __NR_symlinkat;
	case 305: return __NR_readlinkat;
	case 306: return __NR_fchmodat;
	case 307: return __NR_faccessat;
	case 313: return __NR_splice;
	case 315: return __NR_tee;
	case 318: return __NR_getcpu;
	case 327: return __NR_signalfd4;
	case 328: return __NR_eventfd2;
	case 329: return __NR_epoll_create1;
	case 330: return __NR_dup3;
	case 331: return __NR_pipe2;
	case 332: return __NR_inotify_init1;
	case 340: return __NR_prlimit64;
	case 344: return __NR_syncfs;
	case 346: return __NR_setns;
	case 349: return __NR_kcmp;
	case 350: return __NR_finit_module;
	case 353: return __NR_renameat2;
	case 354: return __NR_seccomp;
	case 355: return __NR_getrandom;
	case 356: return __NR_memfd_create;
	case 359: return __NR_socket;
	case 360: return __NR_socketpair;
	case 361: return __NR_bind;
	case 362: return __NR_connect;
	case 363: return __NR_listen;
	case 364: return __NR_accept4;
	case 367: return __NR_getsockname;
	case 368: return __NR_getpeername;
	case 369: return __NR_sendto;
	case 371: return __NR_recvfrom;
	case 373: return __NR_shutdown;
	case 375: return __NR_membarrier;
	case 376: return __NR_mlock2;
	case 377: return __NR_copy_file_range;
	case 380: return __NR_pkey_mprotect;
	case 381: return __NR_pkey_alloc;
	case 382: return __NR_pkey_free;
	case 383: return __NR_statx;
	case 386: return __NR_rseq;
	case 403: return __NR_clock_gettime;
	case 406: return __NR_clock_getres;
	case 407: return __NR_clock_nanosleep;
	case 422: return __NR_futex;
	case 435: return __NR_clone3;
	case 437: return __NR_openat2;
	case 438: return __NR_pidfd_getfd;
	case 439: return __NR_faccessat2;
	case 441: return __NR_epoll_pwait2;
	default: return -1;
	}
}

#define UML_ARCH_SET_GS 0x1001
#define UML_ARCH_SET_FS 0x1002
#define UML_ARCH_GET_FS 0x1003
#define UML_ARCH_GET_GS 0x1004
#define UML_ARCH_GET_CPUID 0x1011
#define UML_ARCH_SET_CPUID 0x1012

long uml_x86_64_arch_prctl(struct uml_pt_regs *regs)
{
	unsigned long operation = UPT_SYSCALL_ARG1(regs);
	unsigned long address = UPT_SYSCALL_ARG2(regs);

	switch (operation) {
	case UML_ARCH_SET_FS:
		UPT_X86_64_FS_BASE(regs) = address;
		return 0;
	case UML_ARCH_SET_GS:
		UPT_X86_64_GS_BASE(regs) = address;
		return 0;
	case UML_ARCH_GET_FS:
		return put_user(UPT_X86_64_FS_BASE(regs),
			(unsigned long __user *)address) ? -EFAULT : 0;
	case UML_ARCH_GET_GS:
		return put_user(UPT_X86_64_GS_BASE(regs),
			(unsigned long __user *)address) ? -EFAULT : 0;
	/* The emulated CPU has no CPUID faulting, so CPUID always executes. */
	case UML_ARCH_GET_CPUID:
		return 1;
	case UML_ARCH_SET_CPUID:
		return -ENODEV;
	default:
		return -EINVAL;
	}
}

int uml_x86_64_get_tsc_mode(unsigned long address)
{
	int mode = current_pt_regs()->regs.svcr & UML_X86_64_TSC_SIGSEGV ?
		PR_TSC_SIGSEGV : PR_TSC_ENABLE;

	return put_user(mode, (int __user *)address);
}

int uml_x86_64_set_tsc_mode(unsigned int mode)
{
	struct uml_pt_regs *regs = &current_pt_regs()->regs;

	if (mode == PR_TSC_SIGSEGV)
		regs->svcr |= UML_X86_64_TSC_SIGSEGV;
	else if (mode == PR_TSC_ENABLE)
		regs->svcr &= ~UML_X86_64_TSC_SIGSEGV;
	else
		return -EINVAL;
	return 0;
}

long uml_x86_64_fixup_uname(struct uml_pt_regs *regs, long result)
{
	static const char machine[] = "x86_64";
	struct new_utsname __user *name;

	if (result)
		return result;
	name = (struct new_utsname __user *)UPT_SYSCALL_ARG1(regs);
	return copy_to_user(name->machine, machine, sizeof(machine)) ?
		-EFAULT : 0;
}
