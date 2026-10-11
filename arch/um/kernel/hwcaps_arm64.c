// SPDX-License-Identifier: GPL-2.0
/*
 * arm64 Linux's names for its hwcaps: the hwcap_str table of
 * arch/arm64/kernel/cpuinfo.c, which the build extracts into hwcap_str.h.
 * /proc/cpuinfo therefore spells and orders every AT_HWCAP and AT_HWCAP2
 * feature exactly as arm64 Linux does, and a name arm64 Linux adds arrives
 * with the kernel that defines it.
 */

#include <linux/kernel.h>
#include <linux/log2.h>
#include <asm/hwcap.h>

#include "um_arch.h"
#include "hwcap_str.h"
#ifdef CONFIG_UML_ARM64_AARCH32
#include "compat_hwcap_str.h"
#endif

const char *uml_arm64_hwcap_name(unsigned int feature)
{
	return feature < ARRAY_SIZE(hwcap_str) ? hwcap_str[feature] : NULL;
}

#ifdef CONFIG_UML_ARM64_AARCH32
const char *uml_arm64_compat_hwcap_name(unsigned int feature)
{
	return feature < ARRAY_SIZE(compat_hwcap_str) ?
		compat_hwcap_str[feature] : NULL;
}

const char *uml_arm64_compat_hwcap2_name(unsigned int feature)
{
	return feature < ARRAY_SIZE(compat_hwcap2_str) ?
		compat_hwcap2_str[feature] : NULL;
}
#endif
