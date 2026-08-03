// SPDX-License-Identifier: GPL-2.0

#include <asm/cpufeatures.h>

/* Kept under the historical name because /proc/cpuinfo UML code shares it. */
const char * const x86_cap_flags[NCAPINTS * 32] = {
	[0] = "fp",
	[1] = "asimd",
	[2] = "aes",
	[3] = "pmull",
	[4] = "sha1",
	[5] = "sha2",
	[6] = "crc32",
	[7] = "sha3",
	[8] = "sha512",
	[9] = "atomics",
};
