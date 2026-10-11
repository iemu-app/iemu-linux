/* SPDX-License-Identifier: GPL-2.0-only */

#ifndef __UML_ARCH_H__
#define __UML_ARCH_H__

extern void * __init uml_load_file(const char *filename, unsigned long long *size);
extern void * __init uml_load_file_range(const char *filename,
		unsigned long long offset, unsigned long long size);

#ifdef CONFIG_OF
extern void __init uml_dtb_init(void);
#else
static inline void uml_dtb_init(void) { }
#endif

extern int __init read_initrd(void);

#ifdef CONFIG_UML_ARM64
/* arm64 Linux's name for the hwcap numbered as its KERNEL_HWCAP_* constants
 * number them: AT_HWCAP bit n is feature n, AT_HWCAP2 bit n is feature
 * 64 + n.  NULL where arm64 Linux names no feature. */
extern const char *uml_arm64_hwcap_name(unsigned int feature);
#ifdef CONFIG_UML_ARM64_AARCH32
/* The same for an AArch32 task's AT_HWCAP and AT_HWCAP2 bit n. */
extern const char *uml_arm64_compat_hwcap_name(unsigned int feature);
extern const char *uml_arm64_compat_hwcap2_name(unsigned int feature);
#endif
#endif

#endif
