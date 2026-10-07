// SPDX-License-Identifier: GPL-2.0

#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <stddef.h>
#include <stdint.h>
#include <time.h>
#include <as-layout.h>
#include <kern_util.h>
#include <longjmp.h>
#include <os.h>
#include <darwin-address-space.h>
#include <skas.h>
#include <smp.h>
#include <sys/mman.h>
#include <sysdep/ptrace.h>
#include <sysdep/sme.h>
#include "../bridge.h"
#include "../internal.h"

/* The native entrypoint receives the fixed prefix of uml_pt_regs directly.
 * These checks make an ABI drift fail at the kernel compiler rather than at a
 * guest boundary after register state has been reinterpreted. */
_Static_assert(sizeof(unsigned long) == 8, "Darwin UML ABI requires LP64");
_Static_assert(offsetof(struct uml_pt_regs, orig_x0) ==
	      DARWIN_UML_ABI_GUEST_REGISTERS_ORIGINAL_X0_OFFSET,
	       "orig_x0 ABI offset drift");
_Static_assert(offsetof(struct uml_pt_regs, faultinfo) ==
	      DARWIN_UML_ABI_GUEST_REGISTERS_FAULT_OFFSET,
	       "faultinfo ABI offset drift");
_Static_assert(offsetof(struct uml_pt_regs, syscall) ==
	      DARWIN_UML_ABI_GUEST_REGISTERS_SYSCALL_OFFSET,
	       "syscall ABI offset drift");
_Static_assert(offsetof(struct uml_pt_regs, fpmr) ==
	      DARWIN_UML_ABI_GUEST_REGISTERS_FPMR_OFFSET,
	       "fpmr ABI offset drift");
_Static_assert(offsetof(struct uml_pt_regs, compat_tls) ==
	      DARWIN_UML_ABI_GUEST_REGISTERS_COMPAT_TLS_OFFSET,
	       "compat TLS ABI offset drift");
_Static_assert(offsetof(struct uml_pt_regs, tpidrro) ==
	      DARWIN_UML_ABI_GUEST_REGISTERS_TPIDRRO_OFFSET,
	       "TPIDRURO ABI offset drift");
_Static_assert(offsetof(struct uml_pt_regs, pacga_key) ==
	      DARWIN_UML_ABI_GUEST_REGISTERS_PACGA_KEY_OFFSET,
	       "generic PAuth key ABI offset drift");
_Static_assert(offsetof(struct uml_pt_regs, fp) ==
	      DARWIN_UML_ABI_GUEST_REGISTERS_SIZE,
	       "uml_pt_regs ABI prefix size drift");
/* The host encodes guest faults with the bridge values that faultinfo.h
 * decodes. */
_Static_assert(UML_ARM64_FAULT_WRITE == DARWIN_UML_FAULT_WRITE,
	       "fault write bit drift");
_Static_assert(UML_ARM64_FAULT_EXECUTE == DARWIN_UML_FAULT_EXECUTE,
	       "fault execute bit drift");
_Static_assert(UML_ARM64_FAULT_PAGE == DARWIN_UML_FAULT_PAGE,
	       "fault page trap drift");
/* The kernel tells the host how the guest ends with its own spelling of the
 * bridge's shutdown kinds. */
_Static_assert(UML_SHUTDOWN_POWER_OFF == DARWIN_UML_SHUTDOWN_POWER_OFF,
	       "power-off shutdown kind drift");
_Static_assert(UML_SHUTDOWN_HALT == DARWIN_UML_SHUTDOWN_HALT,
	       "halt shutdown kind drift");
_Static_assert(UML_SHUTDOWN_RESTART == DARWIN_UML_SHUTDOWN_RESTART,
	       "restart shutdown kind drift");
/* The kernel side reads an arm64 task's SME registers through its mirror. */
_Static_assert(UML_ARM64_FP_REGISTERS_SIZE ==
	       DARWIN_UML_ABI_GUEST_SME_REGISTERS_OFFSET,
	       "SME registers offset drift");
_Static_assert(UML_ARM64_TASK_TAIL_SIZE == DARWIN_UML_ABI_GUEST_ARM64_TAIL_SIZE,
	       "arm64 task tail size drift");
_Static_assert(offsetof(struct uml_arm64_sme_registers, state) ==
	       offsetof(struct darwin_uml_guest_sme_registers, state) &&
	       offsetof(struct uml_arm64_sme_registers, svl) ==
	       offsetof(struct darwin_uml_guest_sme_registers, svl),
	       "SME registers layout drift");
