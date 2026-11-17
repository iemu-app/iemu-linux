// SPDX-License-Identifier: GPL-2.0
/*
 * Copyright (C) 2000 - 2007 Jeff Dike (jdike@{addtoit,linux.intel}.com)
 */

#include <linux/fs.h>
#include <linux/magic.h>
#include <linux/mm.h>
#include <linux/module.h>
#include <linux/pagemap.h>
#include <linux/sched/signal.h>
#include <linux/string.h>
#include <linux/uaccess.h>

#include <asm/image_window.h>
#include <asm/tlbflush.h>
#include <asm/cacheflush.h>
#include <asm/mmu_context.h>
#include <as-layout.h>
#include <mem_user.h>
#include <os.h>
#include <skas.h>
#include <kern_util.h>
#ifdef UML_HOST_DARWIN
#include <darwin-address-space.h>
#endif

struct vm_ops {
	struct mm_id *mm_idp;
	struct mm_struct *mm;

	int (*mmap)(struct mm_id *mm_idp,
		    unsigned long virt, unsigned long len, int prot,
		    int phys_fd, unsigned long long offset);
	int (*unmap)(struct mm_id *mm_idp,
		     unsigned long virt, unsigned long len);
#ifdef UML_HOST_DARWIN
	/* A walk of a user mm ends its host batch after @budget PTEs and leaves
	 * the address of the next one in @resume.  Zero walks without a bound.
	 */
	unsigned int budget;
	unsigned long resume;
	/* The user PTEs [run_start, run_end) that one host call will carry:
	 * all absent when @run_prot is negative, otherwise mapping consecutive
	 * offsets of @run_fd from @run_offset with @run_prot.
	 */
	unsigned long run_start;
	unsigned long run_end;
	unsigned long long run_offset;
	int run_fd;
	int run_prot;
#endif
};

#ifdef UML_HOST_DARWIN
/*
 * How many PTEs one host batch of a user mm carries.  The host rejects a batch
 * when any invalidation of the generation arrives before it ends, and after a
 * fork or an exec the pending range is the whole address space.  Walked in one
 * batch, that loses to the first sibling which unmaps, remaps or breaks a
 * copy-on-write anywhere, and a walk which starts over each time never ends
 * while they keep at it: binder traffic held a system_server thread here for
 * 84 seconds, its CPU's timer and the RCU grace-period thread behind it.  A
 * batch of this size takes tens of microseconds, and a rejected one is walked
 * again alone.  The walker checkpoints after every batch it fills and after
 * every sixteenth it loses; a fault's batch is a page or four, and its retry
 * costs less than the checkpoint would.
 */
#define UML_TLB_SYNC_BATCH_PAGES 64U
#define UML_TLB_SYNC_BATCH_FULL 1
#define UML_TLB_SYNC_REJECTS_PER_CHECKPOINT 16U

static spinlock_t *darwin_pte_lockptr(struct mm_struct *mm, pmd_t *pmd)
{
	/*
	 * pagetable_pte_ctor() deliberately does not allocate a split PTE lock
	 * for init_mm.  Kernel page tables use the mm-wide lock instead.  This
	 * distinction is invisible while spinlock_t fits inside struct ptdesc,
	 * but becomes mandatory when lockdep stores the split lock separately.
	 */
	if (mm == &init_mm)
		return &mm->page_table_lock;
	return pte_lockptr(mm, pmd);
}

#define DARWIN_VMA_EXEC		(1U << 0)
#define DARWIN_VMA_WRITABLE	(1U << 1)

/*
 * The VMA's protection of the Linux page at @address, from the one lookup
 * a user PTE needs.  The complete page-table walk holds mmap_read_lock().
 * Looking up only the current Linux page avoids the four-quarter bookkeeping
 * that was needed when a 4 KiB guest shared a 16 KiB Darwin VM slot.
 */
static unsigned int darwin_vma_protection(const struct vm_area_struct *vma)
{
	unsigned int protection = 0;

	if (vma->vm_flags & VM_EXEC)
		protection |= DARWIN_VMA_EXEC;
	if (vma->vm_flags & VM_WRITE)
		protection |= DARWIN_VMA_WRITABLE;
	return protection;
}

/*
 * Whether the page @pteval names cannot change while any mapping of it
 * exists: an up-to-date page-cache page of a file on EROFS.  The file system
 * is read-only, and a write through a private mapping copies the page first,
 * which leaves that mapping on an anonymous page.  The host shares what it
 * verified about the bytes of such a page between address spaces and about
 * no other.  A page of the system image itself (asm/image_window.h) is such a
 * page without a page cache.  The default is false: kernel mappings, absent or
 * special PTEs, anonymous pages, any other file system and DAX.
 *
 * The caller holds the page-table lock of @pteval and the mmap lock for
 * reading, and the decision is made from the PTE it read under that lock,
 * so the fact travels with the very mapping it describes.  Nothing here may
 * sleep.
 */
static bool darwin_pte_immutable(struct vm_area_struct *vma,
				 unsigned long address, pte_t pteval)
{
	struct address_space *mapping;
	struct folio *folio;
	struct page *page;
	struct inode *inode;

	if (!pte_exec(pteval))
		return false;
	page = vm_normal_page(vma, address, pteval);
	if (page == NULL)
		return false;
	if (uml_image_window_has(page_to_pfn(page)))
		return true;
	folio = page_folio(page);
	if (folio_test_anon(folio) || !folio_test_uptodate(folio))
		return false;
	mapping = folio_mapping(folio);
	if (mapping == NULL)
		return false;
	inode = mapping->host;
	return inode != NULL && inode->i_sb->s_magic == EROFS_SUPER_MAGIC_V1 &&
	       !IS_DAX(inode);
}

/*
 * What the host needs to know of a present user PTE besides the PTE itself,
 * from one VMA lookup under the page-table lock: the VMA's protection and
 * whether the page is immutable.  Both stay zero for a kernel mapping, an
 * absent PTE, and an address no VMA covers.
 */
static void darwin_pte_facts(struct mm_struct *mm, unsigned long address,
			     pte_t pteval, unsigned int *vma_protection,
			     bool *immutable)
{
	struct vm_area_struct *vma;

	*vma_protection = 0;
	*immutable = false;
	if (mm == &init_mm || !pte_present(pteval))
		return;
	vma = find_vma(mm, address);
	if (vma == NULL || vma->vm_start > address)
		return;
	*vma_protection = darwin_vma_protection(vma);
	*immutable = darwin_pte_immutable(vma, address, pteval);
}

/*
 * Add Darwin's guest bits to generic UML's host protection.  A kernel page
 * keeps generic UML's host execute bit, which Darwin applies to a whole VM
 * slot.  A user page takes both bits from its VMA, whose execute state is
 * metadata used only to decide which guest pages need translation.  The
 * immutable fact is meaningful only for a page that is guest code and
 * executable, and is added to no other.
 */
static inline int darwin_guest_protection(struct mm_struct *mm, int prot,
					  int x, unsigned int vma_protection,
					  bool immutable)
{
	if (mm == &init_mm)
		return x ? prot | UM_PROT_GUEST_CODE : prot;
	if (vma_protection & DARWIN_VMA_EXEC) {
		prot |= UM_PROT_GUEST_CODE;
		if (x && immutable)
			prot |= UM_PROT_GUEST_IMMUTABLE;
	}
	if (vma_protection & DARWIN_VMA_WRITABLE)
		prot |= UM_PROT_GUEST_WRITABLE;
	return prot;
}

