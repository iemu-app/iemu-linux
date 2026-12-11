// SPDX-License-Identifier: GPL-2.0

#include <errno.h>
#include <mach/arm/thread_status.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ucontext.h>
#include <unistd.h>
#include <kern_util.h>
#include <irq_user.h>
#include <os.h>
#include <sysdep/faultinfo.h>
#include <sysdep/ptrace.h>
#include <smp.h>
#include "internal.h"
#include "irq.h"

struct darwin_signal_state {
	volatile sig_atomic_t enabled;
	volatile sig_atomic_t alarm_pending;
	volatile sig_atomic_t alarm_active;
};

/*
 * A Linux context switch does not save and restore local IRQ state as task
 * state.  The outgoing task leaves that state on the CPU and the incoming
 * task continues with it until the architecture return path restores IRQs.
 *
 * Darwin keeps one permanent pthread carrier per UML CPU and moves only the
 * stackful Linux task context.  Keep IRQ state indexed by that UML CPU rather
 * than by task so a migration cannot carry the previous CPU's state into the
 * middle of the new CPU's scheduler handoff.  sig_atomic_t also permits the
 * host signal handler to inspect the same state safely.
 */
static struct darwin_signal_state signal_states[CONFIG_NR_CPUS];

static struct darwin_signal_state *local_signal_state(void)
{
	return &signal_states[uml_curr_cpu()];
}

void (*sig_info[NSIG])(int, struct siginfo *, struct uml_pt_regs *, void *) = {
	[SIGTRAP] = relay_signal,
	[SIGFPE] = relay_signal,
	[SIGILL] = relay_signal,
	[SIGWINCH] = winch,
	[SIGBUS] = relay_signal,
	[SIGSEGV] = segv_handler,
	[SIGIO] = sigio_handler,
	[SIGCHLD] = sigchld_handler,
};

static void registers_from_ucontext(struct uml_pt_regs *registers,
				    const ucontext_t *context)
{
	const arm_thread_state64_t *state = &context->uc_mcontext->__ss;
	unsigned int index;

	memset(registers, 0, sizeof(*registers));
	for (index = 0; index < 29; index++)
		UPT_X(registers, index) = state->__x[index];
	UPT_FP(registers) = __darwin_arm_thread_state64_get_fp(*state);
	UPT_LR(registers) = __darwin_arm_thread_state64_get_lr(*state);
	UPT_SP(registers) = __darwin_arm_thread_state64_get_sp(*state);
	UPT_IP(registers) = __darwin_arm_thread_state64_get_pc(*state);
	UPT_PSTATE(registers) = state->__cpsr;
	registers->is_user = 0;
}

static void fault_from_ucontext(struct faultinfo *fault,
				const ucontext_t *context, const siginfo_t *info)
{
	const arm_exception_state64_t *exception = &context->uc_mcontext->__es;
	unsigned int ec = exception->__esr >> 26;

	memset(fault, 0, sizeof(*fault));
	if (ec == 0x20 || ec == 0x21)
		fault->error_code |= UML_ARM64_FAULT_EXECUTE;
	else if (exception->__esr & (1U << 6))
		fault->error_code |= UML_ARM64_FAULT_WRITE;
	fault->cr2 = exception->__far != 0 ? exception->__far :
		(unsigned long)info->si_addr;
	fault->trap_no = UML_ARM64_FAULT_PAGE;
}

/*
 * Darwin raises SIGBUS, not SIGSEGV, for an access the host's page protection
 * refuses.  The host holds a slot of the native kernel window read-only while
 * it turns the slot between one shared host page and private quarters, and a
 * kernel store another CPU makes to the slot meanwhile waits and runs again
 * (segv_native_access_settled()).  Only a translation, access flag or
 * permission fault of a data abort can be such an access.
 */
static int native_access_settled(const ucontext_t *context,
				 struct uml_pt_regs *registers)
{
	unsigned int esr = context->uc_mcontext->__es.__esr;
	unsigned int ec = esr >> 26;
	unsigned int status = esr & 0x3f;

	if ((ec != 0x24 && ec != 0x25) || status < 0x04 || status > 0x0f)
		return 0;
	return segv_native_access_settled(FAULT_ADDRESS(registers->faultinfo),
					  UPT_IP(registers),
					  FAULT_WRITE(registers->faultinfo) != 0);
}

void darwin_mc_set_rip(void *machine_context, void *target)
{
	ucontext_t *context = machine_context;

	__darwin_arm_thread_state64_set_pc_fptr(context->uc_mcontext->__ss,
		(void (*)(void))target);
}

