/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Copyright (C) 2002 - 2007 Jeff Dike (jdike@{addtoit,linux.intel}.com)
 */

#ifndef __SKAS_H
#define __SKAS_H

#include <sysdep/ptrace.h>

extern int using_seccomp;

extern void new_thread_handler(void);
extern void handle_syscall(struct uml_pt_regs *regs);
extern unsigned long current_stub_stack(void);
extern struct mm_id *current_mm_id(void);
#ifdef CONFIG_UML_DARWIN_MM_SHARED
extern int current_mm_shared(void);
#endif
extern unsigned long current_tls(void);
extern void current_set_tls(unsigned long tls);
extern void current_mm_sync(void);
extern void current_mm_force_sync(unsigned long address);
extern int current_mm_access_granted(unsigned long address, int is_write);
extern int current_mm_prefault_host_slot(unsigned long address, int is_write);
void initial_jmpbuf_lock(void);
void initial_jmpbuf_unlock(void);

#endif