/*
 * Mark the folio of @pfn as one a translation may exist for, before the host
 * maps it with guest-code permission.  The bit stays until the folio is
 * freed, so a stale mark costs one more call and never a missed one.  The
 * barrier pairs with flush_dcache_folio()'s: a writer that finds the bit
 * clear ran before this mark, so the host's later fetch reads its bytes.  The
 * barrier follows a set bit too, as another mapper's mark may not have
 * completed its barrier.
 */
static void darwin_mark_guest_code_folio(unsigned long pfn)
{
	struct folio *folio;

	if (!pfn_valid(pfn))
		return;
	folio = page_folio(pfn_to_page(pfn));
	if (!test_bit(PG_arch_1, folio_flags(folio, 0)))
		set_bit(PG_arch_1, folio_flags(folio, 0));
	smp_mb();
}
#endif

static int kern_map(struct mm_id *mm_idp,
		    unsigned long virt, unsigned long len, int prot,
		    int phys_fd, unsigned long long offset)
{
	/* TODO: Why is executable needed to be always set in the kernel? */
	return os_map_memory((void *)virt, phys_fd, offset, len,
			     prot & UM_PROT_READ, prot & UM_PROT_WRITE,
			     1);
}

static int kern_unmap(struct mm_id *mm_idp,
		      unsigned long virt, unsigned long len)
{
	return os_unmap_memory((void *)virt, len);
}

#ifdef UML_HOST_DARWIN
/*
 * A kernel PTE whose host mapping has been applied loses _PAGE_NEEDSYNC, and
 * a kernel-range walk applies only PTEs that carry it.  A vmalloc purge
 * flushes the whole span between the areas it frees, which mostly holds live
 * mappings the host already has, and the walk leaves those alone.  The bit is
 * cleared only while the PTE still holds the applied value: a writer that
 * changed it meanwhile has set the bit again, as set_pte() and pte_clear()
 * always do, and the flush that writer publishes applies the new value.  User
 * PTEs keep the bit; their walk does not read it.
 */
static void darwin_init_mm_pte_applied(pte_t *pte, pte_t applied)
{
	unsigned long value = pte_val(applied);

	if (value & _PAGE_NEEDSYNC)
		(void)try_cmpxchg(&pte_val(*pte), &value,
				  value & ~_PAGE_NEEDSYNC);
}

/*
 * The exact repair of a kernel-address fault applies the faulting page even
 * when its PTE says the host already has it.
 */
void um_tlb_force_kernel_page(unsigned long page)
{
	unsigned long value;
	pgd_t *pgd;
	p4d_t *p4d;
	pud_t *pud;
	pmd_t *pmd;
	pte_t *pte;

	page &= PAGE_MASK;
	pgd = pgd_offset_k(page);
	if (pgd_none(*pgd))
		goto mark;
	p4d = p4d_offset(pgd, page);
	if (p4d_none(*p4d))
		goto mark;
	pud = pud_offset(p4d, page);
	if (pud_none(*pud))
		goto mark;
	pmd = pmd_offset(pud, page);
	if (pmd_none(*pmd))
		goto mark;
	pte = pte_offset_kernel(pmd, page);
	value = READ_ONCE(pte_val(*pte));
	while (!(value & _PAGE_NEEDSYNC) &&
	       !try_cmpxchg(&pte_val(*pte), &value, value | _PAGE_NEEDSYNC))
		;
mark:
	um_tlb_mark_sync(&init_mm, page, page + PAGE_SIZE);
}
#endif

#ifdef UML_HOST_DARWIN
#define DARWIN_HOST_PAGE_SIZE	(16UL * 1024)

static_assert(PAGE_SIZE == 4096);
static_assert(DARWIN_HOST_PAGE_SIZE == 4 * PAGE_SIZE);
static_assert(PTRS_PER_PTE % 4 == 0);
static_assert(PMD_SIZE % DARWIN_HOST_PAGE_SIZE == 0);

static int darwin_init_mm_pte_prot(pte_t pteval)
{
	int r = pte_read(pteval);
	int w = pte_write(pteval);
	int x = pte_exec(pteval);
	int prot;

	if (!pte_young(pteval)) {
		r = 0;
		w = 0;
	} else if (!pte_dirty(pteval)) {
		w = 0;
	}
	prot = (r ? UM_PROT_READ : 0) |
	       (w ? UM_PROT_WRITE : 0) |
	       (x ? UM_PROT_EXEC : 0);
	return darwin_guest_protection(&init_mm, prot, x, 0, false);
}

static int darwin_map_init_mm_pte(struct vm_ops *ops,
				  unsigned long addr, pte_t pteval)
{
	unsigned long phys = pte_val(pteval) & PAGE_MASK;
	__u64 offset;
	int fd = phys_mapping(phys, &offset);

	return ops->mmap(ops->mm_idp, addr, PAGE_SIZE,
			 darwin_init_mm_pte_prot(pteval), fd, offset);
}

/*
 * A slot is congruent when its four PTEs map four consecutive frames of one
 * backing, starting at a 16 KiB boundary of that backing, with one accessible
 * protection. The host then maps the slot as one shared host page: the same
 * memory the linear map, user mappings and devices reach, with no private
 * copy to keep in step. pte_read() is false for every kernel PTE, which lacks
 * _PAGE_USER, but a present kernel page is always readable.
 */
static bool darwin_init_mm_slot_congruent(const pte_t *snapshots, int *fd_out,
					  __u64 *offset_out, int *prot_out)
{
	unsigned long phys = pte_val(snapshots[0]) & PAGE_MASK;
	__u64 offset;
	__u64 last_offset;
	unsigned int index;
	int prot;
	int fd;

	if (!pte_present(snapshots[0]) ||
	    (phys & (DARWIN_HOST_PAGE_SIZE - 1)))
		return false;
	prot = darwin_init_mm_pte_prot(snapshots[0]);
	if (!(prot & (UM_PROT_READ | UM_PROT_WRITE)))
		return false;
	for (index = 1; index < 4; ++index)
		if (!pte_present(snapshots[index]) ||
		    (pte_val(snapshots[index]) & PAGE_MASK) !=
			    phys + index * PAGE_SIZE ||
		    darwin_init_mm_pte_prot(snapshots[index]) != prot)
			return false;
	fd = phys_mapping(phys, &offset);
	if (fd < 0 || (offset & (DARWIN_HOST_PAGE_SIZE - 1)) ||
	    phys_mapping(phys + 3 * PAGE_SIZE, &last_offset) != fd ||
	    last_offset != offset + 3 * PAGE_SIZE)
		return false;
	*fd_out = fd;
	*offset_out = offset;
	*prot_out = prot;
	return true;
}

