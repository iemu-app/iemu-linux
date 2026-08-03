/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_UM_ARM64_CPUFEATURE_H
#define _ASM_UM_ARM64_CPUFEATURE_H

/* Host feature probing is performed by the Darwin backend, not alternatives. */
#define cpu_feature_enabled(feature) 0

#endif
