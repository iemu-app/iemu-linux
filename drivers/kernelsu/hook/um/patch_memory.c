// SPDX-License-Identifier: GPL-2.0-only
/*
 * User-Mode Linux has no fixmap, no kernel page tables to walk and no way to
 * make kernel text or read-only data writable, so nothing is patched. Only
 * the run-time patching features call these, the tracepoint hook and
 * selinux_hide, and User-Mode Linux builds neither.
 */

#include <linux/errno.h>
#include <linux/printk.h>

#include "../patch_memory.h"

unsigned long phys_from_virt(unsigned long addr, int *err)
{
    *err = -EOPNOTSUPP;
    return 0;
}

int ksu_patch_text(void *dst, void *src, size_t len, int flags)
{
    pr_warn_once("KernelSU: kernel text patching is not available on User-Mode Linux\n");
    return -EOPNOTSUPP;
}

void *scan_call_to(void *start, size_t size, void *target)
{
    return NULL;
}
