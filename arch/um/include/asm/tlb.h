/* SPDX-License-Identifier: GPL-2.0 */
#ifndef __UM_TLB_H
#define __UM_TLB_H

#include <linux/mm.h>

#include <asm/tlbflush.h>
#include <asm/cacheflush.h>
#include <asm-generic/tlb.h>

#ifdef UML_HOST_DARWIN
/* Darwin range invalidation quiesces every executor for the generation and
 * advances the mapping epoch before it returns.  Concurrent mmu-gather users
 * therefore retain the precise range they collected instead of converting it
 * to a generation-wide flush that would discard the software-MMU working set.
 */
#define arch_tlb_flush_nested_requires_fullmm(tlb) false
#endif

#endif
