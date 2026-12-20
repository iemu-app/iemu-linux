// SPDX-License-Identifier: GPL-2.0-only
/*
 * System calls the host answers at the SVC.
 *
 * Every system call ends the engine's run: the host saves the task's
 * registers, the kernel runs handle_syscall() and the user-mode return path,
 * and the host enters the guest again.  Reading the time or the task's
 * identity is most of what an Android application calls the kernel for, and
 * native arm64 Linux answers the commonest of those reads in the vDSO without
 * entering the kernel at all.  Here the host asks quick_system_call() at the
 * SVC, still inside the engine's run, and continues the guest with its answer
 * (darwin_uml_static_guest_quick_system_calls()); when the answer is no, the
 * call takes the ordinary path.
 *
 * quick_system_call() runs as current, on its stack, but between two guest
 * instructions: pt_regs still holds the registers of the task's last entry,
 * and the host is in the middle of the engine's run.  It must not sleep,
 * schedule, take a fault, touch user memory or pt_regs, or enter the guest.
 * It answers only where nothing that the ordinary path does around a call is
 * observable:
 *
 *  - no tracer follows the task's system calls, no system call tracepoint is
 *    enabled for it, and it is not single-stepping;
 *  - audit has no rules, so a call that logs nothing leaves no record (every
 *    call answered here logs nothing);
 *  - the task is not under seccomp, or its filters allow the call whatever
 *    its arguments, as their action cache records;
 *  - abi.quick_syscalls is 1 (the default).
 *
 * Each answered call only reads kernel state, through the functions the
 * ordinary call uses.  What it would write to user memory it hands to the
 * host as stores, after the access_ok() check that put_user() makes; the host
 * makes them only if the task can write every byte without a fault, and
 * otherwise the call takes the ordinary path, which faults as it does
 * natively.  So an answer changes nothing in the kernel, and declining it
 * after the fact is always safe.
 */

#include <linux/audit.h>
#include <linux/hrtimer.h>
#include <linux/init.h>
#include <linux/sched.h>
#include <linux/seccomp.h>
#include <linux/smp.h>
#include <linux/sysctl.h>
#include <linux/thread_info.h>
#include <linux/time_namespace.h>
#include <linux/timekeeping.h>
#include <linux/topology.h>
#include <linux/uaccess.h>
#include <asm/syscall.h>
#include <asm/unistd.h>
#include <vdso/time32.h>
#ifdef CONFIG_UML_ARM64_AARCH32
#include <asm/unistd_compat_32.h>
#endif

/* The bridge's struct darwin_uml_quick_system_call and its handler, as
 * kernel code declares them; kernel/common/abi/darwin_uml_abi.h is the
 * canonical form, and the layout below must match it. */
struct darwin_uml_quick_store {
	u64 address;
	u32 size;
	u32 padding;
	u8 bytes[16];
};

struct darwin_uml_quick_system_call {
	u64 number;
	u64 arguments[6];
	u32 aarch32;
	u32 store_count;
	u64 result;
	struct darwin_uml_quick_store stores[2];
};

static_assert(sizeof(struct darwin_uml_quick_store) == 32);
static_assert(offsetof(struct darwin_uml_quick_system_call, result) == 64);
static_assert(offsetof(struct darwin_uml_quick_system_call, stores) == 72);
static_assert(sizeof(struct darwin_uml_quick_system_call) == 136);

typedef int (*darwin_uml_quick_system_call_handler)(
	struct darwin_uml_quick_system_call *call);
extern int darwin_uml_static_guest_quick_system_calls(
	darwin_uml_quick_system_call_handler handler);

#ifdef CONFIG_AUDITSYSCALL
/* kernel/audit.h is private to kernel/.  With no rules a call's audit context
 * stays a dummy unless the call logs a record (__audit_syscall_entry()). */
extern int audit_n_rules;
#endif

/* abi.quick_syscalls: 1 lets the host answer, 0 sends every call the
 * ordinary way. */
static int quick_syscalls = 1;

enum quick_kind {
	QUICK_NONE,
	QUICK_IDENTITY,		/* a call of the table that takes no argument */
	QUICK_CLOCK_GETTIME,
	QUICK_CLOCK_GETTIME32,
	QUICK_CLOCK_GETRES,
	QUICK_CLOCK_GETRES32,
	QUICK_GETTIMEOFDAY,
	QUICK_GETTIMEOFDAY32,
	QUICK_GETCPU,
};