_Static_assert(UML_ARM64_SME_P_OFFSET(64, 3) ==
	       DARWIN_UML_GUEST_SME_P_OFFSET(64, 3) &&
	       UML_ARM64_SME_ZA_OFFSET(32, 5) ==
	       DARWIN_UML_GUEST_SME_ZA_OFFSET(32, 5) &&
	       UML_ARM64_SME_STATE_SIZE(16) ==
	       DARWIN_UML_GUEST_SME_STATE_SIZE(16) &&
	       UML_ARM64_SME_STATE_SIZE(256) ==
	       DARWIN_UML_GUEST_SME_STATE_SIZE(256),
	       "SME storage layout drift");

/* relay_signal consumes Linux signal numbers, not Darwin SIGBUS (10). */
#define DARWIN_GUEST_SIGBUS 7
/* Linux asm-generic/siginfo.h values differ from Darwin's floating-point
 * si_code values, so keep the guest ABI numbers explicit at this boundary. */
#define DARWIN_GUEST_FPE_INTDIV 1
#define DARWIN_GUEST_FPE_FLTDIV 3
#define DARWIN_GUEST_FPE_FLTOVF 4
#define DARWIN_GUEST_FPE_FLTUND 5
#define DARWIN_GUEST_FPE_FLTRES 6
#define DARWIN_GUEST_FPE_FLTINV 7
#define DARWIN_GUEST_FPE_FLTUNK 14
#ifdef CONFIG_UML_X86_64_USERSPACE_ONLY
/* Linux's ILL_ILLOPN, which Darwin's signal.h numbers 4, for x86 #UD. */
#define DARWIN_GUEST_ILL_ILLOPN 2
#define DARWIN_GUEST_X86_TRAP_UD 6
#define DARWIN_GUEST_X86_TRAP_NP 11
#define DARWIN_GUEST_X86_TRAP_SS 12
#define DARWIN_GUEST_X86_TRAP_MF 16
#define DARWIN_GUEST_X86_TRAP_XM 19
/* The #PF error code's U bit: every fault the engine reports is a user
 * access. */
#define DARWIN_GUEST_X86_PF_USER 4
#endif
/* PSTATE.SS, and the ESR exception class of the software-step exception it
 * raises: the engine retires one instruction and reports that class. */
#define DARWIN_GUEST_PSTATE_SS (1UL << 21)
#define DARWIN_GUEST_SOFTWARE_STEP 0x32

/*
 * PTRACE_SINGLESTEP asks for one instruction, like an eret with PSTATE.SS
 * set.  The bit exists only for the entry: rt_sigreturn and a tracer's
 * register writes clear it through uml_arm64_valid_user_pstate(), as native
 * valid_user_regs() does, so saved, traced and signal-frame registers never
 * carry it.  Returns whether the bit was set for this entry.
 */
#ifdef CONFIG_UML_X86_64_USERSPACE_ONLY
/*
 * An x86 task steps with RFLAGS.TF, which raises #DB after one instruction.
 * A task may set TF itself; only a flag the kernel forced is cleared again,
 * so ptrace and signal frames observe the task's own value.
 */
#define DARWIN_GUEST_RFLAGS_TF (1UL << 8)
/* DR6.BS: the #DB is a single step rather than ICEBP. */
#define DARWIN_GUEST_DR6_BS (1UL << 14)

extern int uml_x86_64_step_sets_trap_flag(const struct uml_pt_regs *regs);
extern void uml_x86_64_note_debug_status(unsigned long debug_status);

static int begin_guest_step(struct uml_pt_regs *regs)
{
	if (!singlestepping() ||
	    (UPT_X86_64_RFLAGS(regs) & DARWIN_GUEST_RFLAGS_TF))
		return 0;
	UPT_X86_64_RFLAGS(regs) |= DARWIN_GUEST_RFLAGS_TF;
	/* A stepped POPF or IRET writes TF itself: leave its result. */
	return !uml_x86_64_step_sets_trap_flag(regs);
}

static void end_guest_step(struct uml_pt_regs *regs, int stepping)
{
	if (stepping)
		UPT_X86_64_RFLAGS(regs) &= ~DARWIN_GUEST_RFLAGS_TF;
}
#else
static int begin_guest_step(struct uml_pt_regs *regs)
{
	if (!singlestepping())
		return 0;
	UPT_PSTATE(regs) |= DARWIN_GUEST_PSTATE_SS;
	return 1;
}

static void end_guest_step(struct uml_pt_regs *regs, int stepping)
{
	if (stepping)
		UPT_PSTATE(regs) &= ~DARWIN_GUEST_PSTATE_SS;
}
#endif

/*
 * The dispatch flags of the guest registers hold facts about the task for
 * one entry (enum DARWIN_UML_DISPATCH_*).  They are set just before it and
 * cleared right after, so no saved, traced or signal-frame register ever
 * carries them.  The kernel works each one out afresh for every entry, after
 * whatever ended the last one.  Returns the flags set for this entry.
 */
