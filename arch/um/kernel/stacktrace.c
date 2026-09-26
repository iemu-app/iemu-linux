// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2001 - 2007 Jeff Dike (jdike@{addtoit,linux.intel}.com)
 * Copyright (C) 2013 Richard Weinberger <richard@nod.at>
 * Copyright (C) 2014 Google Inc., Author: Daniel Walter <dwalter@google.com>
 */

#include <linux/kallsyms.h>
#include <linux/kernel.h>
#include <linux/sched.h>
#include <linux/stacktrace.h>
#include <linux/module.h>
#include <linux/uaccess.h>
#include <asm/stacktrace.h>
#ifdef UML_HOST_DARWIN
#include <linux/sched/task_stack.h>
#include <asm/irq_regs.h>
#include <os.h>

/*
 * A Darwin vCPU carrier thread runs each Linux task on that task's own stack
 * in guest memory, takes host signals, and so interrupts, on its signal stack,
 * and runs early boot on its native stack.  Walk the frame records on the
 * stack that holds the starting stack pointer; an interrupt continues on the
 * task stack it interrupted, found through the registers the interrupt saved.
 */
#ifndef CONFIG_FRAME_POINTER
#error "the Darwin stack walker follows frame records and needs CONFIG_FRAME_POINTER"
#endif

struct darwin_stack {
	unsigned long low;
	unsigned long high;
};

static bool darwin_task_stack(struct task_struct *tsk, unsigned long sp,
			      struct darwin_stack *stack)
{
	unsigned long base = (unsigned long)task_stack_page(tsk);

	if (!base || sp < base || sp >= base + THREAD_SIZE)
		return false;
	stack->low = base;
	stack->high = base + THREAD_SIZE;
	return true;
}

static void darwin_report(const struct stacktrace_ops *ops, void *data,
			  unsigned long addr, int reliable)
{
	if (__kernel_text_address(addr))
		ops->address(data, addr, reliable);
}

static void darwin_walk(unsigned long sp, unsigned long fp,
			const struct darwin_stack *stack,
			const struct stacktrace_ops *ops, void *data)
{
	const struct stack_frame *frame;
	unsigned long next;

	sp &= ~(sizeof(long) - 1);
	/*
	 * An AArch64 frame record holds the caller's record and the return
	 * address, and each record lies above the one it follows.
	 */
	while (fp >= sp && fp <= stack->high - sizeof(*frame) &&
	       IS_ALIGNED(fp, sizeof(long))) {
		frame = (const struct stack_frame *)fp;
		darwin_report(ops, data,
			      READ_ONCE_NOCHECK(frame->return_address), 1);
		next = (unsigned long)READ_ONCE_NOCHECK(frame->next_frame);
		if (next <= fp)
			break;
		fp = next;
	}
}

void dump_trace(struct task_struct *tsk,
		const struct stacktrace_ops *ops,
		void *data)
{
	struct pt_regs *segv_regs = tsk->thread.segv_regs;
	struct darwin_stack stack;
	struct pt_regs *regs;
	unsigned long sp, fp;

	if (tsk != current) {
		/*
		 * A task blocked in the scheduler saved its kernel context when
		 * it switched away.  One running on another CPU has none that
		 * holds still, so report nothing for it.
		 */
		if (task_curr(tsk))
			return;
		sp = tsk->thread.switch_buf[0].sp;
		if (!darwin_task_stack(tsk, sp, &stack))
			return;
		darwin_report(ops, data, tsk->thread.switch_buf[0].pc, 1);
		darwin_walk(sp, tsk->thread.switch_buf[0].fp, &stack, ops, data);
		return;
	}
	if (segv_regs) {
		/* A kernel fault walks from the instruction that faulted. */
		sp = PT_REGS_SP(segv_regs);
		fp = PT_REGS_FP(segv_regs);
		darwin_report(ops, data, PT_REGS_IP(segv_regs), 1);
	} else {
		sp = (unsigned long)current_sp();
		fp = current_bp();
	}
	if (darwin_task_stack(tsk, sp, &stack)) {
		darwin_walk(sp, fp, &stack, ops, data);
		return;
	}
	if (os_host_stack_bounds(sp, &stack.low, &stack.high))
		return;
	darwin_walk(sp, fp, &stack, ops, data);
	regs = get_irq_regs();
	if (!regs || !darwin_task_stack(tsk, PT_REGS_SP(regs), &stack))
		return;
	darwin_report(ops, data, PT_REGS_IP(regs), 1);
	darwin_walk(PT_REGS_SP(regs), PT_REGS_FP(regs), &stack, ops, data);
}
#else
void dump_trace(struct task_struct *tsk,
		const struct stacktrace_ops *ops,
		void *data)
{
	int reliable = 0;
	unsigned long *sp, bp, addr;
	struct pt_regs *segv_regs = tsk->thread.segv_regs;
	struct stack_frame *frame;

	bp = get_frame_pointer(tsk, segv_regs);
	sp = get_stack_pointer(tsk, segv_regs);

	frame = (struct stack_frame *)bp;
	while (((long) sp & (THREAD_SIZE-1)) != 0) {
		addr = READ_ONCE_NOCHECK(*sp);
		if (__kernel_text_address(addr)) {
			reliable = 0;
			if ((unsigned long) sp == bp + sizeof(long)) {
				frame = frame ? frame->next_frame : NULL;
				bp = (unsigned long)frame;
				reliable = 1;
			}
			ops->address(data, addr, reliable);
		}
		sp++;
	}
}
#endif

static void save_addr(void *data, unsigned long address, int reliable)
{
	struct stack_trace *trace = data;

	if (!reliable)
		return;
	if (trace->skip > 0) {
		trace->skip--;
		return;
	}
	if (trace->nr_entries >= trace->max_entries)
		return;

	trace->entries[trace->nr_entries++] = address;
}

static const struct stacktrace_ops dump_ops = {
	.address = save_addr
};

static void __save_stack_trace(struct task_struct *tsk, struct stack_trace *trace)
{
	dump_trace(tsk, &dump_ops, trace);
}

void save_stack_trace(struct stack_trace *trace)
{
	__save_stack_trace(current, trace);
}
EXPORT_SYMBOL_GPL(save_stack_trace);

void save_stack_trace_tsk(struct task_struct *tsk, struct stack_trace *trace)
{
	__save_stack_trace(tsk, trace);
}
EXPORT_SYMBOL_GPL(save_stack_trace_tsk);
