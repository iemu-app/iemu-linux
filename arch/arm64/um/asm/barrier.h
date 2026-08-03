/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_UM_ARM64_BARRIER_H
#define _ASM_UM_ARM64_BARRIER_H

#define mb() asm volatile("dmb ish" : : : "memory")
#define rmb() asm volatile("dmb ishld" : : : "memory")
#define wmb() asm volatile("dmb ishst" : : : "memory")

#define dma_mb() asm volatile("dmb osh" : : : "memory")
#define dma_rmb() asm volatile("dmb oshld" : : : "memory")
#define dma_wmb() asm volatile("dmb oshst" : : : "memory")

#include <asm-generic/barrier.h>

#endif