static unsigned int begin_guest_dispatch(struct uml_pt_regs *regs,
					 struct mm_id *mm_id)
{
	unsigned int *flags = (unsigned int *)((char *)regs +
		DARWIN_UML_ABI_GUEST_REGISTERS_DISPATCH_FLAGS_OFFSET);
	unsigned int set = 0;

#ifdef CONFIG_UML_DARWIN_MM_SHARED
	if (mm_id != NULL && current_mm_shared())
		set |= DARWIN_UML_DISPATCH_MM_SHARED;
#endif
#ifdef CONFIG_UML_ARM64_AARCH32
	/* The CP15 barrier operations execute unless abi.cp15_barrier is 0. */
	if (UPT_AARCH32(regs) && uml_arm64_cp15_barrier_enabled())
		set |= DARWIN_UML_DISPATCH_A32_CP15BEN;
#endif
	if (set)
		*flags |= set;
	return set;
}

static void end_guest_dispatch(struct uml_pt_regs *regs, unsigned int set)
{
	unsigned int *flags = (unsigned int *)((char *)regs +
		DARWIN_UML_ABI_GUEST_REGISTERS_DISPATCH_FLAGS_OFFSET);

	if (set)
		*flags &= ~set;
}

static pthread_mutex_t shutdown_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t shutdown_condition = PTHREAD_COND_INITIALIZER;
static int shutdown_mode = -1;
static unsigned int live_embedded_threads;
static volatile sig_atomic_t cooperative_timers;
static void timer_signal_mask(int how, sigset_t *old_mask);

int darwin_reserve_embedded_thread(void)
{
	int reserved = 0;

	pthread_mutex_lock(&shutdown_lock);
	if (__atomic_load_n(&shutdown_mode, __ATOMIC_ACQUIRE) < 0) {
		live_embedded_threads++;
		reserved = 1;
	}
	pthread_mutex_unlock(&shutdown_lock);
	return reserved;
}

void darwin_release_embedded_thread(void)
{
	pthread_mutex_lock(&shutdown_lock);
	if (live_embedded_threads == 0) {
		pthread_mutex_unlock(&shutdown_lock);
		panic("Darwin: embedded thread retirement underflow");
		return;
	}
	live_embedded_threads--;
	pthread_cond_broadcast(&shutdown_condition);
	pthread_mutex_unlock(&shutdown_lock);
}

int darwin_task_shutdown_requested(void)
{
	return __atomic_load_n(&shutdown_mode, __ATOMIC_ACQUIRE) >= 0;
}

int darwin_wait_for_embedded_threads(unsigned int timeout_ms)
{
	struct timespec deadline;
	int error = 0;

	if (clock_gettime(CLOCK_REALTIME, &deadline) != 0)
		return -errno;
	deadline.tv_sec += timeout_ms / 1000;
	deadline.tv_nsec += (long)(timeout_ms % 1000) * 1000000L;
	if (deadline.tv_nsec >= 1000000000L) {
		deadline.tv_sec++;
		deadline.tv_nsec -= 1000000000L;
	}

	pthread_mutex_lock(&shutdown_lock);
	while (live_embedded_threads != 0 && error == 0)
		error = pthread_cond_timedwait(&shutdown_condition,
					       &shutdown_lock, &deadline);
	if (live_embedded_threads == 0)
		error = 0;
	pthread_mutex_unlock(&shutdown_lock);
	return error == 0 ? 0 : -error;
}

void darwin_enable_cooperative_timers(void)
{
	/* Stop the process-wide source and initialize every per-CPU deadline
	 * before publishing cooperative mode to the other CPU carriers.
	 */
	darwin_timer_enable_cooperative();
	__atomic_store_n(&cooperative_timers, 1, __ATOMIC_RELEASE);
	timer_signal_mask(SIG_BLOCK, NULL);
}

int darwin_timers_cooperative(void)
{
	return __atomic_load_n(&cooperative_timers, __ATOMIC_ACQUIRE) != 0;
}

static void timer_signal_mask(int how, sigset_t *old_mask)
{
	sigset_t mask;

	sigemptyset(&mask);
	sigaddset(&mask, SIGALRM);
	if (pthread_sigmask(how, &mask, old_mask) != 0)
		panic("Darwin: unable to update task timer signal mask");
}

void new_thread(void *stack, jmp_buf *buffer, void (*handler)(void))
{
	/* Linux task state is stackful guest-kernel state.  A runnable task borrows
	 * its selected vCPU's one persistent Darwin carrier; creating a guest task
	 * therefore consumes no host thread and is not constrained by iOS's process
	 * thread ceiling.
	 */
	(*buffer)[0].JB_IP = (unsigned long)handler;
	/* kernel_longjmp branches directly to handler rather than returning
	 * through a synthetic frame.  AAPCS64 therefore requires the initial
	 * function-entry stack pointer itself to remain 16-byte aligned.
	 */
	(*buffer)[0].JB_SP = (unsigned long)stack + UM_THREAD_SIZE;
}

