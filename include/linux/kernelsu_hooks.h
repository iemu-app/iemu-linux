/* SPDX-License-Identifier: GPL-2.0 */
/*
 * The calls the kernel makes into KernelSU (drivers/kernelsu) when it uses
 * manual hooks. The driver's build checks that each call site exists.
 */
#ifndef _LINUX_KERNELSU_HOOKS_H
#define _LINUX_KERNELSU_HOOKS_H

#ifdef CONFIG_KSU_MANUAL_HOOK

#include <linux/compiler_types.h>
#include <linux/jump_label.h>
#include <linux/types.h>

struct filename;
struct stat;
struct stat64;

/*
 * On once KernelSU has started. Until then, and on a boot without it, every
 * call site costs this one branch.
 */
DECLARE_STATIC_KEY_FALSE(ksu_hooks_active);

static __always_inline bool ksu_hook_active(void)
{
	return static_branch_unlikely(&ksu_hooks_active);
}

/* fs/exec.c: su and ksud at exec, and the su session's descriptor after it. */
int ksu_handle_execveat(int *fd, struct filename **filename_ptr, void *argv,
			void *envp, int *flags);
int ksu_handle_post_execveat(int *fd, struct filename **filename_ptr,
			     void *argv, void *envp, int *flags, int *retval);

/* fs/open.c and fs/stat.c: su exists for the processes allowed root. */
int ksu_handle_faccessat(int *dfd, const char __user **filename_user,
			 int *mode, int *flags);
int ksu_handle_stat(int *dfd, const char __user **filename_user, int *flags);

/* fs/stat.c and fs/read_write.c: init reads KernelSU's part of init.rc. */
void ksu_handle_newfstat_ret(unsigned int *fd,
			     struct stat __user **statbuf_ptr);
void ksu_handle_fstat64_ret(unsigned long *fd,
			    struct stat64 __user **statbuf_ptr);
extern bool ksu_init_rc_hook;
int ksu_handle_sys_read(unsigned int fd, char __user **buf_ptr,
			size_t *count_ptr);

/* kernel/sys.c: zygote's children get root or the manager's descriptor. */
int ksu_handle_setresuid(uid_t ruid, uid_t euid, uid_t suid);

/* kernel/reboot.c: every supercall, before the CAP_SYS_BOOT check. */
int ksu_handle_sys_reboot(int magic1, int magic2, unsigned int cmd,
			  void __user **arg);

#endif /* CONFIG_KSU_MANUAL_HOOK */

#endif /* _LINUX_KERNELSU_HOOKS_H */