static void common_signal_handler(int signal, siginfo_t *info,
				  ucontext_t *context)
{
	struct uml_pt_regs registers;

	registers_from_ucontext(&registers, context);
	if (signal == SIGSEGV || signal == SIGBUS)
		fault_from_ucontext(&registers.faultinfo, context, info);
	if (signal == SIGBUS && native_access_settled(context, &registers))
		return;
	/* A fault that segv() resumes at a nofault accessor's recovery point is
	 * that accessor's expected result, not a report.  Report every other
	 * signal before handling it: a handler that wedges leaves nothing else.
	 * vsnprintf hashes %p, which hides exactly the addresses a fatal fault
	 * report exists to show.  Print every address literally.
	 */
	if (signal != SIGSEGV ||
	    !segv_resumes_at_recovery(FAULT_ADDRESS(registers.faultinfo))) {
		os_warn("Darwin POSIX signal=%d pc=%#lx\n", signal,
			UPT_IP(&registers));
		if (signal == SIGSEGV || signal == SIGBUS)
			os_warn("Darwin POSIX fault signal=%d pc=%#lx far=%#lx esr=%#x\n",
				signal, UPT_IP(&registers),
				FAULT_ADDRESS(registers.faultinfo),
				context->uc_mcontext->__es.__esr);
	}
	if (sig_info[signal] != NULL)
		sig_info[signal](signal, (struct siginfo *)info, &registers,
				 context);
}

static void run_timer(ucontext_t *context)
{
	struct uml_pt_regs registers;

	if (context != NULL)
		registers_from_ucontext(&registers, context);
	else
		memset(&registers, 0, sizeof(registers));
	/* Darwin has no epoll-compatible SIGIO ownership.  Poll registered
	 * descriptors at the timer boundary before advancing the clock.
	 */
	darwin_irq_dispatch(uml_curr_cpu(), (unsigned long long)os_nsecs(),
			    &registers);
	timer_handler(SIGALRM, NULL, &registers);
}

/* Signal dispositions are process-wide, so the emulator's own host threads
 * share UML's SIGSEGV, SIGBUS, SIGTRAP, SIGILL and SIGFPE handlers.  Report
 * such a fault or trap against its real thread and address, then let the host
 * disposition terminate the process on the faulting instruction rather than
 * repairing a guest mapping for it or panicking the guest.
 */
static void darwin_report_foreign_fault(int signal, const siginfo_t *info,
					const ucontext_t *context)
{
	struct sigaction restore = { };

	if (context != NULL) {
		const arm_exception_state64_t *exception =
			&context->uc_mcontext->__es;
		const arm_thread_state64_t *state = &context->uc_mcontext->__ss;

		os_warn("Darwin host fault: signal=%d esr=%#x far=%#lx pc=%#lx sp=%#lx lr=%#lx\n",
			signal, exception->__esr,
			(unsigned long)exception->__far,
			(unsigned long)__darwin_arm_thread_state64_get_pc(
				*state),
			(unsigned long)__darwin_arm_thread_state64_get_sp(
				*state),
			(unsigned long)__darwin_arm_thread_state64_get_lr(
				*state));
	} else {
		os_warn("Darwin host fault: signal=%d address=%#lx\n", signal,
			(unsigned long)info->si_addr);
	}
	os_warn("Darwin host fault: taken on a host thread which owns no virtual CPU; the guest is not the faulting agent\n");

	restore.sa_handler = SIG_DFL;
	sigemptyset(&restore.sa_mask);
	(void)sigaction(signal, &restore, NULL);
}

/* ITIMER_REAL is process-directed, so the host may hand SIGALRM to any
 * emulator thread that leaves it unblocked.  Running the tick there would take
 * CPU0's IRQ state and timer while CPU0 itself runs them.  Block SIGALRM on that
 * thread from the handler's return on, and raise the tick again for the
 * process, which delivers it to CPU0's carrier or keeps it pending until the
 * carrier unblocks it.
 */
static void darwin_refuse_foreign_alarm(ucontext_t *context)
{
	os_warn("Darwin host alarm: taken on a host thread which owns no virtual CPU; blocked there and passed to CPU0\n");
	if (context != NULL)
		sigaddset(&context->uc_sigmask, SIGALRM);
	(void)kill(getpid(), SIGALRM);
}

static void hard_handler(int signal, siginfo_t *info, void *pointer)
{
	ucontext_t *context = pointer;
	struct darwin_signal_state *state;
	int saved_errno = errno;
	int previous;

	/* A synchronous fault is delivered to the thread which took it.  Only a
	 * thread owning a virtual CPU has a Linux current task and per-CPU IRQ
	 * state to speak for, so any other thread's fault must neither enter the
	 * guest fault path nor mask CPU0's interrupts.
	 */
	if ((signal == SIGSEGV || signal == SIGBUS || signal == SIGTRAP ||
	     signal == SIGILL || signal == SIGFPE) &&
	    darwin_carrier_cpu() < 0) {
		darwin_report_foreign_fault(signal, info, context);
		errno = saved_errno;
		return;
	}
	if (signal == SIGALRM && darwin_carrier_cpu() < 0) {
		darwin_refuse_foreign_alarm(context);
		errno = saved_errno;
		return;
	}

	state = local_signal_state();
	previous = state->enabled;

	if (signal == SIGALRM) {
		if (!previous || state->alarm_active) {
			state->alarm_pending = 1;
			return;
		}
		previous = darwin_mask_irqs_trace();
		state->alarm_pending = 0;
		state->alarm_active = 1;
		run_timer(context);
		state->alarm_active = 0;
		darwin_restore_irqs_trace(previous);
	} else {
		previous = darwin_mask_irqs_trace();
		common_signal_handler(signal, info, context);
		darwin_restore_irqs_trace(previous);
	}
	errno = saved_errno;
}

