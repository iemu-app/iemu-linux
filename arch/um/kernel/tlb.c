// SPDX-License-Identifier: GPL-2.0
/*
 * Copyright (C) 2000 - 2007 Jeff Dike (jdike@{addtoit,linux.intel}.com)
 */

#include <linux/mm.h>
#include <linux/module.h>
#include <linux/sched/signal.h>
#include <linux/string.h>

#include <asm/tlbflush.h>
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
};

#ifdef UML_HOST_DARWIN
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

static unsigned int darwin_vma_protection(struct mm_struct *mm,
					  unsigned long address)
{
	struct vm_area_struct *vma;
	unsigned int protection = 0;

	if (mm == &init_mm)
		return 0;
	/* The complete page-table walk holds mmap_read_lock().  Looking up only
	 * the current Linux page avoids the four-quarter bookkeeping that was
	 * needed when a 4 KiB guest shared a 16 KiB Darwin VM slot.
	 */
	vma = find_vma(mm, address);
	if (vma == NULL || vma->vm_start > address)
		return 0;
	if (vma->vm_flags & VM_EXEC)
		protection |= DARWIN_VMA_EXEC;
	if (vma->vm_flags & VM_WRITE)
		protection |= DARWIN_VMA_WRITABLE;
	return protection;
}

/*
 * Add Darwin's guest bits to generic UML's host protection.  A kernel page
 * keeps generic UML's host execute bit, which Darwin applies to a whole VM
 * slot.  A user page takes both bits from its VMA, whose execute state is
 * metadata used only to decide which guest pages need translation.
 */