static enum quick_kind quick_native_kind(unsigned long nr)
{
	switch (nr) {
	case __NR_getpid:
	case __NR_getppid:
	case __NR_gettid:
	case __NR_getuid:
	case __NR_geteuid:
	case __NR_getgid:
	case __NR_getegid:
		return QUICK_IDENTITY;
	case __NR_clock_gettime:
		return QUICK_CLOCK_GETTIME;
	case __NR_clock_getres:
		return QUICK_CLOCK_GETRES;
	case __NR_gettimeofday:
		return QUICK_GETTIMEOFDAY;
	case __NR_getcpu:
		return QUICK_GETCPU;
	}
	return QUICK_NONE;
}

#ifdef CONFIG_UML_ARM64_AARCH32
static enum quick_kind quick_compat_kind(unsigned long nr)
{
	switch (nr) {
	case __NR_compat32_getpid:
	case __NR_compat32_getppid:
	case __NR_compat32_gettid:
	case __NR_compat32_getuid:
	case __NR_compat32_geteuid:
	case __NR_compat32_getgid:
	case __NR_compat32_getegid:
	case __NR_compat32_getuid32:
	case __NR_compat32_geteuid32:
	case __NR_compat32_getgid32:
	case __NR_compat32_getegid32:
		return QUICK_IDENTITY;
	case __NR_compat32_clock_gettime64:
		return QUICK_CLOCK_GETTIME;
	case __NR_compat32_clock_gettime:
		return QUICK_CLOCK_GETTIME32;
	case __NR_compat32_clock_getres_time64:
		return QUICK_CLOCK_GETRES;
	case __NR_compat32_clock_getres:
		return QUICK_CLOCK_GETRES32;
	case __NR_compat32_gettimeofday:
		return QUICK_GETTIMEOFDAY32;
	case __NR_compat32_getcpu:
		return QUICK_GETCPU;
	}
	return QUICK_NONE;
}
#endif

/* Whether the ordinary path would do anything observable around the call
 * besides running it. */
static bool quick_call_allowed(int nr)
{
	unsigned long flags = read_thread_flags();

	if (flags & (BIT(TIF_SYSCALL_TRACE) | BIT(TIF_SYSCALL_TRACEPOINT) |
		     BIT(TIF_SINGLESTEP)))
		return false;
#ifdef CONFIG_AUDITSYSCALL
	if ((flags & BIT(TIF_SYSCALL_AUDIT)) && READ_ONCE(audit_n_rules))
		return false;
#endif
	if ((flags & BIT(TIF_SECCOMP)) && !seccomp_cached_allow(nr))
		return false;
	return true;
}

/* The time the clock_gettime() of a clock that only reads the timekeeper
 * returns (posix-timers.c), or false for any other clock. */
static bool quick_clock_time(clockid_t clock, struct timespec64 *ts)
{
	switch (clock) {
	case CLOCK_REALTIME:
		ktime_get_real_ts64(ts);
		return true;
	case CLOCK_MONOTONIC:
		ktime_get_ts64(ts);
		timens_add_monotonic(ts);
		return true;
	case CLOCK_MONOTONIC_RAW:
		ktime_get_raw_ts64(ts);
		timens_add_monotonic(ts);
		return true;
	case CLOCK_REALTIME_COARSE:
		ktime_get_coarse_real_ts64(ts);
		return true;
	case CLOCK_MONOTONIC_COARSE:
		ktime_get_coarse_ts64(ts);
		timens_add_monotonic(ts);
		return true;
	case CLOCK_BOOTTIME:
		ktime_get_boottime_ts64(ts);
		timens_add_boottime(ts);
		return true;
	case CLOCK_TAI:
		ktime_get_clocktai_ts64(ts);
		return true;
	}
	return false;
}

/* The resolution the clock_getres() of the same clocks returns. */
static bool quick_clock_resolution(clockid_t clock, struct timespec64 *ts)
{
	switch (clock) {
	case CLOCK_REALTIME:
	case CLOCK_MONOTONIC:
	case CLOCK_MONOTONIC_RAW:
	case CLOCK_BOOTTIME:
	case CLOCK_TAI:
		ts->tv_sec = 0;
		ts->tv_nsec = hrtimer_resolution;
		return true;
	case CLOCK_REALTIME_COARSE:
	case CLOCK_MONOTONIC_COARSE:
		*ts = ktime_to_timespec64(KTIME_LOW_RES);
		return true;
	}
	return false;
}

/* Hands the host a store of the call, if put_user() of it would pass
 * access_ok(); the address is the one the kernel's access would use. */
static bool quick_store(struct darwin_uml_quick_system_call *call,
			unsigned long address, const void *bytes, u32 size)
{
	struct darwin_uml_quick_store *store;

	if (call->store_count >= ARRAY_SIZE(call->stores) ||
	    size > sizeof(store->bytes) ||
	    !access_ok((const void __user *)address, size))
		return false;
#ifdef CONFIG_UML_ARM64_TAGGED_ADDR_ABI
	if (test_thread_flag(TIF_TAGGED_ADDR))
		address = untagged_addr(address);
#endif
	store = &call->stores[call->store_count++];
	store->address = address;
	store->size = size;
	store->padding = 0;
	memcpy(store->bytes, bytes, size);
	return true;
}

