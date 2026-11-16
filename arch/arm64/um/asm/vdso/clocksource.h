/* SPDX-License-Identifier: GPL-2.0 */
#ifndef __UM_ARM64_ASM_VDSO_CLOCKSOURCE_H
#define __UM_ARM64_ASM_VDSO_CLOCKSOURCE_H

/* The guest's vDSO (arch/arm64/um/vdso) reads no clock itself: each of its
 * entries is the system call.  Keep a private enum value so the generic time
 * namespace data layout can be built while every UML clocksource continues to
 * publish VDSO_CLOCKMODE_NONE.
 */
#define VDSO_ARCH_CLOCKMODES VDSO_CLOCKMODE_UML

#endif
