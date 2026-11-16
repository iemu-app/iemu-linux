/* SPDX-License-Identifier: GPL-2.0 */
#include <linux/init.h>

	__INITDATA

	.globl	uml_arm64_vdso_start
	.globl	uml_arm64_vdso_end
	.balign	8
uml_arm64_vdso_start:
	.incbin "arch/arm64/um/vdso/vdso.so"
uml_arm64_vdso_end:

	__FINIT