static int darwin_apply_init_mm_slot(struct vm_ops *ops, unsigned long addr,
				     const pte_t *snapshots)
{
	unsigned int index;
	__u64 offset;
	int prot;
	int ret;
	int fd;

	/* A congruent slot needs no shadow: map it as one shared host page.
	 * The host publishes the dirty quarters of a shadow it replaces, and
	 * stores that reach that shadow meanwhile wait for the shared page.
	 * Kernel aliases stay data-only, as the shadows they replace were.
	 */
	if (darwin_init_mm_slot_congruent(snapshots, &fd, &offset, &prot))
		return os_map_memory((void *)addr, fd, offset,
				     DARWIN_HOST_PAGE_SIZE, 1,
				     prot & UM_PROT_WRITE, 0);
	for (index = 0; index < 4; ++index)
		if (pte_present(snapshots[index]))
			break;
	if (index == 4)
		return ops->unmap(ops->mm_idp, addr, DARWIN_HOST_PAGE_SIZE);

	/* Flush every dirty quarter in the existing 16 KiB shadow before a newly
	 * present quarter is loaded from the same backing. This call never removes
	 * a mapping; an error leaves the whole slot unapplied for retry.
	 */
	ret = os_drop_memory((void *)addr, DARWIN_HOST_PAGE_SIZE);
	if (ret)
		return ret;

	/* Install every present quarter before removing any absent one. A kernel
	 * thread can execute from this slot while the logical update is applied;
	 * keeping at least one intended mapping live prevents a transient 16 KiB
	 * host hole during moves between quarters.
	 */
	for (index = 0; index < 4; ++index) {
		if (!pte_present(snapshots[index]))
			continue;
		ret = darwin_map_init_mm_pte(ops, addr + index * PAGE_SIZE,
					      snapshots[index]);
		if (ret)
			return ret;
	}
	for (index = 0; index < 4; ++index) {
		if (pte_present(snapshots[index]))
			continue;
		ret = ops->unmap(ops->mm_idp, addr + index * PAGE_SIZE,
				 PAGE_SIZE);
		if (ret)
			return ret;
	}
	return 0;
}

static noinline int update_init_mm_pte_slot(pmd_t *pmd,
					     unsigned long addr,
					     struct vm_ops *ops)
{
	pte_t snapshots[4];
	pte_t *pte;
	spinlock_t *ptl;
	unsigned int index;
	int ret;

	if (WARN_ON_ONCE(ops->mm != &init_mm ||
			 (addr & (DARWIN_HOST_PAGE_SIZE - 1))))
		return -EINVAL;

	/* A 16 KiB-aligned group of four PTEs cannot cross either a PTE page or a
	 * PMD boundary. Read every PTE before any host operation, then release the
	 * page-table lock before the potentially sleeping host calls. Generic
	 * vmalloc writers can update these PTEs without this lock, so the four
	 * values are not claimed to be one atomic snapshot. Such a writer publishes
	 * its pending range after updating the PTEs, so the serialized later walk
	 * reapplies the completed state instead of losing the newer change. The
	 * exact fault repair separately republishes a page when host access faults.
	 */
	pte = pte_offset_kernel(pmd, addr);
	ptl = darwin_pte_lockptr(&init_mm, pmd);
	spin_lock(ptl);
	for (index = 0; index < ARRAY_SIZE(snapshots); ++index)
		snapshots[index] = ptep_get(pte + index);
	spin_unlock(ptl);

	/* The host already has a slot none of whose quarters changed. */
	for (index = 0; index < ARRAY_SIZE(snapshots); ++index)
		if (pte_needsync(snapshots[index]))
			break;
	if (index == ARRAY_SIZE(snapshots))
		return 0;
	ret = darwin_apply_init_mm_slot(ops, addr, snapshots);
	if (!ret)
		for (index = 0; index < ARRAY_SIZE(snapshots); ++index)
			darwin_init_mm_pte_applied(pte + index,
						   snapshots[index]);
	return ret;
}

/*
 * Linux's kernel-alias cache maintenance for a host-private slot. Callers
 * that share a vmalloc or vmap alias with another alias of the same frames
 * (a user mapping, the linear map, a device) bracket their accesses with
 * these, as on a virtually indexed cache. A congruent slot is the shared
 * memory itself and needs neither.
 */
static bool darwin_kernel_slot_private(unsigned long slot)
{
	pte_t snapshots[4];
	unsigned int index;
	__u64 offset;
	pgd_t *pgd;
	p4d_t *p4d;
	pud_t *pud;
	pmd_t *pmd;
	pte_t *pte;
	int prot;
	int fd;

	pgd = pgd_offset_k(slot);
	if (pgd_none(*pgd))
		return false;
	p4d = p4d_offset(pgd, slot);
	if (p4d_none(*p4d))
		return false;
	pud = pud_offset(p4d, slot);
	if (pud_none(*pud))
		return false;
	pmd = pmd_offset(pud, slot);
	if (pmd_none(*pmd))
		return false;
	pte = pte_offset_kernel(pmd, slot);
	for (index = 0; index < ARRAY_SIZE(snapshots); ++index)
		snapshots[index] = ptep_get(pte + index);
	return !darwin_init_mm_slot_congruent(snapshots, &fd, &offset, &prot);
}

static void darwin_flush_private_slots(unsigned long start,
				       unsigned long end)
{
	unsigned long slot = start & ~(DARWIN_HOST_PAGE_SIZE - 1);

	for (; slot < end; slot += DARWIN_HOST_PAGE_SIZE)
		if (darwin_kernel_slot_private(slot))
			WARN_ON_ONCE(os_drop_memory((void *)slot,
						    DARWIN_HOST_PAGE_SIZE));
}

void flush_kernel_vmap_range(void *vaddr, int size)
{
	if (size <= 0 || !is_vmalloc_or_module_addr(vaddr))
		return;
	darwin_flush_private_slots((unsigned long)vaddr,
				   (unsigned long)vaddr + size);
}
EXPORT_SYMBOL(flush_kernel_vmap_range);

void invalidate_kernel_vmap_range(void *vaddr, int size)
{
	unsigned long page = (unsigned long)vaddr & PAGE_MASK;
	unsigned long end = (unsigned long)vaddr + size;

	if (size <= 0 || !is_vmalloc_or_module_addr(vaddr))
		return;
	for (; page < end; page += PAGE_SIZE)
		if (darwin_kernel_slot_private(page &
					       ~(DARWIN_HOST_PAGE_SIZE - 1)))
			WARN_ON_ONCE(darwin_uml_vm_sync_from_backing(page));
}
EXPORT_SYMBOL(invalidate_kernel_vmap_range);

/*
 * Linux calls this before it clears the PTEs of a vmalloc, vmap or
 * vm_map_ram range, as a virtually indexed cache needs: the frames may be
 * read through the linear map, or freed, as soon as it returns. Write the
 * range's private slots back to their frames here. Leaving their stores to
 * the host unmap of a later purge would show stale frames meanwhile and
 * then publish the stores over frames that may have been reused.
 */
void flush_cache_vunmap(unsigned long start, unsigned long end)
{
	darwin_flush_private_slots(start, end);
	flush_tlb_kernel_range(start, end);
}

static noinline int update_init_mm_pte_range(pmd_t *pmd,
					      unsigned long addr,
					      unsigned long end,
					      struct vm_ops *ops)
{
	int ret = 0;

	if (WARN_ON_ONCE(ops->mm != &init_mm || end <= addr ||
			 ((addr | end) & (DARWIN_HOST_PAGE_SIZE - 1))))
		return -EINVAL;
	for (; addr < end && !ret; addr += DARWIN_HOST_PAGE_SIZE)
		ret = update_init_mm_pte_slot(pmd, addr, ops);
	return ret;
}
#endif

