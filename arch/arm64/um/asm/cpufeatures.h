/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_UM_ARM64_CPUFEATURES_H
#define _ASM_UM_ARM64_CPUFEATURES_H

#ifdef CONFIG_UML_X86_64_USERSPACE_ONLY
/*
 * This slice's userspace is x86, and /proc/cpuinfo describes the CPU that
 * userspace runs on, so it needs the x86 capability bitmap: the real bit
 * numbering, so the generated capflags.c can name every bit the way x86 Linux
 * names it.  The x86 header is a self-contained list of definitions and pulls
 * in no x86 kernel code.
 */
#include "../../../x86/include/asm/cpufeatures.h"
#else
/* UML exposes no native-kernel capability bitmap to generic kernel code. */
#define NCAPINTS 1
#define NBUGINTS 1
#endif

#endif
