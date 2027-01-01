/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Copyright (C) 2015 Anton Ivanov (aivanov@{brocade.com,kot-begemot.co.uk})
 * Copyright (C) 2015 Thomas Meyer (thomas@m3y3r.de)
 * Copyright (C) 2002 - 2007 Jeff Dike (jdike@{addtoit,linux.intel}.com)
 */

#ifndef __OS_H__
#define __OS_H__

#include <irq_user.h>
#include <longjmp.h>
#include <mm_id.h>
/* This is to get size_t */
#ifndef __UM_HOST__
#include <linux/types.h>
#else
#include <sys/types.h>
#endif

#define CATCH_EINTR(expr) while ((errno = 0, ((expr) < 0)) && (errno == EINTR))

#define OS_TYPE_FILE 1
#define OS_TYPE_DIR 2
#define OS_TYPE_SYMLINK 3
#define OS_TYPE_CHARDEV 4
#define OS_TYPE_BLOCKDEV 5
#define OS_TYPE_FIFO 6
#define OS_TYPE_SOCK 7

/* os_access() flags */
#define OS_ACC_F_OK    0       /* Test for existence.  */
#define OS_ACC_X_OK    1       /* Test for execute permission.  */
#define OS_ACC_W_OK    2       /* Test for write permission.  */
#define OS_ACC_R_OK    4       /* Test for read permission.  */
#define OS_ACC_RW_OK   (OS_ACC_W_OK | OS_ACC_R_OK) /* Test for RW permission */

#ifdef CONFIG_64BIT
#define OS_LIB_PATH	"/usr/lib64/"
#else
#define OS_LIB_PATH	"/usr/lib/"
#endif

#define OS_SENDMSG_MAX_FDS 8

/*
 * types taken from stat_file() in hostfs_user.c
 * (if they are wrong here, they are wrong there...).
 */
struct uml_stat {
	int                ust_dev;        /* device */
	unsigned long long ust_ino;        /* inode */
	int                ust_mode;       /* protection */
	int                ust_nlink;      /* number of hard links */
	int                ust_uid;        /* user ID of owner */
	int                ust_gid;        /* group ID of owner */
	unsigned long long ust_size;       /* total size, in bytes */
	int                ust_blksize;    /* blocksize for filesystem I/O */
	unsigned long long ust_blocks;     /* number of blocks allocated */
	unsigned long      ust_atime;      /* time of last access */
	unsigned long      ust_mtime;      /* time of last modification */
	unsigned long      ust_ctime;      /* time of last change */
};

struct openflags {
	unsigned int r : 1;
	unsigned int w : 1;
	unsigned int s : 1;	/* O_SYNC */
	unsigned int c : 1;	/* O_CREAT */
	unsigned int t : 1;	/* O_TRUNC */
	unsigned int a : 1;	/* O_APPEND */
	unsigned int e : 1;	/* O_EXCL */
	unsigned int cl : 1;    /* FD_CLOEXEC */
};

#define OPENFLAGS() ((struct openflags) { .r = 0, .w = 0, .s = 0, .c = 0, \
					  .t = 0, .a = 0, .e = 0, .cl = 0 })

static inline struct openflags of_read(struct openflags flags)
{
	flags.r = 1;
	return flags;
}

static inline struct openflags of_write(struct openflags flags)
{
	flags.w = 1;
	return flags;
}

static inline struct openflags of_rdwr(struct openflags flags)
{
	return of_read(of_write(flags));
}

static inline struct openflags of_set_rw(struct openflags flags, int r, int w)
{
	flags.r = r;
	flags.w = w;
	return flags;
}

static inline struct openflags of_sync(struct openflags flags)
{
	flags.s = 1;
	return flags;
}

static inline struct openflags of_create(struct openflags flags)
{
	flags.c = 1;
	return flags;
}

static inline struct openflags of_trunc(struct openflags flags)
{
	flags.t = 1;
	return flags;
}