void report_enomem(void)
{
	printk(KERN_ERR "UML ran out of memory on the host side! "
			"This can happen due to a memory limitation or "
			"vm.max_map_count has been reached.\n");
}

#ifdef UML_HOST_DARWIN
/* Send the pending run of user PTEs, if any, as one host call. */
static int darwin_send_pte_run(struct vm_ops *ops)
{
	unsigned long start = ops->run_start;
	unsigned long length = ops->run_end - start;

	if (length == 0)
		return 0;
	ops->run_end = start;
	if (ops->run_prot < 0)
		return ops->unmap(ops->mm_idp, start, length);
	return ops->mmap(ops->mm_idp, start, length, ops->run_prot,
			 ops->run_fd, ops->run_offset);
}

/*
 * Add the user PTE at @addr to the pending run, or send the run and start a
 * new one; a negative @prot is an absent PTE. A walk otherwise makes one
 * host call per page, and most of its unmaps come in long runs of empty PTEs.
 */
static int darwin_queue_pte(struct vm_ops *ops, unsigned long addr, int prot,
			    int fd, unsigned long long offset)
{
	int ret;

	if (ops->run_end != ops->run_start && ops->run_end == addr &&
	    ops->run_prot == prot &&
	    (prot < 0 || (ops->run_fd == fd &&
			  ops->run_offset + (addr - ops->run_start) == offset))) {
		ops->run_end += PAGE_SIZE;
		return 0;
	}
	ret = darwin_send_pte_run(ops);
	if (ret)
		return ret;
	ops->run_start = addr;
	ops->run_end = addr + PAGE_SIZE;
	ops->run_prot = prot;
	ops->run_fd = fd;
	ops->run_offset = offset;
	return 0;
}
#endif

static inline int update_pte_range(pmd_t *pmd, unsigned long addr,
				   unsigned long end,
				   struct vm_ops *ops)
{
	pte_t *pte;
	int ret = 0;
#ifdef UML_HOST_DARWIN
	spinlock_t *ptl;
#else
	pte = pte_offset_kernel(pmd, addr);
#endif
#ifdef UML_HOST_DARWIN
	if (unlikely(ops->mm == &init_mm))
		return update_init_mm_pte_range(pmd, addr, end, ops);
	/* A run never outlives this PMD's walk: a walk that stops early is
	 * walked again from its start.
	 */
	ops->run_end = ops->run_start;
#endif
	do {
#ifdef UML_HOST_DARWIN
		pte_t pteval;
		unsigned int vma_protection;
		bool immutable;

		/*
		 * UML's original shadow-TLB walker was uniprocessor-only.  Clearing
		 * _PAGE_NEEDSYNC after an unlocked host mapping operation can race a
		 * concurrent zap: the stale write resurrects a PTE after its rmap was
		 * removed.  Snapshot under the regular page-table lock and leave a
		 * user PTE untouched.  Darwin consumes the separately locked per-mm
		 * pending range, so it does not need this bit as a completion marker.
		 * A kernel PTE, which nothing zaps, loses the bit by compare and
		 * exchange once applied (darwin_init_mm_pte_applied()).
		 */
		/*
		 * The PMD can change while the walk holds only mmap_read_lock().
		 * Deriving pte_lockptr() separately from the PTE therefore leaves a
		 * window where the page-table page (and its split lock) can
		 * disappear before spin_lock().  Map and lock as one operation so
		 * the generic retry check rejects a changed PMD.
		 *
		 * init_mm has no split PTE locks, and nothing frees or replaces its
		 * page tables, so retain the mm-wide lock there.
		 */
		if (ops->mm == &init_mm) {
			pte = pte_offset_kernel(pmd, addr);
			ptl = darwin_pte_lockptr(ops->mm, pmd);
			spin_lock(ptl);
		} else {
			pte = pte_offset_map_lock(ops->mm, pmd, addr, &ptl);
			if (!pte)
				return -EAGAIN;
		}
		pteval = ptep_get(pte);
		darwin_pte_facts(ops->mm, addr, pteval, &vma_protection,
				 &immutable);
		/*
		 * Mark the folio of a present PTE in an executable VMA, which is
		 * where the host gives the page guest-code permission and so the
		 * only place a translation of it can come from.  pte_exec() is no
		 * test of this: here it holds for every readable user PTE.  The
		 * host's guest-code permission and this mark come from the one
		 * read of the VMA above, as they must.  The lock holds the frame,
		 * which a zap could otherwise free under the mark.
		 */
		if (ops->mm != &init_mm && pte_present(pteval) &&
		    (vma_protection & DARWIN_VMA_EXEC))
			darwin_mark_guest_code_folio(pte_pfn(pteval));
		if (ops->mm == &init_mm)
			spin_unlock(ptl);
		else
			pte_unmap_unlock(pte, ptl);
#else
		pte_t pteval = ptep_get(pte);
#endif
#ifndef UML_HOST_DARWIN
		if (!pte_needsync(pteval))
			continue;
#else
		if (ops->mm == &init_mm && !pte_needsync(pteval))
			continue;
#endif

		if (pte_present(pteval)) {
			__u64 offset;
			unsigned long phys = pte_val(pteval) & PAGE_MASK;
			int fd = phys_mapping(phys, &offset);
			int r, w, x, prot;

			r = pte_read(pteval);
			w = pte_write(pteval);
			x = pte_exec(pteval);
			if (!pte_young(pteval)) {
				r = 0;
				w = 0;
			} else if (!pte_dirty(pteval))
				w = 0;

			prot = (r ? UM_PROT_READ : 0) |
			       (w ? UM_PROT_WRITE : 0) |
			       (x ? UM_PROT_EXEC : 0);
#ifdef UML_HOST_DARWIN
			prot = darwin_guest_protection(ops->mm, prot, x,
						       vma_protection,
						       immutable);
#endif

#ifdef UML_HOST_DARWIN
			if (ops->mm != &init_mm)
				ret = darwin_queue_pte(ops, addr, prot, fd,
						       offset);
			else
#endif
			ret = ops->mmap(ops->mm_idp, addr, PAGE_SIZE,
					prot, fd, offset);
#ifdef UML_HOST_DARWIN
			/* Nothing ever faults on a kernel mapping that names
			 * the wrong page, so a failed map must not leave the
			 * previous backing live here.  Degrade to "not
			 * mapped", which the repair in segv() owns.
			 */
			if (unlikely(ret && ops->mm == &init_mm))
				(void)ops->unmap(ops->mm_idp, addr, PAGE_SIZE);
#endif
		}
#ifdef UML_HOST_DARWIN
		else if (ops->mm != &init_mm)
			ret = darwin_queue_pte(ops, addr, -1, -1, 0);
#endif
		else
			ret = ops->unmap(ops->mm_idp, addr, PAGE_SIZE);

#ifdef UML_HOST_DARWIN
		/* init_mm's page tables are never freed, so its PTE pointer
		 * outlives the lock. */
		if (!ret && ops->mm == &init_mm)
			darwin_init_mm_pte_applied(pte, pteval);
		if (!ret && ops->budget != 0 && --ops->budget == 0) {
			ops->resume = addr + PAGE_SIZE;
			ret = UML_TLB_SYNC_BATCH_FULL;
		}
	} while (addr += PAGE_SIZE, ((addr < end) && !ret));
	if (ops->mm != &init_mm && (!ret || ret == UML_TLB_SYNC_BATCH_FULL)) {
		int sent = darwin_send_pte_run(ops);

		if (sent)
			ret = sent;
	}
#else
		*pte = pte_mkuptodate(*pte);
	} while (pte++, addr += PAGE_SIZE, ((addr < end) && !ret));
