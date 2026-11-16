/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * The .note sections of the vDSO, in its PT_NOTE: the kernel version, as
 * arm64 Linux's vDSO states it, which glibc reads as the kernel's ABI level.
 */

#include <linux/uts.h>
#include <linux/version.h>
#include <linux/elfnote.h>
#include <linux/build-salt.h>

ELFNOTE_START(Linux, 0, "a")
	.long LINUX_VERSION_CODE
ELFNOTE_END

BUILD_SALT