static inline struct openflags of_append(struct openflags flags)
{
	flags.a = 1;
	return flags;
}

static inline struct openflags of_excl(struct openflags flags)
{
	flags.e = 1;
	return flags;
}

static inline struct openflags of_cloexec(struct openflags flags)
{
	flags.cl = 1;
	return flags;
}

/* file.c */
extern int os_stat_file(const char *file_name, struct uml_stat *buf);
extern int os_stat_fd(const int fd, struct uml_stat *buf);
extern int os_access(const char *file, int mode);
extern int os_set_exec_close(int fd);
extern int os_ioctl_generic(int fd, unsigned int cmd, unsigned long arg);
extern int os_get_ifname(int fd, char *namebuf);
extern int os_mode_fd(int fd, int mode);

extern int os_seek_file(int fd, unsigned long long offset);
extern int os_open_file(const char *file, struct openflags flags, int mode);
extern int os_read_file(int fd, void *buf, int len);
extern int os_write_file(int fd, const void *buf, int count);
extern int os_error_is_would_block(int error);
extern int os_error_is_disconnect(int error);
extern int os_sync_file(int fd);
extern int os_file_size(const char *file, unsigned long long *size_out);
extern int os_pread_file(int fd, void *buf, int len, unsigned long long offset);
extern int os_pwrite_file(int fd, const void *buf, int count, unsigned long long offset);
/* One buffer of a vectored transfer, laid out as the host's struct iovec. */
struct os_iovec {
	void *base;
	unsigned long length;
};
extern int os_preadv_file(int fd, const struct os_iovec *vector, int count,
			  unsigned long long offset);
extern int os_pwritev_file(int fd, const struct os_iovec *vector, int count,
			   unsigned long long offset);
#ifdef UML_HOST_DARWIN
void *os_map_file_residency(int fd, unsigned long long size);
void os_unmap_file_residency(void *map, unsigned long long size);
int os_file_range_resident(const void *map, unsigned long long size,
			   unsigned long long offset, unsigned long length);
#endif
extern int os_file_modtime(const char *file, long long *modtime);
extern int os_pipe(int *fd, int stream, int close_on_exec);
extern int os_set_fd_async(int fd);
extern int os_clear_fd_async(int fd);
extern int os_set_fd_block(int fd, int blocking);
extern int os_accept_connection(int fd);
extern int os_create_unix_socket(const char *file, int len, int close_on_exec);
extern int os_shutdown_socket(int fd, int r, int w);
extern int os_dup_file(int fd);
extern void os_close_file(int fd);
ssize_t os_rcv_fd_msg(int fd, int *fds, unsigned int n_fds,
		      void *data, size_t data_len);
extern int os_connect_socket(const char *name);
extern int os_file_type(char *file);
extern int os_file_mode(const char *file, struct openflags *mode_out);
extern int os_lock_file(int fd, int excl);
extern void os_flush_stdout(void);
extern unsigned os_major(unsigned long long dev);
extern unsigned os_minor(unsigned long long dev);
extern unsigned long long os_makedev(unsigned major, unsigned minor);
extern int os_falloc_punch(int fd, unsigned long long offset, int count);
extern int os_falloc_zeroes(int fd, unsigned long long offset, int count);
extern int os_eventfd(unsigned int initval, int flags);
extern int os_sendmsg_fds(int fd, const void *buf, unsigned int len,
			  const int *fds, unsigned int fds_num);
int os_poll(unsigned int n, const int *fds);
void *os_mmap_rw_shared(int fd, size_t size);
void *os_mremap_rw_shared(void *old_addr, size_t old_size, size_t new_size);

/* start_up.c */
extern void os_early_checks(void);
extern void os_check_bugs(void);
extern void check_host_supports_tls(int *supports_tls, int *tls_min);
extern void get_host_cpu_features(
	void (*flags_helper_func)(char *line),
	void (*cache_helper_func)(char *line));