#endif
	return ret;
}

static inline int update_pmd_range(pud_t *pud, unsigned long addr,
				   unsigned long end,
				   struct vm_ops *ops)
{
	pmd_t *pmd;
	unsigned long next;
	int ret = 0;

	pmd = pmd_offset(pud, addr);
	do {
		next = pmd_addr_end(addr, end);
		if (!pmd_present(*pmd)) {
			if (pmd_needsync(*pmd)) {
#ifdef UML_HOST_DARWIN
				/* Darwin keeps this _PAGE_NEEDSYNC, so a
				 * cleared kernel entry would re-unmap this
				 * whole span on every covering walk.  Nothing
				 * frees a vmalloc page table, so no init_mm
				 * entry reaches this arm; assert it rather
				 * than rely on it silently.
				 */
				WARN_ON_ONCE(ops->mm == &init_mm);
#endif
				ret = ops->unmap(ops->mm_idp, addr,
						 next - addr);
#ifndef UML_HOST_DARWIN
				pmd_mkuptodate(*pmd);
#endif
			}
		}
		else
			ret = update_pte_range(pmd, addr, next, ops);
	} while (pmd++, addr = next, ((addr < end) && !ret));
	return ret;
}

static inline int update_pud_range(p4d_t *p4d, unsigned long addr,
				   unsigned long end,
				   struct vm_ops *ops)
{
	pud_t *pud;
	unsigned long next;
	int ret = 0;

	pud = pud_offset(p4d, addr);
	do {
		next = pud_addr_end(addr, end);
		if (!pud_present(*pud)) {
			if (pud_needsync(*pud)) {
#ifdef UML_HOST_DARWIN
				/* Darwin keeps this _PAGE_NEEDSYNC, so a
				 * cleared kernel entry would re-unmap this
				 * whole span on every covering walk.  Nothing
				 * frees a vmalloc page table, so no init_mm
				 * entry reaches this arm; assert it rather
				 * than rely on it silently.
				 */
				WARN_ON_ONCE(ops->mm == &init_mm);
#endif
				ret = ops->unmap(ops->mm_idp, addr,
						 next - addr);
#ifndef UML_HOST_DARWIN
				pud_mkuptodate(*pud);
#endif
			}
		} else
			ret = update_pmd_range(pud, addr, next, ops);
	} while (pud++, addr = next, ((addr < end) && !ret));
	return ret;
}

static inline int update_p4d_range(pgd_t *pgd, unsigned long addr,
				   unsigned long end,
				   struct vm_ops *ops)
{
	p4d_t *p4d;
	unsigned long next;
	int ret = 0;

	p4d = p4d_offset(pgd, addr);
	do {
		next = p4d_addr_end(addr, end);
		if (!p4d_present(*p4d)) {
			if (p4d_needsync(*p4d)) {
#ifdef UML_HOST_DARWIN
				/* Darwin keeps this _PAGE_NEEDSYNC, so a
				 * cleared kernel entry would re-unmap this
				 * whole span on every covering walk.  Nothing
				 * frees a vmalloc page table, so no init_mm
				 * entry reaches this arm; assert it rather
				 * than rely on it silently.
				 */
				WARN_ON_ONCE(ops->mm == &init_mm);
#endif
				ret = ops->unmap(ops->mm_idp, addr,
						 next - addr);
#ifndef UML_HOST_DARWIN
				p4d_mkuptodate(*p4d);
#endif
			}
		} else
			ret = update_pud_range(p4d, addr, next, ops);
	} while (p4d++, addr = next, ((addr < end) && !ret));
	return ret;
}

static int update_mm_range(struct mm_struct *mm, struct vm_ops *ops,
			   unsigned long addr, unsigned long end)
{
	pgd_t *pgd;
	unsigned long next;
	int ret = 0;

	pgd = pgd_offset(mm, addr);
	do {
		next = pgd_addr_end(addr, end);
		if (!pgd_present(*pgd)) {
			if (pgd_needsync(*pgd)) {
#ifdef UML_HOST_DARWIN
				/* Darwin keeps this _PAGE_NEEDSYNC, so a
				 * cleared kernel entry would re-unmap this
				 * whole span on every covering walk.  Nothing
				 * frees a vmalloc page table, so no init_mm
				 * entry reaches this arm; assert it rather
				 * than rely on it silently.
				 */
				WARN_ON_ONCE(ops->mm == &init_mm);
#endif
				ret = ops->unmap(ops->mm_idp, addr,
						 next - addr);
#ifndef UML_HOST_DARWIN
				pgd_mkuptodate(*pgd);
#endif
			}
		} else
			ret = update_p4d_range(pgd, addr, next, ops);
	} while (pgd++, addr = next, ((addr < end) && !ret));
	return ret;
}

#ifdef UML_HOST_DARWIN
static void darwin_tlb_sync_checkpoint(void)
{
	/* No page-table lock, host batch or walker binding is live here, and the
	 * mmap_read_lock() the walk runs under may be slept on.  A long or a
	 * contested replay must not keep this CPU's clock event, its pending IPI
	 * vectors and its RCU quiescent state waiting for the last batch, and
	 * cond_resched() services all three (see flush_tlb_mm()).
	 */
	if (um_get_signals())
		cond_resched();
}

/* Replay the snapshot of a user mm in bounded host batches.  A batch spans
 * ranges, because every batch_end() takes the generation's mappings lock
 * exclusively and a fault's snapshot is a handful of single pages.
 */
static int darwin_replay_user_ranges(struct mm_struct *mm, struct vm_ops *ops,
				     const struct uml_tlb_sync_range *ranges,
				     unsigned int count)
{
	unsigned long generation = mm->context.id.darwin_generation;
	unsigned long addr = count ? ranges[0].from : 0;
	unsigned int index = 0;
	unsigned int rejected = 0;
	int ret = 0;

	while (index < count && !ret) {
		unsigned long batch_addr = addr;
		unsigned int batch_index = index;
		bool full = false;

		/* Bind this carrier to the generation for the batch.  A host which
		 * still treats the binding as exclusive serializes the walkers
		 * again, which is slower and no less correct; nothing between here
		 * and the unlock can schedule.
		 */
		if (darwin_uml_vm_walker_lock(generation) < 0)
			panic("Darwin: unable to bind address-space walker %lu",
			      generation);
		ret = darwin_uml_vm_batch_begin(generation);
		if (!ret) {
			int batch_ret;

			ops->budget = UML_TLB_SYNC_BATCH_PAGES;
			while (!ret) {
				ret = update_mm_range(mm, ops, batch_addr,
						      ranges[batch_index].to);
				if (ret || ++batch_index == count)
					break;
				batch_addr = ranges[batch_index].from;
			}
			/* Commit the collected mappings while no PTE lock is held.
			 * A concurrent synchronous invalidation changes the host
			 * epoch; batch_end() then asks for this batch again, in the
			 * bridge's own value because the host's errno values are not
			 * the kernel's.
			 */
			batch_ret = darwin_uml_vm_batch_end();
			if (batch_ret == DARWIN_UML_VM_BATCH_REJECTED)
				batch_ret = -EAGAIN;
			full = ret == UML_TLB_SYNC_BATCH_FULL;
			if (full)
				ret = 0;
			if (!ret)
				ret = batch_ret;
		}
		if (darwin_uml_vm_walker_unlock(generation) < 0)
			panic("Darwin: unable to release address-space walker %lu",
			      generation);
		if (ret == -EAGAIN) {
			/* Walk the same batch again.  A fault's batch is a page or
			 * four and costs less than the checkpoint would.
			 */
			ret = 0;
			if (++rejected % UML_TLB_SYNC_REJECTS_PER_CHECKPOINT == 0)
				darwin_tlb_sync_checkpoint();
			continue;
		}
		if (ret || !full)
			break;
		index = batch_index;
		addr = ops->resume;
		if (addr >= ranges[index].to && ++index < count)
			addr = ranges[index].from;
		darwin_tlb_sync_checkpoint();
	}
	return ret;
}
#endif

