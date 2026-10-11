/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * The code of the AArch32 pages the kernel maps into every 32-bit task: the
 * kuser helpers and the signal-return trampolines.  arm64 Linux assembles
 * them as data with arm64's assembler, since only the A64 kernel is built.
 */
#include "../kernel/kuser32.S"
#include "../kernel/sigreturn32.S"
