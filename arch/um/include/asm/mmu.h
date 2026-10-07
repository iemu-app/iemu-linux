/* SPDX-License-Identifier: GPL-2.0 */
/* 
 * Copyright (C) 2002 - 2007 Jeff Dike (jdike@{addtoit,linux.intel}.com)
 */

#ifndef __ARCH_UM_MMU_H
#define __ARCH_UM_MMU_H

#include "linux/types.h"
#include <linux/mutex.h>
#include <linux/spinlock.h>
#include <mm_id.h>

#ifdef UML_HOST_DARWIN
#include <asm/tlb_sync_ranges.h>

struct task_struct;
#endif

typedef struct mm_context {
	struct mm_id id;
#ifdef CONFIG_UML_DARWIN_MM_SHARED
	/*
	 * What lets an agent other than the mm's own tasks see its memory,
	 * besides a second user, which current_mm_shared() reads at every
	 * guest entry: whether the mm maps a VM_MAYSHARE vma (written under
	 * mmap_lock), and how many io_uring regions hold pinned pages of it.
	 */
	int darwin_maps_shared;
	atomic_t darwin_ring_pins;
#endif
#ifdef CONFIG_COMPAT
	/* Where the signal-return trampolines of a 32-bit task are mapped. */
	unsigned long compat_sigpage;
#endif
#ifdef CONFIG_UML_ARM64_VDSO
	/* Where the task's vDSO is mapped, or 0 if it has none. */
	unsigned long vdso;
#endif
#ifdef UML_HOST_DARWIN
	/*
	 * The task whose dup_mmap() flushes this mm next, set by
	 * arch_dup_mmap() and consumed by that task's flush_tlb_mm(), which
	 * then leaves the VMAs fork cannot have changed alone.
	 */
	struct task_struct *darwin_fork_flusher;
#endif
#ifdef CONFIG_UML_X86_64_USERSPACE_ONLY
	/*
	 * The x86 LDT of the mm's tasks, all 8192 descriptors from the first
	 * modify_ldt() write on, or NULL; arch/arm64/um/ldt.c.  The Darwin
	 * host reads it while the tasks run, so it changes one descriptor at
	 * a time and is freed only with the mm.
	 */
	u64 *x86_ldt;
	unsigned int x86_ldt_entries;
#endif
	struct mutex turnstile;

	struct list_head list;

	/* Address range in need of a TLB sync */
	spinlock_t sync_tlb_lock;
#ifdef UML_HOST_DARWIN
	unsigned int sync_tlb_range_count;
	struct uml_tlb_sync_range
		sync_tlb_ranges[UML_TLB_SYNC_MAX_RANGES];
#else
	unsigned long sync_tlb_range_from;
	unsigned long sync_tlb_range_to;
#endif
} mm_context_t;

#define INIT_MM_CONTEXT(mm)						\
	.context = {							\
		.turnstile = __MUTEX_INITIALIZER(mm.context.turnstile),	\
		.sync_tlb_lock = __SPIN_LOCK_INITIALIZER(mm.context.sync_tlb_lock), \
	}

#endif