#ifdef UML_HOST_DARWIN
extern const char *os_guest_cpu_model_name(void);
#endif

#ifdef UML_HOST_DARWIN
/* drivers/rtc_user.c */
extern void uml_rtc_stop_alarm_thread(void);
#endif

/* mem.c */
extern int create_mem_file(unsigned long long len);
extern int os_map_image(void *address, const char *file, unsigned long length);
extern void os_image_used(int fd, unsigned long long offset,
			  unsigned long long length);
extern int os_image_unpacked(unsigned long long position, unsigned int chunk,
			     const void *data, unsigned int length);
extern int os_physmem_release(unsigned long long offset,
			      unsigned long long length);
extern int os_physmem_commit(unsigned long long offset,
			     unsigned long long length);

/* tlb.c */
extern void report_enomem(void);

/* process.c */
pid_t os_reap_child(void);
extern void os_alarm_process(int pid);
extern void os_kill_process(int pid, int reap_child);
extern void os_kill_ptraced_process(int pid, int reap_child);

extern int os_getpid(void);

extern void init_new_thread_signals(void);

extern int os_map_memory(void *virt, int fd, unsigned long long off,
			 unsigned long len, int r, int w, int x);
extern int os_protect_memory(void *addr, unsigned long len,
			     int r, int w, int x);
extern int os_unmap_memory(void *addr, int len);
extern int os_drop_memory(void *addr, int length);
extern int can_drop_memory(void);

void os_set_pdeathsig(void);
/* Names the calling host thread, for host tools and crash reports. */
void os_set_thread_name(const char *name);

int os_futex_wait(void *uaddr, unsigned int val);
int os_futex_wake(void *uaddr);

/* execvp.c */
extern int execvp_noalloc(char *buf, const char *file, char *const argv[]);
/* helper.c */
extern int run_helper(void (*pre_exec)(void *), void *pre_data, char **argv);
extern int run_helper_thread(int (*proc)(void *), void *arg,
			     unsigned int flags, unsigned long *stack_out);
extern int helper_wait(int pid);

struct os_helper_thread;
int os_run_helper_thread(struct os_helper_thread **td_out,
			 void *(*routine)(void *), void *arg);
void os_kill_helper_thread(struct os_helper_thread *td);
void os_fix_helper_thread_signals(void);

/* umid.c */
extern int umid_file_name(char *name, char *buf, int len);
extern int set_umid(char *name);
extern char *get_umid(void);

/* signal.c */
extern void timer_set_signal_handler(void);
extern void set_sigstack(void *sig_stack, int size);
extern void set_handler(int sig);
extern void send_sigio_to_self(void);
extern int change_sig(int signal, int on);
extern void block_signals(void);
extern void unblock_signals(void);
extern int um_get_signals(void);
extern int um_set_signals(int enable);
extern int um_set_signals_trace(int enable);
extern void deliver_alarm(void);
extern void register_pm_wake_signal(void);
extern void block_signals_hard(void);
extern void unblock_signals_hard(void);
extern void mark_sigio_pending(void);

/* util.c */
extern void stack_protections(unsigned long address);
#ifdef UML_HOST_DARWIN
extern int os_host_stack_bounds(unsigned long sp, unsigned long *low,
				unsigned long *high);
extern int darwin_uml_vm_activate(unsigned long generation);
extern int darwin_uml_vm_batch_begin(unsigned long generation);
extern int darwin_uml_vm_batch_end(void);
extern int darwin_uml_vm_walker_lock(unsigned long generation);
extern int darwin_uml_vm_walker_unlock(unsigned long generation);
extern int darwin_uml_vm_destroy(unsigned long generation);
extern int darwin_uml_vm_flush_generation(unsigned long generation);
extern int darwin_uml_vm_invalidate_code(unsigned long generation,
					 unsigned long address,
					 unsigned long length);
