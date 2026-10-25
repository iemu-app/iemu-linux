/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_UM_ARM64_MEMORY_H
#define _ASM_UM_ARM64_MEMORY_H

#ifdef CONFIG_UML_ARM64_TAGGED_ADDR_ABI
/*
 * As arm64 Linux: a user address loses its top byte, and an address with
 * bit 55 set keeps it.  The generic untagged_addr_remote() applies.
 */
#define __untagged_addr(addr) \
	((__force __typeof__(addr))sign_extend64((__force u64)(addr), 55))
#define untagged_addr(addr) ({						\
	u64 __addr = (__force u64)(addr);				\
	__addr &= __untagged_addr(__addr);				\
	(__force __typeof__(addr))__addr;				\
})
#else
#define untagged_addr(address) (address)
#define untagged_addr_remote(mm, address) (address)
#endif

#endif