static int __um_tlb_sync(struct mm_struct *mm,
			 bool mmap_lock_held __maybe_unused,
			 unsigned long force_start __maybe_unused,
			 unsigned long force_end __maybe_unused)
{
	struct vm_ops ops;
	unsigned long addr;
	unsigned long sync_end;
	int ret = 0;
#ifdef UML_HOST_DARWIN
	int mmap_lock_owned = 0;
	unsigned long flags;
	unsigned int sync_count;
	unsigned int sync_index;
	struct uml_tlb_sync_range
		sync_ranges[UML_TLB_SYNC_MAX_RANGES];
#endif

#ifdef UML_HOST_DARWIN
	/*
	 * set_ptes() records pending work while the fault path still holds the
	 * mmap lock.  Do not retain this spinlock while the walker takes
	 * mmap_read_lock(), which would invert that order and deadlock concurrent
	 * faults in a shared mm.
	 *
	 * Snapshot and clear the range here so set_ptes() can queue later changes
	 * independently; the Darwin walker visits every PTE in its snapshot
	 * regardless of the _PAGE_NEEDSYNC bit, so a racing update remains visible
	 * on the next pass.  The caller's own range joins the snapshot under the
	 * same lock hold, so no sibling can take it away and leave this task to
	 * return to a page that nobody has published yet.
	 *
	 * Walkers of one user mm run concurrently.  Nothing here orders them; the
	 * host does.  Each batch_begin() records the generation's invalidation epoch,
	 * Linux invalidates the host range after it changes a PTE and before it
	 * frees the page, every such invalidation advances the epoch, and
	 * batch_end() publishes only while the epoch still matches.  A walker that
	 * sampled a PTE before it changed therefore cannot publish it afterwards.
	 * What two walkers of one page can still do is publish in the wrong order
	 * across a change that needs no invalidation, and every one of those makes
	 * the PTE more permissive: the stale batch leaves the page absent or less
	 * accessible than Linux allows, and the next access faults and replays it.
	 * Serializing the walkers behind a sleeping per-mm lock instead cost each
	 * waiter a wakeup a hundred times longer than the walk it waited for.
	 */
	spin_lock_irqsave(&mm->context.sync_tlb_lock, flags);
	if (force_end > force_start) {
		um_tlb_mark_sync_locked(mm, force_start, force_end);
		force_end = force_start;
	}
	sync_count = mm->context.sync_tlb_range_count;
	if (sync_count == 0) {
		spin_unlock_irqrestore(&mm->context.sync_tlb_lock, flags);
		return 0;
	}
	memcpy(sync_ranges, mm->context.sync_tlb_ranges,
	       sync_count * sizeof(sync_ranges[0]));
	mm->context.sync_tlb_range_count = 0;
	spin_unlock_irqrestore(&mm->context.sync_tlb_lock, flags);
#else
	guard(spinlock_irqsave)(&mm->context.sync_tlb_lock);

	if (mm->context.sync_tlb_range_to == 0)
		return 0;
	addr = mm->context.sync_tlb_range_from;
	sync_end = mm->context.sync_tlb_range_to;
#endif

#ifdef UML_HOST_DARWIN
	/*
	 * macOS/arm64 maps memory in 16 KiB host pages. um_tlb_mark_sync() has
	 * already expanded each init_mm snapshot to native boundaries: that is
	 * one Linux page in the default build and four pages in the 4 KiB
	 * fallback.  A user mm has no host mapping and keeps exact ranges.
	 */
	if (mm != &init_mm && !mmap_lock_held) {
		/* Stabilize the VMA tree before collecting the host update batches.
		 * The host deliberately defers its execution gate until batch_end(),
		 * after the walker has released every PTE lock.
		 */
		mmap_read_lock(mm);
		mmap_lock_owned = 1;
	}
#endif
	ops.mm_idp = &mm->context.id;
	ops.mm = mm;
#ifdef UML_HOST_DARWIN
	ops.budget = 0;
	ops.resume = 0;
	ops.run_start = 0;
	ops.run_end = 0;
#endif
	if (mm == &init_mm) {
		ops.mmap = kern_map;
		ops.unmap = kern_unmap;
	} else {
		ops.mmap = map;
		ops.unmap = unmap;
	}
#ifdef UML_HOST_DARWIN
	if (mm != &init_mm)
		ret = darwin_replay_user_ranges(mm, &ops, sync_ranges, sync_count);
	for (sync_index = 0;
	     mm == &init_mm && sync_index < sync_count && !ret; ++sync_index) {
		addr = sync_ranges[sync_index].from;
		sync_end = sync_ranges[sync_index].to;
		ret = update_mm_range(mm, &ops, addr, sync_end);
	}
#else
	ret = update_mm_range(mm, &ops, addr, sync_end);
#endif

#ifdef UML_HOST_DARWIN
	if (mmap_lock_owned) {
		mmap_read_unlock(mm);
		mmap_lock_owned = 0;
	}
#endif

	if (ret == -ENOMEM)
		report_enomem();

#ifdef UML_HOST_DARWIN
	/* Preserve every failed snapshot range alongside any newer update. */
	if (ret) {
		for (sync_index = 0; sync_index < sync_count; ++sync_index)
			um_tlb_mark_sync(mm, sync_ranges[sync_index].from,
					 sync_ranges[sync_index].to);
	}
#else
	mm->context.sync_tlb_range_from = 0;
	mm->context.sync_tlb_range_to = 0;
#endif

	return ret;
}

#ifdef UML_HOST_DARWIN
static struct task_struct *init_mm_tlb_owner;

/*
 * Raised by um_tlb_sync_kernel_range() when a kernel-range flush is requested
 * from inside the walker that already owns the turnstile.  The owner drains it
 * before releasing, so such a request is deferred but never dropped.
 */
static bool init_mm_tlb_nested;

/*
 * A nested request can only come from a host operation the walker itself
 * performed, so the drain converges.  Bound it anyway: looping forever inside
 * the kernel would be worse than stopping with a diagnosis.
 */
#define UM_TLB_KERNEL_DRAIN_ROUNDS 8