extern int darwin_uml_vm_invalidate_code_frame(unsigned long generation,
					       unsigned long address,
					       unsigned long length, int fd,
					       unsigned long long offset);
extern int darwin_uml_vm_invalidate_code_frames(int fd,
						unsigned long long offset,
						unsigned long long length);
extern int darwin_uml_vm_unmap_generation(unsigned long generation,
					  void *address,
					  unsigned long length);
extern int darwin_uml_vm_map_generation(unsigned long generation,
					void *address, int fd,
					unsigned long long offset,
					unsigned long length,
					int protection, int guest_code,
					int guest_writable);
extern int darwin_uml_vm_sync_from_backing(unsigned long address);
extern int darwin_uml_vm_sync_from_buffer(unsigned long address,
					  const void *buffer,
					  unsigned long length);
extern int darwin_uml_vm_discard_if_stale(unsigned long address, int fd,
					  unsigned long long offset);
#endif
extern int raw(int fd);
extern void setup_machinename(char *machine_out);
extern void setup_hostinfo(char *buf, int len);
extern ssize_t os_getrandom(void *buf, size_t len, unsigned int flags);
extern void os_dump_core(void) __attribute__ ((noreturn));
extern void um_early_printk(const char *s, unsigned int n);
extern void os_fix_helper_signals(void);
extern void os_info(const char *fmt, ...)
	__attribute__ ((format (printf, 1, 2)));
extern void os_warn(const char *fmt, ...)
	__attribute__ ((format (printf, 1, 2)));

/* time.c */
void os_idle_prepare(void);
extern void os_idle_sleep(void);
#ifdef UML_HOST_DARWIN
extern void darwin_enable_cooperative_timers(void);
extern void darwin_timer_enable_cooperative(void);
extern void darwin_timer_poll(struct uml_pt_regs *registers);
extern int darwin_timers_cooperative(void);
#endif
extern int os_timer_create(void);
extern int os_timer_set_interval(int cpu, unsigned long long nsecs);
extern int os_timer_one_shot(int cpu, unsigned long long nsecs);
extern void os_timer_disable(int cpu);
extern long long os_persistent_clock_emulation(void);
extern long long os_nsecs(void);

/* skas/mem.c */
int syscall_stub_flush(struct mm_id *mm_idp);
struct stub_syscall *syscall_stub_alloc(struct mm_id *mm_idp);
void syscall_stub_dump_error(struct mm_id *mm_idp);

int map(struct mm_id *mm_idp, unsigned long virt,
	unsigned long len, int prot, int phys_fd,
	unsigned long long offset);
int unmap(struct mm_id *mm_idp, unsigned long addr, unsigned long len);

/* skas/process.c */
extern int is_skas_winch(int pid, int fd, void *data);
extern int start_userspace(struct mm_id *mm_id);
extern void userspace(struct uml_pt_regs *regs);
extern void new_thread(void *stack, jmp_buf *buf, void (*handler)(void));
extern void switch_threads(jmp_buf *me, jmp_buf *you);
#ifdef UML_HOST_DARWIN
extern void switch_threads_dead(jmp_buf *me, jmp_buf *you, int me_dead);
#endif
extern int start_idle_thread(void *stack, jmp_buf *switch_buf);
extern void initial_thread_cb_skas(void (*proc)(void *),
				 void *arg);
extern void halt_skas(void);
extern void reboot_skas(void);
/*
 * How the guest ends, as the bridge's DARWIN_UML_SHUTDOWN_* kinds, which
 * kernel code cannot include; os-Darwin/skas/process.c checks the values.
 */
#define UML_SHUTDOWN_POWER_OFF	1
#define UML_SHUTDOWN_HALT	2
#define UML_SHUTDOWN_RESTART	3
#ifdef UML_HOST_DARWIN
extern void darwin_uml_guest_shutdown(int kind, const char *command);
#endif