void deliver_alarm(void)
{
	struct darwin_signal_state *state = local_signal_state();
	int previous;

	if (!state->enabled || state->alarm_active) {
		state->alarm_pending = 1;
		return;
	}
	previous = darwin_mask_irqs_trace();
	state->alarm_pending = 0;
	state->alarm_active = 1;
	run_timer(NULL);
	state->alarm_active = 0;
	darwin_restore_irqs_trace(previous);
}

void timer_set_signal_handler(void)
{
	set_handler(SIGALRM);
}

void set_sigstack(void *stack_address, int size)
{
	stack_t stack;
	void *host_stack;

	(void)stack_address;
	(void)size;
	host_stack = malloc(SIGSTKSZ);
	if (host_stack == NULL)
		panic("allocating Darwin signal stack failed");
	memset(&stack, 0, sizeof(stack));
	stack.ss_sp = host_stack;
	stack.ss_size = SIGSTKSZ;
	if (sigaltstack(&stack, NULL) < 0)
		panic("Darwin sigaltstack failed: %d", errno);
}

#if !IS_ENABLED(CONFIG_SMP)
static void wake_handler(int signal)
{
	(void)signal;
	uml_pm_wake();
}
#endif

void register_pm_wake_signal(void)
{
#if !IS_ENABLED(CONFIG_SMP)
	struct sigaction action = { };

	action.sa_handler = wake_handler;
	sigemptyset(&action.sa_mask);
	sigaction(SIGUSR1, &action, NULL);
#endif
}

void set_handler(int signal)
{
	struct sigaction action = { };
	sigset_t unblock;

	action.sa_sigaction = hard_handler;
	action.sa_flags = SA_SIGINFO | SA_ONSTACK;
	if (signal == SIGSEGV)
		action.sa_flags |= SA_NODEFER;
	sigemptyset(&action.sa_mask);
	sigaddset(&action.sa_mask, SIGIO);
	sigaddset(&action.sa_mask, SIGWINCH);
	sigaddset(&action.sa_mask, SIGALRM);
	if (signal == SIGIO || signal == SIGWINCH || signal == SIGALRM)
		action.sa_flags |= SA_RESTART;
	if (sigaction(signal, &action, NULL) < 0)
		panic("Darwin sigaction failed: %d", errno);
	/* ITIMER_REAL is process-directed.  Installing the disposition on the
	 * launcher must not make that non-vCPU thread eligible for a guest tick.
	 * CPU0's carrier explicitly unblocks SIGALRM after taking ownership.
	 */
	if (signal == SIGALRM)
		return;
	sigemptyset(&unblock);
	sigaddset(&unblock, signal);
	if (pthread_sigmask(SIG_UNBLOCK, &unblock, NULL) != 0)
		panic("Darwin pthread_sigmask failed");
}

void send_sigio_to_self(void)
{
	/* Poll-backed IRQ delivery needs no process-directed signal. */
}

int change_sig(int signal, int on)
{
	sigset_t set;
	int result;

	sigemptyset(&set);
	sigaddset(&set, signal);
	result = pthread_sigmask(on ? SIG_UNBLOCK : SIG_BLOCK, &set, NULL);
	return result == 0 ? 0 : -result;
}

void block_signals(void)
{
	struct darwin_signal_state *state = local_signal_state();

	/* Darwin IPI signals are wake edges only.  The logical state defers their
	 * pending Linux vectors until a safe cooperative boundary.
	 */
	os_local_ipi_disable();
	barrier();
	state->enabled = 0;
}

void unblock_signals(void)
{
	struct darwin_signal_state *state = local_signal_state();

	state->enabled = 1;
	barrier();
	os_local_ipi_enable();
	/* ITIMER_REAL is periodic.  Coalesce ticks which arrived while the
	 * kernel was in a critical section instead of recursively draining
	 * them on the signal stack; the next host tick will advance time.
	 */
	if (state->alarm_pending && !state->alarm_active)
		state->alarm_pending = 0;
}

int um_get_signals(void)
{
	return local_signal_state()->enabled;
}

int um_set_signals(int enable)
{
	int previous = um_get_signals();

	if (enable)
		unblock_signals();
	else
		block_signals();
	return previous;
}

int um_set_signals_trace(int enable)
{
	int previous = um_get_signals();

	if (enable) {
		darwin_trace_irqs_on(!previous);
		unblock_signals();
	} else {
		block_signals();
		darwin_trace_irqs_off(previous);
	}
	return previous;
}

void block_signals_hard(void)
{
	block_signals();
}

void unblock_signals_hard(void)
{
	unblock_signals();
}

void mark_sigio_pending(void)
{
}
