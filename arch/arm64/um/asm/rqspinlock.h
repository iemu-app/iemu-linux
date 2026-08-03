/* SPDX-License-Identifier: GPL-2.0 */
#ifndef __ASM_UM_ARM64_RQSPINLOCK_H
#define __ASM_UM_ARM64_RQSPINLOCK_H

/* UML has no architectural timer event stream.  The generic resilient
 * queued-spinlock wait loop uses ordinary acquire polling and timeout checks.
 */
#include <asm-generic/rqspinlock.h>

#endif /* __ASM_UM_ARM64_RQSPINLOCK_H */