/* irq.c */
extern int os_waiting_for_events_epoll(void);
extern void *os_epoll_get_data_pointer(int index);
extern int os_epoll_triggered(int index, int events);
extern int os_event_mask(enum um_irq_type irq_type);
extern int os_setup_epoll(void);
extern int os_add_epoll_fd(int events, int fd, void *data);
extern int os_mod_epoll_fd(int events, int fd, void *data);
extern int os_del_epoll_fd(int fd);
extern void os_set_ioignore(void);
extern void os_close_epoll_fd(void);
extern void um_irqs_suspend(void);
extern void um_irqs_resume(void);
#ifdef UML_HOST_DARWIN
extern int darwin_irq_set_notification(int fd, int notify);
extern int os_irq_wake_pending(void);
#endif

/* sigio.c */
extern int add_sigio_fd(int fd);
extern int ignore_sigio_fd(int fd);
extern void maybe_sigio_broken(int fd);
extern void sigio_broken(void);
/*
 * unlocked versions for IRQ controller code.
 *
 * This is safe because it's used at suspend/resume and nothing
 * else is running.
 */
extern int __add_sigio_fd(int fd);
extern int __ignore_sigio_fd(int fd);

/* tty.c */
extern int get_pty(void);

#ifndef UML_HOST_DARWIN
long syscall(long number, ...);
#endif

/* irqflags tracing */
extern void block_signals_trace(void);
extern void unblock_signals_trace(void);
extern void um_trace_signals_on(void);
extern void um_trace_signals_off(void);

/* time-travel */
extern void deliver_time_travel_irqs(void);

/*
 * host_call.c: a host call that a host worker makes for the kernel, so that
 * the vCPU of the task that needs it runs other tasks while the call blocks
 * (asm/host_call.h is the kernel's side).  ->run is host code, which calls
 * no kernel function; ->done is kernel code, which the completion interrupt
 * runs.  The workers own ->next from the queue to the interrupt.
 *
 * ->state is how the call ends.  A caller that spins sets OS_HOST_CALL_SPIN;
 * a worker that finishes the call changes it to OS_HOST_CALL_FINISHED and
 * touches the call no more, or, once the caller has changed it to
 * OS_HOST_CALL_INTERRUPT, puts the call on the completion list.  The changes
 * are compare-and-swaps, so exactly one side ends the call.
 */
enum {
	OS_HOST_CALL_INTERRUPT,
	OS_HOST_CALL_SPIN,
	OS_HOST_CALL_FINISHED,
};
struct os_host_call {
	struct os_host_call *next;
	long (*run)(struct os_host_call *call);
	void (*done)(struct os_host_call *call);
	void *context;
	long result;
	int cpu;
	int state;
};
int os_host_calls_start(int workers, int vector);
void os_host_calls_stop(void);
void os_host_calls_drain(void);
void os_host_call_queue(struct os_host_call *call);
struct os_host_call *os_host_calls_completed(void);

/* A file call: struct os_host_file_call's run is os_host_file_call_run(). */
enum os_host_file_op {
	OS_HOST_FILE_PREAD,
	OS_HOST_FILE_PWRITE,
	OS_HOST_FILE_PREADV,
	OS_HOST_FILE_PWRITEV,
	OS_HOST_FILE_FSYNC,
	OS_HOST_FILE_PUNCH,
	OS_HOST_FILE_ZEROES,
};
struct os_host_file_call {
	struct os_host_call call;
	enum os_host_file_op op;
	int fd;
	/* A buffer for PREAD and PWRITE, a struct os_iovec array otherwise. */
	void *buffer;
	/* Bytes, or the vector's entries for PREADV and PWRITEV. */
	unsigned long length;
	unsigned long long offset;
};
long os_host_file_call_run(struct os_host_call *call);