void switch_threads_dead(jmp_buf *from_key, jmp_buf *to_key, int from_dead)
{
	/* The scheduler enters with local IRQs disabled.  Keep the logical IRQ/TLS
	 * state on this vCPU carrier while only the stackful Linux task context
	 * moves.  Dead tasks are never resumed, so their final stack need not be
	 * saved.
	 */
	if (from_dead)
		UML_LONGJMP(to_key, 1);
	if (UML_SETJMP(from_key) == 0)
		UML_LONGJMP(to_key, 1);
}

void switch_threads(jmp_buf *from_key, jmp_buf *to_key)
{
	switch_threads_dead(from_key, to_key, 0);
}

int start_idle_thread(void *stack, jmp_buf *switch_buffer)
{
	if (darwin_start_primary_cpu_carrier(stack, switch_buffer) != 0)
		return 0;
	/* The launcher thread only supervises shutdown after this point. */
	timer_signal_mask(SIG_BLOCK, NULL);
	pthread_mutex_lock(&shutdown_lock);
	while (__atomic_load_n(&shutdown_mode, __ATOMIC_ACQUIRE) < 0)
		pthread_cond_wait(&shutdown_condition, &shutdown_lock);
	pthread_mutex_unlock(&shutdown_lock);
	return __atomic_load_n(&shutdown_mode, __ATOMIC_ACQUIRE);
}

void initial_thread_cb_skas(void (*procedure)(void *), void *argument)
{
	procedure(argument);
}

static void shutdown_kernel(int reboot)
{
	pthread_mutex_lock(&shutdown_lock);
	__atomic_store_n(&shutdown_mode, reboot, __ATOMIC_RELEASE);
	pthread_cond_broadcast(&shutdown_condition);
	pthread_mutex_unlock(&shutdown_lock);
	darwin_wake_cpu_threads_for_shutdown();
	darwin_exit_cpu_carrier();
}

void darwin_host_stop_checkpoint(void)
{
	/* A public embedding stop is a forced host boundary, not a Linux poweroff.
	 * Skip Linux exitcalls: the selected task may be the idle task and several
	 * sibling vCPUs are still live.  The owning app tears down host devices only
	 * after every fixed carrier has returned to its native pthread stack.
	 */
	if (darwin_uml_stop_requested())
		shutdown_kernel(0);
}

void __attribute__((noreturn)) darwin_host_stop(void)
{
	shutdown_kernel(0);
	__builtin_unreachable();
}

void halt_skas(void)
{
	shutdown_kernel(0);
}

void reboot_skas(void)
{
	shutdown_kernel(1);
}

static void fatal_userspace(struct uml_pt_regs *registers,
			    const char *operation, int error)
{
	os_warn("Darwin: %s failed (%d) ip=0x%lx sp=0x%lx syscall=%ld\n",
		operation, error, UPT_IP(registers), UPT_SP(registers),
		(long)UPT_SYSCALL_NR(registers));
	fatal_sigsegv();
}

/*
 * Make the task's address space the one this carrier thread has active.  The
 * host keeps the active generation per thread, and a call that names no
 * generation resolves its addresses in it: darwin_uml_vm_retry_fault() does,
 * and so may what the entered guest does without naming one.  A call that
 * can sleep or migrate the task lets another task run on the thread, which
 * activates its own address space, or resumes this one on another thread.
 * Activate after the last such call and directly before the one that depends
 * on it, never once at the top of the loop.  Inline, as the activation at the
 * top of the loop was: it runs once for every system call.
 */
static inline __attribute__((always_inline)) void
activate_generation(struct uml_pt_regs *registers, struct mm_id *mm_id)
{
	int result = darwin_uml_vm_activate(mm_id == NULL ? 0 :
					    mm_id->darwin_generation);

	if (result < 0)
		fatal_userspace(registers, "VM activation", result);
}

/* The retry reads the active generation, and what runs before it in the fault
 * path may have slept: Linux resolving the fault, or replaying its PTEs.
 */
static int retry_guest_fault(struct uml_pt_regs *registers,
			     struct mm_id *mm_id, unsigned long address,
			     int execute, int write)
{
	activate_generation(registers, mm_id);
	return darwin_uml_vm_retry_fault(address, execute, write);
}

static int floating_point_signal_code(unsigned int syndrome)
{
	if (!(syndrome & DARWIN_UML_FLOATING_POINT_TFV))
		return DARWIN_GUEST_FPE_FLTUNK;
	if (syndrome & DARWIN_UML_FLOATING_POINT_INVALID)
		return DARWIN_GUEST_FPE_FLTINV;
	if (syndrome & DARWIN_UML_FLOATING_POINT_DIVIDE_BY_ZERO)
		return DARWIN_GUEST_FPE_FLTDIV;
	if (syndrome & DARWIN_UML_FLOATING_POINT_OVERFLOW)
		return DARWIN_GUEST_FPE_FLTOVF;
	if (syndrome & DARWIN_UML_FLOATING_POINT_UNDERFLOW)
		return DARWIN_GUEST_FPE_FLTUND;
	if (syndrome & DARWIN_UML_FLOATING_POINT_INEXACT)
		return DARWIN_GUEST_FPE_FLTRES;
	return DARWIN_GUEST_FPE_FLTUNK;
}