static bool quick_timespec(struct darwin_uml_quick_system_call *call,
			   unsigned long address, const struct timespec64 *ts)
{
	struct __kernel_timespec kts = {
		.tv_sec = ts->tv_sec,
		.tv_nsec = ts->tv_nsec,
	};

	return quick_store(call, address, &kts, sizeof(kts));
}

static bool quick_timespec32(struct darwin_uml_quick_system_call *call,
			     unsigned long address,
			     const struct timespec64 *ts)
{
	struct old_timespec32 ts32 = {
		.tv_sec = ts->tv_sec,
		.tv_nsec = ts->tv_nsec,
	};

	return quick_store(call, address, &ts32, sizeof(ts32));
}

static int quick_system_call(struct darwin_uml_quick_system_call *call)
{
	const sys_call_ptr_t *table = sys_call_table;
	unsigned long nr = call->number;
	enum quick_kind kind;
	struct timespec64 ts;
	unsigned int cpu;
	unsigned int node;

	if (call->aarch32 != (syscall_get_arch(current) == AUDIT_ARCH_ARM))
		return 0;
	if (call->aarch32) {
#ifdef CONFIG_UML_ARM64_AARCH32
		table = compat_sys_call_table;
		kind = quick_compat_kind(nr);
#else
		return 0;
#endif
	} else {
		kind = quick_native_kind(nr);
	}
	if (kind == QUICK_NONE || !READ_ONCE(quick_syscalls) ||
	    !quick_call_allowed(nr))
		return 0;

	call->store_count = 0;
	call->result = 0;
	switch (kind) {
	case QUICK_IDENTITY:
		call->result = (*table[nr])(0, 0, 0, 0, 0, 0);
		return 1;
	case QUICK_CLOCK_GETTIME:
		return quick_clock_time(call->arguments[0], &ts) &&
		       quick_timespec(call, call->arguments[1], &ts);
	case QUICK_CLOCK_GETTIME32:
		return quick_clock_time(call->arguments[0], &ts) &&
		       quick_timespec32(call, call->arguments[1], &ts);
	case QUICK_CLOCK_GETRES:
		return quick_clock_resolution(call->arguments[0], &ts) &&
		       (!call->arguments[1] ||
			quick_timespec(call, call->arguments[1], &ts));
	case QUICK_CLOCK_GETRES32:
		return quick_clock_resolution(call->arguments[0], &ts) &&
		       (!call->arguments[1] ||
			quick_timespec32(call, call->arguments[1], &ts));
	case QUICK_GETTIMEOFDAY:
		if (call->arguments[0]) {
			struct __kernel_old_timeval tv;

			ktime_get_real_ts64(&ts);
			tv.tv_sec = ts.tv_sec;
			tv.tv_usec = ts.tv_nsec / 1000;
			if (!quick_store(call, call->arguments[0], &tv,
					 sizeof(tv)))
				return 0;
		}
		return !call->arguments[1] ||
		       quick_store(call, call->arguments[1], &sys_tz,
				   sizeof(sys_tz));
	case QUICK_GETTIMEOFDAY32:
		if (call->arguments[0]) {
			struct old_timeval32 tv;

			ktime_get_real_ts64(&ts);
			tv.tv_sec = ts.tv_sec;
			tv.tv_usec = ts.tv_nsec / 1000;
			if (!quick_store(call, call->arguments[0], &tv,
					 sizeof(tv)))
				return 0;
		}
		return !call->arguments[1] ||
		       quick_store(call, call->arguments[1], &sys_tz,
				   sizeof(sys_tz));
	case QUICK_GETCPU:
		cpu = raw_smp_processor_id();
		node = cpu_to_node(cpu);
		return (!call->arguments[0] ||
			quick_store(call, call->arguments[0], &cpu,
				    sizeof(cpu))) &&
		       (!call->arguments[1] ||
			quick_store(call, call->arguments[1], &node,
				    sizeof(node)));
	case QUICK_NONE:
		break;
	}
	return 0;
}

static const struct ctl_table quick_syscalls_table[] = {
	{
		.procname	= "quick_syscalls",
		.data		= &quick_syscalls,
		.maxlen		= sizeof(int),
		.mode		= 0644,
		.proc_handler	= proc_dointvec_minmax,
		.extra1		= SYSCTL_ZERO,
		.extra2		= SYSCTL_ONE,
	},
};

static int __init quick_syscalls_init(void)
{
	register_sysctl_init("abi", quick_syscalls_table);
	return darwin_uml_static_guest_quick_system_calls(quick_system_call);
}
core_initcall(quick_syscalls_init);