static noinline int um_tlb_sync_init_mm(void)
{
	unsigned int round;
	int ret;

	/* A host fault inside an init_mm host mapping operation re-enters the
	 * kernel synchronously in the same UML task. Waiting for our own mutex
	 * would deadlock forever; return a bounded error for the fault path to
	 * diagnose instead. Other tasks wait normally and preserve walker order.
	 */
	if (READ_ONCE(init_mm_tlb_owner) == current)
		return -EDEADLK;
	mutex_lock(&init_mm.context.turnstile);
	if (WARN_ON_ONCE(READ_ONCE(init_mm_tlb_owner) != NULL)) {
		ret = -EIO;
		goto clear_owner;
	}
	WRITE_ONCE(init_mm_tlb_owner, current);
	for (round = 0; round < UM_TLB_KERNEL_DRAIN_ROUNDS; round++) {
		/* Clear before walking so a request raised during the walk is
		 * seen by the next test rather than lost.
		 */
		WRITE_ONCE(init_mm_tlb_nested, false);
		ret = __um_tlb_sync(&init_mm, false, 0, 0);
		if (ret || !READ_ONCE(init_mm_tlb_nested))
			goto clear_owner;
	}
	panic("Nested kernel TLB sync did not converge");
clear_owner:
	WRITE_ONCE(init_mm_tlb_owner, NULL);
	mutex_unlock(&init_mm.context.turnstile);
	return ret;
}
#endif

int um_tlb_sync(struct mm_struct *mm)
{
#ifdef UML_HOST_DARWIN
	if (unlikely(mm == &init_mm))
		return um_tlb_sync_init_mm();
#endif
	return __um_tlb_sync(mm, false, 0, 0);
}

#ifdef UML_HOST_DARWIN
/* A transient host failure is worth retrying; a persistent one is not. */
#define UM_TLB_KERNEL_SYNC_ATTEMPTS 4

/*
 * flush_cache_vmap() and flush_cache_vunmap() are both flush_tlb_kernel_range()
 * on this port, so every vmalloc map and unmap arrives here.  The unmap side
 * cannot be recovered later: __purge_vmap_area_lazy() releases the address for
 * reuse immediately afterwards, and nothing ever faults on a mapping that
 * should not exist, so the lazy repair in segv() never learns of it.  A guest
 * that returns from this function may assume the host agrees with init_mm's
 * page tables over the range, or that the kernel has stopped.
 */
void um_tlb_sync_kernel_range(unsigned long start, unsigned long end)
{
	unsigned int attempt;
	int ret = 0;

	for (attempt = 0; attempt < UM_TLB_KERNEL_SYNC_ATTEMPTS; attempt++) {
		ret = um_tlb_sync(&init_mm);
		if (!ret)
			return;
		/* The walker that owns the turnstile is on this task's stack
		 * and drains the range before it releases ownership, so the
		 * request is deferred to it rather than dropped.
		 */
		if (ret == -EDEADLK) {
			WRITE_ONCE(init_mm_tlb_nested, true);
			return;
		}
	}

	if (ret == -ENOMEM)
		report_enomem();
	panic("Failed to sync kernel TLBs over %#lx-%#lx: %d", start, end, ret);
}

bool um_tlb_sync_pending(struct mm_struct *mm)
{
	unsigned long flags;
	bool pending;

	spin_lock_irqsave(&mm->context.sync_tlb_lock, flags);
	pending = mm->context.sync_tlb_range_count != 0;
	spin_unlock_irqrestore(&mm->context.sync_tlb_lock, flags);
	return pending;
}

/* Whether the Linux page tables already grant this access, which leaves only
 * the Darwin shadow mapping to replay.  The answer is a hint sampled without
 * a lock: a stale "no" costs a spurious Linux fault whose replay then runs as
 * usual, and a stale "yes" costs the replay this check exists to skip.  UML
 * selects MMU_GATHER_RCU_TABLE_FREE, so an RCU read section keeps every
 * page-table level alive.  The walker grants nothing through a PTE that is
 * not young and no write through one that is not dirty, so neither does this.
 */
bool um_tlb_access_granted(struct mm_struct *mm, unsigned long addr,
			   bool is_write)
{
	pgd_t *pgd;
	p4d_t *p4d;
	pud_t *pud;
	pmd_t *pmd;
	pte_t *ptep;
	bool granted = false;

	rcu_read_lock();
	pgd = pgd_offset(mm, addr);
	if (!pgd_present(*pgd))
		goto out;
	p4d = p4d_offset(pgd, addr);
	if (!p4d_present(*p4d))
		goto out;
	pud = pud_offset(p4d, addr);
	if (!pud_present(*pud))
		goto out;
	pmd = pmd_offset(pud, addr);
	if (!pmd_present(*pmd))
		goto out;
	ptep = pte_offset_map(pmd, addr);
	if (ptep != NULL) {
		pte_t value = ptep_get_lockless(ptep);

		granted = pte_present(value) && pte_young(value) &&
			  (is_write ? pte_write(value) && pte_dirty(value) :
				      pte_read(value));
		pte_unmap(ptep);
	}
out:
	rcu_read_unlock();
	return granted;
}

/* Replay the pending ranges of a user mm, and [start, end) with them when that
 * is not empty.  The caller holds mmap_read_lock(), which may schedule and so
 * stays outside the walk.
 */
int um_tlb_sync_locked(struct mm_struct *mm, unsigned long start,
		       unsigned long end)
{
	if (WARN_ON_ONCE(mm == &init_mm))
		return -EINVAL;
	return __um_tlb_sync(mm, true, start, end);
}
#endif

void flush_tlb_all(void)
{
	/*
	 * Don't bother flushing if this address space is about to be
	 * destroyed.
	 */
	if (atomic_read(&current->mm->mm_users) == 0)
		return;

	flush_tlb_mm(current->mm);
}

#ifdef UML_HOST_DARWIN
void darwin_tlb_invalidate_range(struct mm_struct *mm, unsigned long start,
				 unsigned long end)
{
	if (mm == &init_mm || end <= start)
		return;
	start &= PAGE_MASK;
	end = PAGE_ALIGN(end);
	if (darwin_uml_vm_unmap_generation(
			mm->context.id.darwin_generation, (void *)start,
			end - start) < 0)
		panic("Darwin: unable to invalidate guest mm %lu range %#lx-%#lx",
		      mm->context.id.darwin_generation, start, end);
}

static void darwin_tlb_flush_guest_range(struct mm_struct *mm,
					 unsigned long start,
					 unsigned long end)
{
	if (end <= start)
		return;
	um_tlb_mark_sync(mm, start, end);
	darwin_tlb_invalidate_range(mm, start, end);
}

/*
 * No user mapping lies in the native window, yet a user flush can cover it.
 * Freeing a page table widens the flush to the table's whole span, which
 * starts inside the window when the table also maps the first pages above
 * it, and one munmap() can free tables on both sides.  The host takes a
 * range inside the window for the kernel's own mappings there, whether the
 * flush drops it or a later replay unmaps it, so a user mm flushes only the
 * guest ranges beside the window.
 */
void darwin_tlb_flush_range(struct mm_struct *mm, unsigned long start,
			    unsigned long end)
{
	unsigned long native_start = uml_darwin_native_address_start();
	unsigned long native_end = uml_darwin_native_address_end();

	if (mm == &init_mm) {
		um_tlb_mark_sync(mm, start, end);
		return;
	}
	end = min_t(unsigned long, end, UML_DARWIN_GUEST_ADDRESS_LIMIT);
	darwin_tlb_flush_guest_range(mm, start, min(end, native_start));
	darwin_tlb_flush_guest_range(mm, max(start, native_end), end);
}