static inline int darwin_guest_protection(struct mm_struct *mm, int prot,
					  int x, unsigned int vma_protection)
{
	if (mm == &init_mm)
		return x ? prot | UM_PROT_GUEST_CODE : prot;
	if (vma_protection & DARWIN_VMA_EXEC)
		prot |= UM_PROT_GUEST_CODE;
	if (vma_protection & DARWIN_VMA_WRITABLE)
		prot |= UM_PROT_GUEST_WRITABLE;
	return prot;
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
#define DARWIN_HOST_PAGE_SIZE	(16UL * 1024)

static_assert(PAGE_SIZE == 4096);
static_assert(DARWIN_HOST_PAGE_SIZE == 4 * PAGE_SIZE);
static_assert(PTRS_PER_PTE % 4 == 0);
static_assert(PMD_SIZE % DARWIN_HOST_PAGE_SIZE == 0);

static int darwin_map_init_mm_pte(struct vm_ops *ops,
				  unsigned long addr, pte_t pteval)
{
	unsigned long phys = pte_val(pteval) & PAGE_MASK;
	__u64 offset;
	int fd = phys_mapping(phys, &offset);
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
	prot = darwin_guest_protection(&init_mm, prot, x, 0);
	return ops->mmap(ops->mm_idp, addr, PAGE_SIZE, prot, fd, offset);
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
	for (index = 0; index < ARRAY_SIZE(snapshots); ++index) {
		if (!pte_present(snapshots[index]))
			continue;
		ret = darwin_map_init_mm_pte(ops, addr + index * PAGE_SIZE,
					      snapshots[index]);
		if (ret)
			return ret;
	}
	for (index = 0; index < ARRAY_SIZE(snapshots); ++index) {
		if (pte_present(snapshots[index]))
			continue;
		ret = ops->unmap(ops->mm_idp, addr + index * PAGE_SIZE,
				 PAGE_SIZE);
		if (ret)
			return ret;
	}
	return 0;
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
#endif
	do {
#ifdef UML_HOST_DARWIN
		pte_t pteval;

		/*
		 * UML's original shadow-TLB walker was uniprocessor-only.  Clearing
		 * _PAGE_NEEDSYNC after an unlocked host mapping operation can race a
		 * concurrent zap: the stale write resurrects a PTE after its rmap was
		 * removed.  Snapshot under the regular page-table lock and leave the
		 * Linux PTE untouched.  Darwin consumes the separately locked per-mm
		 * pending range, so it does not need this bit as a completion marker.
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
#endif

		if (pte_present(pteval)) {
			__u64 offset;
			unsigned long phys = pte_val(pteval) & PAGE_MASK;
			int fd = phys_mapping(phys, &offset);
			int r, w, x, prot;
#ifdef UML_HOST_DARWIN
			unsigned int vma_protection =
				darwin_vma_protection(ops->mm, addr);
#endif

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
						       vma_protection);
#endif

			ret = ops->mmap(ops->mm_idp, addr, PAGE_SIZE,
					prot, fd, offset);
		} else
			ret = ops->unmap(ops->mm_idp, addr, PAGE_SIZE);

#ifdef UML_HOST_DARWIN
	} while (addr += PAGE_SIZE, ((addr < end) && !ret));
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

static int __um_tlb_sync(struct mm_struct *mm,
			 bool mmap_lock_held __maybe_unused)
{
	struct vm_ops ops;
	unsigned long addr;
	unsigned long sync_end;
	int ret = 0;
#ifdef UML_HOST_DARWIN
	int batch_started = 0;
	int mmap_lock_owned = 0;
	unsigned long flags;
	unsigned int sync_count;
	unsigned int sync_index;
	struct uml_tlb_sync_range
		sync_ranges[UML_TLB_SYNC_MAX_RANGES];
#endif

#ifdef UML_HOST_DARWIN
retry:
	batch_started = 0;
	mmap_lock_owned = 0;
	/*
	 * set_ptes() records pending work while the fault path still holds the
	 * mmap lock.  Do not retain this spinlock while the walker takes
	 * mmap_read_lock(), which would invert that order and deadlock concurrent
	 * faults in a shared mm.
	 *
	 * The per-mm turnstile serializes Darwin user-mm walkers.  Snapshot and
	 * clear the range here so set_ptes() can queue later changes independently;
	 * the Darwin walker visits every PTE in its snapshot regardless of the
	 * _PAGE_NEEDSYNC bit, so a racing update remains visible on the next pass.
	 */
	spin_lock_irqsave(&mm->context.sync_tlb_lock, flags);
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
	 * already expanded each snapshot to native boundaries: that is one Linux
	 * page in the default build and four pages in the 4 KiB fallback.
	 */
	if (mm != &init_mm) {
		/* Stabilize the VMA tree before collecting the host update batch.
		 * The host deliberately defers its execution gate until batch_end(),
		 * after this walker has released every PTE lock.
		 */
		if (!mmap_lock_held) {
			mmap_read_lock(mm);
			mmap_lock_owned = 1;
		}
		ret = darwin_uml_vm_batch_begin(
			mm->context.id.darwin_generation);
		if (ret)
			goto out;
		batch_started = 1;
	}
#endif
	ops.mm_idp = &mm->context.id;
	ops.mm = mm;
	if (mm == &init_mm) {
		ops.mmap = kern_map;
		ops.unmap = kern_unmap;
	} else {
		ops.mmap = map;
		ops.unmap = unmap;
	}
#ifdef UML_HOST_DARWIN
	for (sync_index = 0; sync_index < sync_count && !ret; ++sync_index) {
		addr = sync_ranges[sync_index].from;
		sync_end = sync_ranges[sync_index].to;
		ret = update_mm_range(mm, &ops, addr, sync_end);
	}
#else
	ret = update_mm_range(mm, &ops, addr, sync_end);
#endif

#ifdef UML_HOST_DARWIN
out:
	/* Commit the collected mappings while no PTE lock is held.  A concurrent
	 * synchronous invalidation changes the host epoch; batch_end() then asks
	 * us to discard the stale snapshot and retry before returning to guest.
	 */
	if (batch_started) {
		int batch_ret = darwin_uml_vm_batch_end();

		if (!ret)
			ret = batch_ret;
		batch_started = 0;
	}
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
	if (ret == -EAGAIN) {
		ret = 0;
		goto retry;
	}
#else
	mm->context.sync_tlb_range_from = 0;
	mm->context.sync_tlb_range_to = 0;
#endif

	return ret;
}

#ifdef UML_HOST_DARWIN
static struct task_struct *init_mm_tlb_owner;

static noinline int um_tlb_sync_init_mm(void)
{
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
	ret = __um_tlb_sync(&init_mm, false);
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
	return __um_tlb_sync(mm, false);
}

#ifdef UML_HOST_DARWIN
bool um_tlb_sync_pending(struct mm_struct *mm)
{
	unsigned long flags;
	bool pending;

	spin_lock_irqsave(&mm->context.sync_tlb_lock, flags);
	pending = mm->context.sync_tlb_range_count != 0;
	spin_unlock_irqrestore(&mm->context.sync_tlb_lock, flags);
	return pending;
}

int um_tlb_sync_locked(struct mm_struct *mm)
{
	/* Darwin sibling walkers take mmap_lock before their per-mm turnstile.
	 * Keeping that order outside the walker is essential: mmap_read_lock()
	 * may schedule, and a scheduled-out UML task must never retain a mutex
	 * needed by the sibling that was selected to run.
	 */
	if (WARN_ON_ONCE(mm == &init_mm))
		return -EINVAL;
	return __um_tlb_sync(mm, true);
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
#endif

void flush_tlb_mm(struct mm_struct *mm)
{
	struct vm_area_struct *vma;
	VMA_ITERATOR(vmi, mm, 0);

	for_each_vma(vmi, vma) {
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
