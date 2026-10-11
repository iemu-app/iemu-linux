// SPDX-License-Identifier: GPL-2.0

#include <linux/mm.h>
#include <linux/personality.h>
#include <linux/syscalls.h>
#include <asm/aarch32.h>

#ifdef CONFIG_UML_ARM64_AARCH32
/* arm64 Linux's personality(): PER_LINUX32 needs 32-bit EL0. */
SYSCALL_DEFINE1(arm64_personality, unsigned int, personality)
{
	if (personality(personality) == PER_LINUX32 &&
	    !uml_arm64_aarch32_supported())
		return -EINVAL;
	return ksys_personality(personality);
}
#endif

SYSCALL_DEFINE6(mmap, unsigned long, addr, unsigned long, len,
		unsigned long, prot, unsigned long, flags,
		unsigned long, fd, unsigned long, off)
{
	if (off & ~PAGE_MASK)
		return -EINVAL;

	return ksys_mmap_pgoff(addr, len, prot, flags, fd, off >> PAGE_SHIFT);
}
