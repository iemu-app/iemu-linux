// SPDX-License-Identifier: GPL-2.0

#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <stddef.h>
#include <stdint.h>
#include <time.h>
#include <as-layout.h>
#include <asm/unistd.h>
#include <kern_util.h>
#include <longjmp.h>
#include <os.h>
#include <darwin-address-space.h>
#include <skas.h>
#include <smp.h>
#include <sys/mman.h>
#include <sysdep/ptrace.h>
#include "../bridge.h"
#include "../internal.h"

/* The native entrypoint receives the fixed prefix of uml_pt_regs directly.
 * These checks make an ABI drift fail at the kernel compiler rather than at a
 * guest boundary after register state has been reinterpreted. */
_Static_assert(sizeof(unsigned long) == 8, "Darwin UML ABI requires LP64");
_Static_assert(DARWIN_UML_ABI_VERSION == 12U, "unexpected ABI version");
_Static_assert(DARWIN_UML_ABI_FINGERPRINT == 0xefee2a66cbe8be89ULL,
	       "unexpected ABI fingerprint");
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
_Static_assert(offsetof(struct uml_pt_regs, pointer_auth_keys) ==
	      DARWIN_UML_ABI_GUEST_REGISTERS_POINTER_AUTH_KEYS_OFFSET,
	       "pointer-auth ABI offset drift");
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

#define DARWIN_CLONE_VM 0x00000100UL
/* relay_signal consumes Linux signal numbers, not Darwin SIGBUS (10). */
#define DARWIN_GUEST_SIGBUS 7
/* Linux asm-generic/siginfo.h ABI value.  This host-side file includes
 * Darwin's signal.h, where the guest-only SEGV_CPERR name is unavailable. */
#define DARWIN_GUEST_SEGV_CPERR 10
/* Linux asm-generic/siginfo.h values differ from Darwin's floating-point
 * si_code values, so keep the guest ABI numbers explicit at this boundary. */
#define DARWIN_GUEST_FPE_FLTDIV 3
#define DARWIN_GUEST_FPE_FLTOVF 4
#define DARWIN_GUEST_FPE_FLTUND 5
#define DARWIN_GUEST_FPE_FLTRES 6
#define DARWIN_GUEST_FPE_FLTINV 7
#define DARWIN_GUEST_FPE_FLTUNK 14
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

static int reconcile_implicit_stack_quarter(struct uml_pt_regs *registers)
{
	unsigned long stack_pointer = UPT_SP(registers);
	int signal_code;
	int staged;

	staged = darwin_uml_vm_stage_stack(stack_pointer);
	if (staged <= 0)
		return staged;
	/*
	 * The 16 KiB host slot made this otherwise-unmapped 4 KiB stack page
	 * temporarily accessible.  Resolve the Linux write fault now, then let
	 * the runtime merge the bytes staged from the anonymous host quarter
	 * into the newly allocated Linux physical page.
	 */
	if (handle_page_fault(stack_pointer, UPT_IP(registers), 1, 1,
			      &signal_code) < 0) {
		(void)darwin_uml_vm_finish_stack(stack_pointer);
		return -1;
	}
	current_mm_force_sync(stack_pointer);
	return darwin_uml_vm_finish_stack(stack_pointer);
}

