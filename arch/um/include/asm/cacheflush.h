#ifndef __UM_ASM_CACHEFLUSH_H
#define __UM_ASM_CACHEFLUSH_H

#include <asm/tlbflush.h>
#define flush_cache_vmap flush_tlb_kernel_range
#ifndef UML_HOST_DARWIN
#define flush_cache_vunmap flush_tlb_kernel_range
#endif

#ifdef UML_HOST_DARWIN
struct mm_struct;
struct vm_area_struct;
struct page;
/*
 * Darwin guests run translated code cached by address. A ptrace,
 * /proc/pid/mem or process_vm_writev() store reaches another process's
 * memory through the kernel's view of the frame, so name that frame to the
 * host, which publishes the change at the frame's holders whatever the
 * process maps at the address by now. An AArch32 cacheflush() changes no
 * frame and is told by address, in a kernel that runs AArch32 tasks.
 */
extern void darwin_flush_icache_user_page(struct vm_area_struct *vma,
					  struct page *page,
					  unsigned long addr, int len);
extern void darwin_flush_icache_remote_user_pages(struct mm_struct *mm,
						  struct page **pages,
						  unsigned long start,
						  unsigned long len);
#define flush_icache_user_page darwin_flush_icache_user_page
#define flush_icache_remote_user_pages darwin_flush_icache_remote_user_pages
#ifdef CONFIG_UML_ARM64_AARCH32
extern void darwin_flush_icache_remote_user_range(struct mm_struct *mm,
						  unsigned long start,
						  unsigned long len);
#define flush_icache_remote_user_range darwin_flush_icache_remote_user_range
#endif

/*
 * x86 userspace runs translated code the host caches by frame, and an x86
 * core would run the bytes a kernel write left in a page-cache or memfd frame
 * a process executes through a mapping that stays in place.  Linux ends such
 * a write with flush_dcache_folio(), so name the frame there: the host
 * publishes it at the frames' holders.  Only a folio some user PTE with
 * guest-code permission was queued for needs the call (PG_arch_1, which no
 * other code here uses), so other file I/O pays a barrier and a bit test.
 */
#define ARCH_IMPLEMENTS_FLUSH_DCACHE_PAGE 1
struct folio;
extern void flush_dcache_folio(struct folio *folio);
#define flush_dcache_folio flush_dcache_folio
extern void flush_dcache_page(struct page *page);

/*
 * With 4 KiB pages on a 16 KiB host, a kernel alias whose host page does not
 * map one aligned group of four consecutive frames is a private copy, and
 * behaves like a virtually indexed cache line toward the other aliases of
 * its frames. See arch_vmap_group_order().
 */
#define ARCH_IMPLEMENTS_FLUSH_KERNEL_VMAP_RANGE 1
extern void flush_kernel_vmap_range(void *vaddr, int size);
extern void invalidate_kernel_vmap_range(void *vaddr, int size);
extern void flush_cache_vunmap(unsigned long start, unsigned long end);
#define flush_cache_vunmap flush_cache_vunmap
#endif

#include <asm-generic/cacheflush.h>
#endif /* __UM_ASM_CACHEFLUSH_H */