#ifdef CONFIG_UML_X86_64_USERSPACE_ONLY
/*
 * Like x86's fpu__exception_code().  The host reports an x87 #MF with the
 * status word in the error code's low half and the control word in its high
 * half, and a SIMD #XM with MXCSR; the unmasked pending flags pick the code
 * in native priority: invalid, divide by zero, overflow, denormal or
 * underflow, precision.  #DE, vector 0, is an integer divide error.
 */
static int x86_floating_point_signal_code(const struct faultinfo *fault)
{
	unsigned int status = (unsigned int)fault->error_code;
	unsigned int pending;

	if (fault->trap_no == DARWIN_GUEST_X86_TRAP_MF)
		pending = status & ~(status >> 16);
	else if (fault->trap_no == DARWIN_GUEST_X86_TRAP_XM)
		pending = status & ~(status >> 7);
	else
		return DARWIN_GUEST_FPE_INTDIV;
	if (pending & 0x01)
		return DARWIN_GUEST_FPE_FLTINV;
	if (pending & 0x04)
		return DARWIN_GUEST_FPE_FLTDIV;
	if (pending & 0x08)
		return DARWIN_GUEST_FPE_FLTOVF;
	if (pending & 0x12)
		return DARWIN_GUEST_FPE_FLTUND;
	if (pending & 0x20)
		return DARWIN_GUEST_FPE_FLTRES;
	return 0;
}
#endif