static int syscall_snapshots_address_space(struct uml_pt_regs *registers)
{
	/* handle_syscall() copies architectural x8 into uml_pt_regs.syscall,
	 * but this decision must happen before handle_syscall() builds the
	 * child's COW page tables.  Read the current trap's x8 directly rather
	 * than the previous syscall retained in the bookkeeping field.
	 */
	switch (UPT_X(registers, 8)) {
	case __NR_clone:
		/* CLONE_VM (including the usual CLONE_VFORK exec path) shares
		 * the current mm and does not construct COW page tables.  Flushing
		 * and write-protecting every shadow slot in that case only forces the
		 * shared parent/child address space to refault clean pages.
		 */
		return !(UPT_X(registers, 0) & DARWIN_CLONE_VM);
#ifdef __NR_clone3
	case __NR_clone3:
#endif
		/* Linux builds a forked child's COW page tables from the physical
		 * backing pages while the parent's latest userspace writes still
		 * live in Darwin's private 4 KiB shadows.  Snapshot the active mm
		 * before copy_mm() can observe stale heap or stack contents.  This
		 * is harmless for CLONE_VM and keeps clone3 handling independent of
		 * reading its userspace argument structure here.
		 */
		return 1;
	default:
		return 0;
	}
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
		int event;
		int stepping;
		int snapshots_mm;

		/*
		 * This loop is Darwin's user-mode return path.  Cooperative timer or
		 * reschedule handling may have handed the vCPU to this task on a
		 * different pthread while the per-CPU logical IRQ state was masked.
		 * Native entry code and Linux-host UML restore IRQs before executing
		 * user mode; do the equivalent explicitly before both guest execution
		 * and the syscall entry which follows it.
		 */
		darwin_unblock_signals_trace();

		int result = darwin_uml_vm_activate(mm_id == NULL ? 0 :
						    mm_id->darwin_generation);

		if (result < 0)
			fatal_userspace(registers, "VM activation", result);
		current_mm_sync();
		/* The active mapping generation is the process's live address space. Linux
		 * copy_{to,from}_user accesses these same host addresses, and mapping
		 * changes enter the runtime through current_mm_sync().  Rebuilding and
		 * writing every mapped page at each syscall is therefore redundant.
		 * darwin_uml_vm_activate() provides the coherence boundary when the
		 * scheduler changes mm; map/protect/unmap rebuild affected slots.
		 */
		registers->is_user = 1;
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
		stepping = begin_guest_step(registers);
		darwin_ipi_guest_begin();
		event = darwin_uml_enter_guest(registers, registers->fp,
				host_fp_size,
				mm_id == NULL ? 0 : mm_id->darwin_generation,
				&guest_tls);
		darwin_ipi_guest_end();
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
		result = reconcile_implicit_stack_quarter(registers);
		if (result < 0)
			fatal_userspace(registers, "stack-quarter reconciliation",
					result);
		/* Only a syscall event runs a system call.  Signal delivery fails or
		 * restarts an interrupted call by this number, so a fault or an
		 * interrupt must not leave the previous call's number here for it
		 * to act on whatever the return register now holds. */
		UPT_SYSCALL_NR(registers) = -1;
		switch (event) {
		case DARWIN_UML_EVENT_SYSCALL:
			registers->orig_x0 = UPT_X(registers, 0);
			snapshots_mm = syscall_snapshots_address_space(registers);
			if (snapshots_mm && darwin_uml_vm_flush_active() < 0)
				fatal_userspace(registers, "pre-clone VM snapshot", -1);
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
				retry = darwin_uml_vm_retry_fault(fault,
					FAULT_EXECUTE(registers->faultinfo),
					FAULT_WRITE(registers->faultinfo));
				if (retry < 0)
					fatal_userspace(registers, "fault retry", retry);
				/* A 16 KiB host slot can combine writable and Linux-COW
				 * 4 KiB siblings.  Resolve COW eagerly for every writable
				 * sibling before falling back to a breakpoint-guarded store.
				 * Otherwise a large userspace write takes two host exceptions
				 * per instruction even though copying at most three adjacent
				 * Linux pages makes the complete slot safely writable.
				 */
				if (retry == 2) {
					if (current_mm_prefault_host_slot(fault, 1) < 0)
						fatal_userspace(registers,
							"mixed-slot COW prefault", -1);
					retry = darwin_uml_vm_retry_fault(fault, 0, 1);
					if (retry < 0)
						fatal_userspace(registers,
							"mixed-slot write retry", retry);
				}
				if (retry == 2) {
					if (darwin_uml_begin_write_single_step(
						fault, UPT_IP(registers)) <= 0)
						fatal_userspace(registers,
							"post-store breakpoint", -1);
					break;
				}
				if (retry > 0)
					break;
			}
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
				 * the instruction.  Mixed permission slots retain the
				 * hardware post-store breakpoint path.
				 */
				if (write) {
					retry = darwin_uml_vm_retry_fault(fault, 0, 1);
					if (retry < 0)
						fatal_userspace(registers,
							"resolved write retry", retry);
					if (retry == 2 &&
					    darwin_uml_begin_write_single_step(
						fault, UPT_IP(registers)) <= 0)
						fatal_userspace(registers,
							"post-store breakpoint", -1);
				}
			}
			break;
		}
		case DARWIN_UML_EVENT_INTERRUPT:
			break;
		case DARWIN_UML_EVENT_FLOATING_POINT_TRAP:
		{
			siginfo_t signal_info = { 0 };
			unsigned int syndrome =
				(unsigned int)registers->faultinfo.error_code;

			signal_info.si_signo = SIGFPE;
			signal_info.si_errno = 0;
			signal_info.si_code =
				floating_point_signal_code(syndrome);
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

			/* UDF and other architecturally undefined instructions are
			 * guest events, not failures of the host dispatcher.  Preserve
			 * the faulting PC so SA_SIGINFO handlers and the saved AArch64
			 * signal context observe the native SIGILL contract.
			 */
			registers->faultinfo.error_code = 0;
			registers->faultinfo.cr2 = UPT_IP(registers);
			registers->faultinfo.trap_no = 0;
			signal_info.si_signo = SIGILL;
			signal_info.si_errno = 0;
			signal_info.si_code = ILL_ILLOPC;
			signal_info.si_addr = (void *)UPT_IP(registers);
			registers->is_user = 1;
			block_signals_trace();
			relay_signal(SIGILL, (struct siginfo *)&signal_info,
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
		case DARWIN_UML_EVENT_GCS_FAULT:
		{
			siginfo_t signal_info = { 0 };

			/* Match native arm64: guarded-control-stack exceptions report
			 * the faulting instruction address as SEGV_CPERR, not as an
			 * ordinary page fault or an undefined instruction. */
			registers->faultinfo.error_code = 0;
			registers->faultinfo.cr2 = UPT_IP(registers);
			registers->faultinfo.trap_no = 0;
			signal_info.si_signo = SIGSEGV;
			signal_info.si_errno = 0;
			signal_info.si_code = DARWIN_GUEST_SEGV_CPERR;
			signal_info.si_addr = (void *)UPT_IP(registers);
			registers->is_user = 1;
			block_signals_trace();
			relay_signal(SIGSEGV, (struct siginfo *)&signal_info,
				     registers, NULL);
			unblock_signals_trace();
			registers->is_user = 0;
			break;
		}
		case DARWIN_UML_EVENT_BREAKPOINT:
		{
			siginfo_t signal_info = { 0 };

			/* A completed single step is the software-step exception,
			 * which native arm64 reports as TRAP_TRACE at the next PC. */
			int stepped = registers->faultinfo.trap_no ==
				DARWIN_GUEST_SOFTWARE_STEP;

			registers->faultinfo.error_code = 0;
			registers->faultinfo.cr2 = UPT_IP(registers);
			registers->faultinfo.trap_no = 0;
			signal_info.si_signo = SIGTRAP;
			signal_info.si_errno = 0;
			signal_info.si_code = stepped ? TRAP_TRACE : TRAP_BRKPT;
			signal_info.si_addr = (void *)UPT_IP(registers);
			registers->is_user = 1;
			block_signals_trace();
			relay_signal(SIGTRAP, (struct siginfo *)&signal_info,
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
