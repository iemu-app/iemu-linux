/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Copyright (C) 2000 - 2007 Jeff Dike (jdike@{addtoit,linux.intel}.com)
 */

#ifndef __KERN_UTIL_H__
#define __KERN_UTIL_H__

#include <sysdep/ptrace.h>
#include <sysdep/faultinfo.h>

struct siginfo;

extern int uml_exitcode;

extern int kmalloc_ok;

#define UML_ROUND_UP(addr) \
	((((unsigned long) addr) + PAGE_SIZE - 1) & PAGE_MASK)

extern unsigned long alloc_stack(int order, int atomic);
extern void free_stack(unsigned long stack, int order);

struct pt_regs;
extern void do_signal(struct pt_regs *regs);
extern void interrupt_end(void);
extern void relay_signal(int sig, struct siginfo *si, struct uml_pt_regs *regs,
			 void *mc);

extern unsigned long segv(struct faultinfo fi, unsigned long ip,
			  int is_user, struct uml_pt_regs *regs,
			  void *mc);
extern int segv_resumes_at_recovery(unsigned long address);
#ifdef UML_HOST_DARWIN
extern int segv_native_access_settled(unsigned long address, unsigned long ip,
				      int is_write);
#endif
extern int handle_uaccess_fault(unsigned long address, int is_write,
				int *code_out);

extern unsigned int do_IRQ(int irq, struct uml_pt_regs *regs);
extern void initial_thread_cb(void (*proc)(void *), void *arg);

extern void timer_handler(int sig, struct siginfo *unused_si, struct uml_pt_regs *regs);
#ifdef UML_HOST_DARWIN
void darwin_timer_kernel_checkpoint(void);
#endif

extern void uml_pm_wake(void);

/* page_cache_trim.c, for the management console's trim command. */
struct page_cache_trim_pass {
	unsigned long trimmed_kib;
	unsigned long released_kib;
	unsigned int reclaim_ms;
	unsigned int compact_ms;
	unsigned int release_ms;
};
extern void page_cache_trim_enable(int on);
extern void page_cache_trim_now(struct page_cache_trim_pass *pass);

extern int start_uml(void);
extern void paging_init(void);
extern int parse_iomem(char *str, int *add);

extern void uml_cleanup(void);
extern void do_uml_exitcalls(void);

/*
 * Are we disallowed to sleep? Used to choose between GFP_KERNEL and
 * GFP_ATOMIC.
 */
extern int __uml_cant_sleep(void);
extern int get_current_pid(void);
extern int current_is_x86_32_userspace(void);
extern unsigned long current_x86_ldt(void);
extern int copy_from_user_proc(void *to, void *from, int size);
extern char *uml_strdup(const char *string);
int uml_need_resched(void);

extern unsigned long to_irq_stack(unsigned long *mask_out);
extern unsigned long from_irq_stack(int nested);

extern int singlestepping(void);

extern void segv_handler(int sig, struct siginfo *unused_si, struct uml_pt_regs *regs,
			 void *mc);
extern void winch(int sig, struct siginfo *unused_si, struct uml_pt_regs *regs,
		  void *mc);
extern void fatal_sigsegv(void) __attribute__ ((noreturn));

void um_idle_sleep(void);
void um_suspend_notify_entered(void);
int um_suspend_wake_requested(void);
int um_suspend_host_requested(void);

void kasan_map_memory(void *start, size_t len);

#endif