#ifdef CONFIG_UML_ARM64_AARCH32
/*
 * A flush by address, as an AArch32 cacheflush() makes it: no page is held
 * and nothing was written, so the host publishes the frames the mm maps in
 * the range now.  A 32-bit address carries no tag.  Only a kernel that runs
 * AArch32 tasks has it, and imports the host's entry for it.
 */
void darwin_flush_icache_remote_user_range(struct mm_struct *mm,
					   unsigned long start,
					   unsigned long len)
{
	if (mm == &init_mm || len == 0)
		return;
	if (darwin_uml_vm_invalidate_code(mm->context.id.darwin_generation,
					  start, len) < 0)
		panic("Darwin: unable to invalidate guest mm %lu code %#lx+%#lx",
		      mm->context.id.darwin_generation, start, len);
}
#endif

/*
 * The kernel wrote @len bytes at @addr, in one page of another process's mm,
 * through its own alias of @page, which it still holds.  The process may map
 * another frame at @addr by now, so name the frame written, as a mapping
 * names it when installed, and the host publishes at that frame's holders.
 * Without a name the host tells every mm.
 */
static void darwin_flush_icache_frame(struct mm_struct *mm, struct page *page,
				      unsigned long addr, unsigned long len)
{
	unsigned long long offset = 0;
	int fd = phys_mapping(page_to_phys(page), &offset);

	if (darwin_uml_vm_invalidate_code_frame(mm->context.id.darwin_generation,
						addr, len, fd,
						fd < 0 ? 0 : offset) < 0)
		panic("Darwin: unable to invalidate guest mm %lu frame code %#lx+%#lx",
		      mm->context.id.darwin_generation, addr, len);
}

/*
 * A kernel write ended in flush_dcache_folio() or flush_dcache_page(): name
 * the frames it covers, and the host publishes the change at their holders.
 * @phys and @length name the written frames inside @folio.  No process or
 * address is known, and a frame the host cannot name takes the every-process
 * route.
 *
 * The host cannot be entered from an interrupt, as the tick may arrive inside
 * another bridge call that holds the host locks this one takes. The folios
 * that interrupt handlers write are not marked: a completed read fills a
 * folio not yet mapped, and the rings that softirqs and bio completions
 * write for user space (AF_PACKET, AIO) are mapped without VM_EXEC. Warn
 * about any other interrupt-context write to a marked folio, which is not
 * published.
 */
static void darwin_flush_dcache_frames(struct folio *folio,
				       phys_addr_t phys, unsigned long length)
{
	unsigned long long offset = 0;
	int fd;

	smp_mb();
	if (!test_bit(PG_arch_1, folio_flags(folio, 0)))
		return;
	if (WARN_ONCE(!in_task(),
		      "Darwin: kernel write to guest code frame %pa from interrupt context is not published\n",
		      &phys))
		return;
	fd = phys_mapping(phys, &offset);
	if (darwin_uml_vm_invalidate_code_frames(fd, fd < 0 ? 0 : offset,
						 length) < 0)
		panic("Darwin: unable to invalidate guest code frames %pa+%#lx",
		      &phys, length);
}

void flush_dcache_folio(struct folio *folio)
{
	darwin_flush_dcache_frames(folio, PFN_PHYS(folio_pfn(folio)),
				   folio_size(folio));
}
EXPORT_SYMBOL(flush_dcache_folio);

void flush_dcache_page(struct page *page)
{
	darwin_flush_dcache_frames(page_folio(page), page_to_phys(page),
				   PAGE_SIZE);
}
EXPORT_SYMBOL(flush_dcache_page);

/* __access_remote_vm() untagged @addr before it looked the page up. */
void darwin_flush_icache_user_page(struct vm_area_struct *vma,
				   struct page *page, unsigned long addr,
				   int len)
{
	if (vma->vm_mm != &init_mm && len > 0)
		darwin_flush_icache_frame(vma->vm_mm, page, addr, len);
}

/*
 * @pages are the pinned pages of the range, the first of them holding
 * @start.  process_vm_writev() passes the remote address as the caller gave
 * it, and pinning its pages ignored the tag.
 */
void darwin_flush_icache_remote_user_pages(struct mm_struct *mm,
					   struct page **pages,
					   unsigned long start,
					   unsigned long len)
{
	if (mm == &init_mm)
		return;
	start = untagged_addr(start);
	while (len) {
		unsigned long chunk = min(len, PAGE_SIZE - offset_in_page(start));

		darwin_flush_icache_frame(mm, *pages++, start, chunk);
		start += chunk;
		len -= chunk;
	}
}
#endif

#ifdef UML_HOST_DARWIN
/*
 * Whether fork can have changed a present PTE of @vma in the parent.  The
 * parent's page tables change at fork only where copy_present_ptes() write
 * protects a writable PTE of a copy-on-write mapping (mm/memory.c,
 * __copy_present_ptes()), and every site that makes a PTE writable also
 * requires VM_WRITE of its vma (maybe_mkwrite() and the like), while
 * mprotect() rewrites the PTEs of a vma that loses it.  The other entries
 * fork rewrites in the parent are not present, and a page that may be
 * pinned is copied for the child alone.
 *
 * The host never maps a page with more than its PTE grants, drops a frame
 * before Linux reuses it, and moves the code stamp after every code change,
 * so a vma this returns false for has host mappings, stamps and code
 * holders that are still exact: a fork that left them alone made the parent
 * fault and the engines translate or validate every page of its text again.
 */
static bool darwin_fork_changes_vma(const struct vm_area_struct *vma)
{
	return is_cow_mapping(vma->vm_flags) && (vma->vm_flags & VM_WRITE);
}
#endif

void flush_tlb_mm(struct mm_struct *mm)
{
	struct vm_area_struct *vma;
	VMA_ITERATOR(vmi, mm, 0);
#ifdef UML_HOST_DARWIN
	/*
	 * Only the flush that ends dup_mmap(), by the task that marked the mm
	 * in arch_dup_mmap(), is the fork's.  Every other flush of this mm,
	 * another task's included, and every flush of an mm no fork marked
	 * covers all of it.
	 */
	bool fork = READ_ONCE(mm->context.darwin_fork_flusher) == current;

	if (fork)
		WRITE_ONCE(mm->context.darwin_fork_flusher, NULL);
#endif

	for_each_vma(vmi, vma) {
#ifdef UML_HOST_DARWIN
		if (fork && !darwin_fork_changes_vma(vma))
			continue;
#endif
		um_tlb_mark_sync(mm, vma->vm_start, vma->vm_end);
#ifdef UML_HOST_DARWIN
		/*
		 * The host invalidation may quiesce every sibling executor.  Once it
		 * returns no thread-local mapping batch is live, and no caller holds
		 * a spinlock or an RCU read lock: dup_mmap() and the soft-dirty
		 * clear hold only mmap locks, and the mmu_gather, which flushes under
		 * the PTE lock, never comes here (see tlb_flush() in asm/tlb.h).
		 * With logical IRQs enabled, cond_resched() services an expired
		 * per-CPU deadline at the PREEMPT_NONE scheduling and RCU boundary
		 * during a large VMA walk.
		 */
		BUILD_BUG_ON(IS_ENABLED(CONFIG_PREEMPTION));
		darwin_tlb_invalidate_range(mm, vma->vm_start, vma->vm_end);
		if (um_get_signals())
			cond_resched();
#endif
	}
}
