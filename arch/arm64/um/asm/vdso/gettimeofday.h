/* SPDX-License-Identifier: GPL-2.0 */
#ifndef __UM_ARM64_ASM_VDSO_GETTIMEOFDAY_H
#define __UM_ARM64_ASM_VDSO_GETTIMEOFDAY_H

#include <uapi/linux/time.h>

/* arm64 UML does not install executable guest vDSO code.  These fallbacks
 * satisfy the generic time-data contract used by time namespaces; any future
 * guest vDSO must replace them with the normal translated syscall gateway.
 */
static __always_inline u64 __arch_get_hw_counter(
	s32 clock_mode, const struct vdso_time_data *vd)
{
	(void)clock_mode;
	(void)vd;
	return 0;
}

static __always_inline long clock_gettime_fallback(
	clockid_t clock, struct __kernel_timespec *time)
{
	(void)clock;
	(void)time;
	return -38;
}

static __always_inline long gettimeofday_fallback(
	struct __kernel_old_timeval *time, struct timezone *zone)
{
	(void)time;
	(void)zone;
	return -38;
}

static __always_inline long clock_getres_fallback(
	clockid_t clock, struct __kernel_timespec *resolution)
{
	(void)clock;
	(void)resolution;
	return -38;
}

#endif