/*
 * A call of darwinfs (drivers/darwin_fs_kern.c) to the bridge's host
 * directories: struct os_darwinfs_call's run is os_darwinfs_call_run()
 * (os-Darwin/darwinfs.c), which makes one darwin_uml_hfs_* call, for READ
 * and WRITE one per buffer of a vector, and for LOOKUP a GETATTR and then,
 * for a file that is there and a buffer, a GETXATTR of `other`.  LOAD reads
 * `length` bytes from `offset` into the host's own memory and no further, and
 * ADVISE only has it begin to.  Results are the bridge's: a count or a negated Linux errno.
 */
enum os_darwinfs_op {
	OS_DARWINFS_MOUNT,
	OS_DARWINFS_UNMOUNT,
	OS_DARWINFS_STATFS,
	OS_DARWINFS_GETATTR,
	OS_DARWINFS_LOOKUP,
	OS_DARWINFS_CREATE,
	OS_DARWINFS_SETATTR,
	OS_DARWINFS_UNLINK,
	OS_DARWINFS_LINK,
	OS_DARWINFS_RENAME,
	OS_DARWINFS_OPEN,
	OS_DARWINFS_CLOSE,
	OS_DARWINFS_READ,
	OS_DARWINFS_WRITE,
	OS_DARWINFS_TRUNCATE,
	OS_DARWINFS_SYNC,
	OS_DARWINFS_ALLOCATE,
	OS_DARWINFS_OPENDIR,
	OS_DARWINFS_GETXATTR,
	OS_DARWINFS_SETXATTR,
	OS_DARWINFS_LISTXATTR,
	OS_DARWINFS_REMOVEXATTR,
	OS_DARWINFS_FGETATTR,
	OS_DARWINFS_LOAD,
	OS_DARWINFS_ADVISE,
};
struct os_darwinfs_call {
	struct os_host_call call;
	enum os_darwinfs_op op;
	/* The share, the file or the directory. */
	int handle;
	/* A path beneath the share; a second path (LINK, RENAME) or an
	 * extended attribute's name; the share's tag (MOUNT). */
	const char *path;
	const char *other;
	/* An extended attribute's value or list, a symbolic link's target
	 * (CREATE), or a struct os_iovec array (READ, WRITE). */
	void *buffer;
	/* The buffer's bytes, or the vector's entries. */
	unsigned long length;
	/* The file position (READ, WRITE, ALLOCATE) or size (TRUNCATE). */
	unsigned long long offset;
	/* The attributes, change or volume the call reads or fills. */
	void *record;
	/* The call's flags (MOUNT's in and out), or UNLINK's directory. */
	unsigned int flags;
	unsigned int mode;
	unsigned int uid;
	unsigned int gid;
	unsigned int rdev;
	/* READ and WRITE: the bytes moved are the result, and this the error
	 * that stopped them early, or 0.  LOOKUP: GETXATTR's result. */
	long error;
};
long os_darwinfs_call_run(struct os_host_call *call);
/* A file's pages in guest RAM, which its caller reserved (a negative file ends
 * that), and whether the host has them in memory.  Neither waits for a disk. */
int os_darwinfs_map(int file, void *address, unsigned long length,
		    unsigned long long offset, int keep);
int os_darwinfs_resident(int file, const void *address, unsigned long length,
			 unsigned long long offset);

/* smp.c */
#if IS_ENABLED(CONFIG_SMP)
void os_init_smp(void);
int os_start_cpu_thread(int cpu);
void os_start_secondary(void *arg, jmp_buf *switch_buf);
#ifdef UML_HOST_DARWIN
void __attribute__((noreturn)) os_restart_secondary(void *stack,
						     jmp_buf *switch_buf);
#endif
int os_send_ipi(int cpu, int vector);
void os_raise_local_ipi(int vector);
#ifdef UML_HOST_DARWIN
void os_send_host_call_ipi(int preferred, int vector);
#endif
void os_local_ipi_enable(void);
void os_local_ipi_disable(void);
#else
static inline void os_local_ipi_enable(void) { }
static inline void os_local_ipi_disable(void) { }
#endif
int os_num_processors(void);

#endif