void userspace(struct uml_pt_regs *registers)
{
	/* Deliver the host timer only at kernel/guest boundaries.  Allowing a
	 * POSIX handler to schedule from the native guest register window would
	 * strand a Linux task inside hard-IRQ context after its carrier switches
	 * to a different task.
	 */
	if (!darwin_timers_cooperative())
		change_sig(SIGALRM, 0);
	darwin_timer_poll(registers);
	interrupt_end();
	for (;;) {
		struct mm_id *mm_id = current_mm_id();
		unsigned long guest_tls;
		const unsigned int *guest_ipi_sequence;
		unsigned int guest_ipi_snapshot;
		unsigned int dispatch;
		int event;
		int stepping;

		/*
		 * This loop is Darwin's user-mode return path.  Cooperative timer or
		 * reschedule handling may have handed the vCPU to this task on a
		 * different pthread while the per-CPU logical IRQ state was masked.
		 * Native entry code and Linux-host UML restore IRQs before executing
		 * user mode; do the equivalent explicitly before both guest execution
		 * and the syscall entry which follows it.
		 */
		darwin_unblock_signals_trace();

		current_mm_sync();
		/* The active mapping generation is the process's live address space. Linux
		 * copy_{to,from}_user accesses these same host addresses, and mapping
		 * changes enter the runtime through current_mm_sync().  Rebuilding and
		 * writing every mapped page at each syscall is therefore redundant.
		 * activate_generation() provides the coherence boundary when the
		 * scheduler changes mm; map/protect/unmap rebuild affected slots.
		 */
		registers->is_user = 1;
#ifdef CONFIG_UML_X86_64_USERSPACE_ONLY
		upt_x86_32_set_task_mode(registers,
					 current_is_x86_32_userspace());
		/* Bridge ABI 20: the host reads the mm's LDT from here. */
		UPT_FP(registers) = current_x86_ldt();
#endif
		guest_tls = current_tls();
		/* Snapshot before polling so an IPI racing with the poll remains
		 * visible to the translated-block check.  Polling may migrate this
		 * task, so repeat until the vCPU identity is stable.
		 */
		do {
			int snapshot_cpu = uml_curr_cpu();

			guest_ipi_snapshot = darwin_ipi_guest_snapshot(
				&guest_ipi_sequence);
			darwin_ipi_poll();
			if (snapshot_cpu == uml_curr_cpu())
				break;
		} while (1);
		if (darwin_uml_static_guest_interrupt_sequence(
			guest_ipi_sequence, guest_ipi_snapshot) < 0)
			fatal_userspace(registers, "interrupt registration", -1);
		activate_generation(registers, mm_id);
		stepping = begin_guest_step(registers);
		dispatch = begin_guest_dispatch(registers, mm_id);
		darwin_ipi_guest_begin();
		event = darwin_uml_enter_guest(registers, registers->fp,
				host_fp_size,
				mm_id == NULL ? 0 : mm_id->darwin_generation,
				&guest_tls);
		darwin_ipi_guest_end();
		end_guest_dispatch(registers, dispatch);
		end_guest_step(registers, stepping);
		if (event == DARWIN_UML_EVENT_STOP)
			darwin_host_stop();
		/*
		 * Close the guest-to-kernel IPI race before handling an event that
		 * may block.  A sender can publish an IPI after the translated loop's
		 * final sequence check but before guest_executing is cleared.  Such a
		 * sender deliberately omits the idle pipe edge because this boundary
		 * is responsible for consuming the pending vector.
		 */
		darwin_ipi_poll();
		current_set_tls(guest_tls);
		/*
		 * Sample an expired cooperative deadline before changing the frame
		 * to kernel mode.  The elapsed interval ended in translated
		 * userspace even when its next architectural boundary is a syscall
		 * or fault.  Deferring this sample until after that kernel work can
		 * charge every tick to stime in a tight user/syscall loop.
		 *
		 * A second poll in the epilogue accounts a deadline which expires
		 * while handling the event as kernel time.  The first poll consumes
		 * an already-expired deadline, so the two boundaries cannot charge
		 * one clock event twice.
		 */
		darwin_timer_poll(registers);
		registers->is_user = 0;
		/* Only a syscall event runs a system call.  Signal delivery fails or
		 * restarts an interrupted call by this number, so a fault or an
		 * interrupt must not leave the previous call's number here for it
		 * to act on whatever the return register now holds. */
		UPT_SYSCALL_NR(registers) = -1;
		switch (event) {
		case DARWIN_UML_EVENT_SYSCALL:
#ifdef CONFIG_UML_ARM64_SME
			if (registers->svcr & UML_ARM64_SVCR_SM)
				uml_arm64_sme_syscall_enter();
#endif
			UPT_SAVE_ORIGINAL_SYSCALL(registers);
			handle_syscall(registers);
			/* copy_mm() records the parent's COW protection changes in
			 * UML's normal TLB synchronization state.  The next userspace
			 * boundary replays those changes, and Darwin's mixed-slot write
			 * validation checks the live Linux PTEs before granting RW.
			 * Replaying the entire mm here made every process creation scale
			 * with its address-space size.
			 */
			break;
		case DARWIN_UML_EVENT_FAULT:
		{
			unsigned long fault = FAULT_ADDRESS(registers->faultinfo);
			int retry;

			/* A PTE which already grants the access is only missing from
			 * the shadow MMU: replay it and retry without a Linux fault.
			 * Anything else is a real guest page fault, which Linux must
			 * resolve before there is a mapping worth replaying; all but
			 * a handful in a million demand-paging faults are that kind,
			 * and the replay in front of each was wasted.
			 */
			if (fault >= 4096 && uml_darwin_guest_range(fault, 1) &&
			    current_mm_access_granted(fault,
					FAULT_WRITE(registers->faultinfo))) {
				current_mm_force_sync(fault);
				retry = retry_guest_fault(registers, mm_id, fault,
					FAULT_EXECUTE(registers->faultinfo),
					FAULT_WRITE(registers->faultinfo));
				if (retry < 0)
					fatal_userspace(registers, "fault retry", retry);
				if (retry > 0)
					break;
			}
#ifdef CONFIG_UML_X86_64_USERSPACE_ONLY
			registers->faultinfo.error_code |=
				DARWIN_GUEST_X86_PF_USER;
#endif
			segv(registers->faultinfo, UPT_IP(registers), 1,
			     registers, NULL);
			if (fault >= 4096 && uml_darwin_guest_range(fault, 1)) {
				int write = FAULT_WRITE(registers->faultinfo);

				if (current_mm_prefault_host_slot(fault, write) < 0)
					fatal_userspace(registers,
						"host-slot prefault", -1);
				/* A store which Linux just resolved should not take a
				 * second protection fault merely to mark its clean Darwin
				 * shadow dirty.  Grant the now-writable slot before retrying
				 * the instruction.
				 */
				if (write) {
					retry = retry_guest_fault(registers, mm_id,
								  fault, 0, 1);
					if (retry < 0)
						fatal_userspace(registers,
							"resolved write retry", retry);
				}
			}
			break;
		}
		case DARWIN_UML_EVENT_INTERRUPT:
			break;
#ifdef CONFIG_UML_ARM64_SME
		case DARWIN_UML_EVENT_SME_ACCESS:
			/* Storage for the instruction, which the host retries;
			 * a failed allocation has already killed the task. */
			if (uml_arm64_sme_access() == -EINVAL)
				fatal_userspace(registers, "SME access without SME",
						-EINVAL);
			break;
#endif
		case DARWIN_UML_EVENT_FLOATING_POINT_TRAP:
		{
			siginfo_t signal_info = { 0 };
#ifndef CONFIG_UML_X86_64_USERSPACE_ONLY
			unsigned int syndrome =
				(unsigned int)registers->faultinfo.error_code;
#endif

			signal_info.si_signo = SIGFPE;
			signal_info.si_errno = 0;
#ifdef CONFIG_UML_X86_64_USERSPACE_ONLY
			/* #DE from DIV, IDIV or AAM base zero, or an unmasked x87
			 * (#MF) or SIMD (#XM) exception, whose code comes from
			 * the pending flags the host reports as the error code. */
			signal_info.si_code =
				x86_floating_point_signal_code(&registers->faultinfo);
			registers->faultinfo.error_code = 0;
#else
			signal_info.si_code =
				floating_point_signal_code(syndrome);
#endif
			signal_info.si_addr = (void *)UPT_IP(registers);
			registers->is_user = 1;
			block_signals_trace();
			relay_signal(SIGFPE, (struct siginfo *)&signal_info,
				     registers, NULL);
			unblock_signals_trace();
			registers->is_user = 0;
			break;
		}
		case DARWIN_UML_EVENT_ILLEGAL_INSTRUCTION:
		{
			siginfo_t signal_info = { 0 };
			int signal_number = SIGILL;
			int signal_code = ILL_ILLOPC;

			/* UDF and other architecturally undefined instructions are
			 * guest events, not failures of the host dispatcher.  Preserve
			 * the faulting PC so SA_SIGINFO handlers and the saved AArch64
			 * signal context observe the native SIGILL contract.
			 */
			registers->faultinfo.error_code = 0;
			registers->faultinfo.cr2 = UPT_IP(registers);
#ifdef CONFIG_UML_X86_64_USERSPACE_ONLY
			/* x86 #UD, vector 6, which x86 Linux delivers with
			 * ILL_ILLOPN. */
			registers->faultinfo.trap_no = DARWIN_GUEST_X86_TRAP_UD;
			signal_code = DARWIN_GUEST_ILL_ILLOPN;
#else
			registers->faultinfo.trap_no = 0;
#endif
#ifdef CONFIG_UML_ARM64_AARCH32
			if (UPT_AARCH32(registers)) {
				/* The three encodings a debugger plants on an
				 * AArch32 program are breakpoints, as on arm64
				 * Linux; the instructions abi.* makes the kernel
				 * emulate retire here, or raise their own
				 * signal. */
				if (uml_arm64_aarch32_break(registers)) {
					signal_number = SIGTRAP;
					signal_code = TRAP_BRKPT;
				} else {
					int emulated =
						uml_arm64_aarch32_emulate(registers);

					if (emulated == UML_ARM64_A32_SIGNALLED)
						break;
					if (emulated == UML_ARM64_A32_RETIRED) {
						/* A stepped entry ends with the
						 * emulation, as it does for
						 * any retired instruction:
						 * TRAP_TRACE at the next PC. */
						if (!stepping)
							break;
						signal_number = SIGTRAP;
						signal_code = TRAP_TRACE;
						registers->faultinfo.cr2 =
							UPT_IP(registers);
					}
				}
			}
#endif
			signal_info.si_signo = signal_number;
			signal_info.si_errno = 0;
			signal_info.si_code = signal_code;
			signal_info.si_addr = (void *)UPT_IP(registers);
			registers->is_user = 1;
			block_signals_trace();
			relay_signal(signal_number, (struct siginfo *)&signal_info,
				     registers, NULL);
			unblock_signals_trace();
			registers->is_user = 0;
			break;
		}
		case DARWIN_UML_EVENT_DATA_ALIGNMENT:
		{
			siginfo_t signal_info = { 0 };

			/* An alignment exception cannot be repaired by mapping a page.
			 * Preserve the faulting PC and effective data address so a guest
			 * handler can repair or emulate the access before sigreturn. */
			signal_info.si_signo = DARWIN_GUEST_SIGBUS;
			signal_info.si_code = BUS_ADRALN;
			signal_info.si_addr = (void *)FAULT_ADDRESS(registers->faultinfo);
			registers->is_user = 1;
			block_signals_trace();
			relay_signal(DARWIN_GUEST_SIGBUS, (struct siginfo *)&signal_info,
				     registers, NULL);
			unblock_signals_trace();
			registers->is_user = 0;
			break;
		}
		case DARWIN_UML_EVENT_PC_ALIGNMENT:
		{
			siginfo_t signal_info = { 0 };

			/* Match native arm64's PC-alignment exception contract.  The
			 * engine leaves the architectural PC at the misaligned address;
			 * report that address as SIGBUS/BUS_ADRALN without retiring the
			 * instruction at the invalid fetch boundary. */
			registers->faultinfo.error_code = 0;
			registers->faultinfo.cr2 = UPT_IP(registers);
			registers->faultinfo.trap_no = 0;
			signal_info.si_signo = DARWIN_GUEST_SIGBUS;
			signal_info.si_errno = 0;
			signal_info.si_code = BUS_ADRALN;
			signal_info.si_addr = (void *)UPT_IP(registers);
			registers->is_user = 1;
			block_signals_trace();
			relay_signal(DARWIN_GUEST_SIGBUS, (struct siginfo *)&signal_info,
				     registers, NULL);
			unblock_signals_trace();
			registers->is_user = 0;
			break;
		}
		case DARWIN_UML_EVENT_BREAKPOINT:
		{
			siginfo_t signal_info = { 0 };
#ifdef CONFIG_UML_X86_64_USERSPACE_ONLY
			/* The host reports a #DB's DR6 as its error code. */
			unsigned long debug_status =
				(unsigned long)registers->faultinfo.error_code;
#else
			/* A completed single step is the software-step exception,
			 * which native arm64 reports as TRAP_TRACE at the next PC. */
			int stepped = registers->faultinfo.trap_no ==
				DARWIN_GUEST_SOFTWARE_STEP;
#endif

			registers->faultinfo.cr2 = UPT_IP(registers);
#ifdef CONFIG_UML_X86_64_USERSPACE_ONLY
			if (registers->faultinfo.trap_no == 1) {
				/* #DB after an instruction.  As on native Linux, DR6.BS
				 * marks a TF single step, reported as TRAP_TRACE, and
				 * ICEBP leaves DR6 clear and gets TRAP_BRKPT; both name
				 * the next instruction. */
				registers->faultinfo.error_code = 0;
				uml_x86_64_note_debug_status(debug_status);
				signal_info.si_signo = SIGTRAP;
				signal_info.si_errno = 0;
				signal_info.si_code =
					debug_status & DARWIN_GUEST_DR6_BS ?
					TRAP_TRACE : TRAP_BRKPT;
				signal_info.si_addr = (void *)UPT_IP(registers);
			} else if (registers->faultinfo.trap_no == 4 ||
				   registers->faultinfo.trap_no == 5 ||
				   registers->faultinfo.trap_no ==
				   DARWIN_GUEST_X86_TRAP_NP ||
				   registers->faultinfo.trap_no ==
				   DARWIN_GUEST_X86_TRAP_SS ||
				   registers->faultinfo.trap_no == 13) {
				/* #OF from INTO or INT 4, #BR from BOUND, #NP and
				 * #SS from a segment that is not present or a stack
				 * access outside its segment, and a #GP such as RDTSC
				 * under PR_TSC_SIGSEGV reach native userspace with
				 * Linux SI_KERNEL, a name Darwin's signal.h does not
				 * define, and no fault address: #NP and #SS as
				 * SIGBUS and the rest as SIGSEGV.  The host's error
				 * code stays, as the selector a segment fault or a
				 * #GP from INT n names. */
				registers->faultinfo.cr2 = 0;
				signal_info.si_signo =
					registers->faultinfo.trap_no ==
					DARWIN_GUEST_X86_TRAP_NP ||
					registers->faultinfo.trap_no ==
					DARWIN_GUEST_X86_TRAP_SS ?
					DARWIN_GUEST_SIGBUS : SIGSEGV;
				signal_info.si_errno = 0;
				signal_info.si_code = 0x80;
				signal_info.si_addr = NULL;
			} else {
				/* INT3 is the x86 #BP trap.  Native Linux delivers it
				 * as SIGTRAP with SI_KERNEL and no address, which is
				 * how debuggers recognize their own breakpoints. */
				registers->faultinfo.error_code = 0;
				registers->faultinfo.trap_no = 3;
				registers->faultinfo.cr2 = 0;
				signal_info.si_signo = SIGTRAP;
				signal_info.si_errno = 0;
				signal_info.si_code = 0x80;
				signal_info.si_addr = NULL;
			}
#else
			registers->faultinfo.error_code = 0;
			registers->faultinfo.trap_no = 0;
			signal_info.si_signo = SIGTRAP;
			signal_info.si_errno = 0;
			signal_info.si_code = stepped ? TRAP_TRACE : TRAP_BRKPT;
			signal_info.si_addr = (void *)UPT_IP(registers);
#endif
			registers->is_user = 1;
			block_signals_trace();
			relay_signal(signal_info.si_signo,
				     (struct siginfo *)&signal_info,
				     registers, NULL);
			unblock_signals_trace();
			registers->is_user = 0;
			break;
		}
		default:
			os_warn("Darwin: fatal guest event %d at ip 0x%lx\n",
				event, UPT_IP(registers));
			fatal_sigsegv();
		}
		darwin_timer_poll(registers);
		interrupt_end();
		if (!darwin_timers_cooperative()) {
			change_sig(SIGALRM, 1);
			change_sig(SIGALRM, 0);
		}
	}
}
