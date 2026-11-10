// SPDX-License-Identifier: GPL-2.0
/*
 * Copyright (C) 2002 - 2007 Jeff Dike (jdike@{addtoit,linux.intel}.com)
 */

#include <linux/err.h>
#include <linux/highmem.h>
#include <linux/mm.h>
#include <linux/module.h>
#include <linux/pagemap.h>
#include <linux/rcupdate.h>
#include <linux/sched.h>
#include <linux/uaccess.h>
#include <asm/current.h>
#include <asm/page.h>
#include <kern_util.h>
#include <asm/futex.h>
#ifdef CONFIG_UML_ARM64_AARCH32
#include <asm/aarch32.h>
#endif
#include <as-layout.h>
#include <mem_user.h>
#include <os.h>
#include <skas.h>

struct user_walk {
	struct mm_struct *mm;
	bool mmap_locked;
};

static void user_walk_begin(struct user_walk *walk, struct mm_struct *mm,
			    bool may_sleep)
{
	walk->mm = mm;
	walk->mmap_locked = true;
	/*
	 * Atomic uaccess callers can already hold a futex hash-bucket lock.  A
	 * blocking mmap lock acquisition would let UML schedule the Linux task
	 * while its Darwin carrier still owns that spinlock, stranding the next
	 * ticket.  Contention must not be answered with a fault either.
	 * mmap_read_trylock() refuses to barge past a queued writer, while the
	 * ordinary mmap_read_lock() of the same task's faulting retry still
	 * steals the lock from under it, so the try keeps failing for as long as
	 * that writer stays queued.  futex_wait_setup() answers the resulting
	 * -EFAULT by dropping its hash-bucket lock and re-reading the same word
	 * with faults enabled; that read succeeds, so the two alternate forever
	 * and this CONFIG_PREEMPT_NONE task never yields the CPU the queued
	 * writer needs to make progress.  Walk the page tables under RCU
	 * instead: UML selects MMU_GATHER_RCU_TABLE_FREE, so an RCU read section
	 * keeps every level alive, and the page-table lock taken below still
	 * samples the entry itself.
	 */
	if (may_sleep) {
		mmap_read_lock(mm);
	} else {
		walk->mmap_locked = mmap_read_trylock(mm);
		if (!walk->mmap_locked)
			rcu_read_lock();
	}
}

static void user_walk_end(struct user_walk *walk)
{
	if (walk->mmap_locked)
		mmap_read_unlock(walk->mm);
	else
		rcu_read_unlock();
}

/* The PTE mapping addr, mapped and locked through *ptlp, or NULL. */
static pte_t *user_walk_lock_pte(struct user_walk *walk, unsigned long addr,
				 spinlock_t **ptlp)
{
	pgd_t *pgd;
	p4d_t *p4d;
	pud_t *pud;
	pmd_t *pmd;

	pgd = pgd_offset(walk->mm, addr);
	if (!pgd_present(*pgd))
		return NULL;
	p4d = p4d_offset(pgd, addr);
	if (!p4d_present(*p4d))
		return NULL;
	pud = pud_offset(p4d, addr);
	if (!pud_present(*pud))
		return NULL;
	pmd = pmd_offset(pud, addr);
	if (!pmd_present(*pmd))
		return NULL;
	return pte_offset_map_lock(walk->mm, pmd, addr, ptlp);
}

/*
 * The page a present PTE of mm maps at addr with the access is_write needs,
 * NULL when it maps none, or ERR_PTR(-EFAULT) when it cannot be held.
 *
 * The access goes through the kernel's alias of the page after the PTE lock
 * is gone, so nothing in the page table stops it.  A read only needs the page
 * kept alive.  A write takes a FOLL_PIN under the PTE lock: a sibling's fork()
 * copies the PTE under that lock and, seeing the pin, gives the child its own
 * copy of the page instead of sharing it read-only.  Otherwise the write,
 * still landing in the shared page, would reach the child, and a parent that
 * broke the copy-on-write first would lose it.  Release with
 * unpin_user_mapping().
 *
 * Only guest RAM has a struct page to hold and a kernel alias to copy
 * through. A PTE that maps past it, such as a Virtio-GPU blob in the
 * vhost-user shared-memory aperture, has neither, so the access fails, as
 * get_user_pages() fails on such a mapping.
 */
static struct page *pin_user_mapping(struct mm_struct *mm, unsigned long addr,
				     int is_write)
{
	struct user_walk walk;
	spinlock_t *ptl;
	pte_t *ptep;
	struct page *page = NULL;

	if (mm == NULL)
		return NULL;

	user_walk_begin(&walk, mm, !faulthandler_disabled());
	ptep = user_walk_lock_pte(&walk, addr, &ptl);
	if (ptep != NULL) {
		pte_t value = ptep_get(ptep);

		if (pte_present(value) &&
		    (is_write ? pte_write(value) : pte_read(value))) {
			page = pte_page(value);
			if (pte_pfn(value) >= PHYS_PFN(__pa(high_physmem)))
				page = ERR_PTR(-EFAULT);
			else if (!is_write)
				get_page(page);
			else if (pin_folio_from_locked_pte(mm,
							  page_folio(page)))
				page = ERR_PTR(-EFAULT);
		}
		pte_unmap_unlock(ptep, ptl);
	}
	user_walk_end(&walk);
	return page;
}

/* Drop what pin_user_mapping() took for an access of this direction. */
static void unpin_user_mapping(struct page *page, int is_write)
{
	if (is_write)
		unpin_folio_from_locked_pte(page_folio(page));
	else
		put_page(page);
}

/*
 * Mark a page written through its kernel alias dirty, after the write.  The
 * write bypassed the user PTE, so writeback can have cleaned the folio since
 * it was pinned; marking it only afterwards keeps the update from being lost,
 * as __access_remote_vm() does after copy_to_user_page().
 *
 * folio_mark_dirty() needs the folio lock, or the lock of a page table that
 * still maps the folio.  A caller that may sleep takes the folio lock.  An
 * atomic caller must not wait for it: the futex operations run under
 * hash-bucket spinlocks, the PI ones under a raw wait_lock with interrupts
 * off, and a sleep there under PREEMPT_NONE can leave a vCPU spinning on a
 * lock that its sleeping holder cannot release.  Such a caller takes the
 * folio lock only when it is free, and otherwise retakes the PTE lock through
 * the non-sleeping walk that pinned the page and marks the folio while that
 * PTE still maps it.
 *
 * When the PTE no longer maps the folio, something unmapped it after the pin,
 * and the alias write set no PTE dirty bit for that unmap to carry over.  An
 * anonymous or shmem folio dirties through noop_dirty_folio(), which only
 * sets the flag, so set it directly.  Any other folio either belongs to a
 * mapping that writes back, which keeps a shared PTE writable only while it
 * is dirty, so the unmap marked the folio already, or to one that never
 * writes it back.
 */
static void mark_user_page_dirty(unsigned long addr, struct page *page,
				 bool may_sleep)
{
	struct folio *folio = page_folio(page);
	struct user_walk walk;
	bool marked = false;
	spinlock_t *ptl;
	pte_t *ptep;

	if (may_sleep) {
		folio_mark_dirty_lock(folio);
		return;
	}
	if (folio_trylock(folio)) {
		folio_mark_dirty(folio);
		folio_unlock(folio);
		return;
	}

	user_walk_begin(&walk, current->mm, false);
	ptep = user_walk_lock_pte(&walk, addr, &ptl);
	if (ptep != NULL) {
		pte_t value = ptep_get(ptep);

		if (pte_present(value) && pte_page(value) == page) {
			folio_mark_dirty(folio);
			marked = true;
		}
		pte_unmap_unlock(ptep, ptl);
	}
	user_walk_end(&walk);
	if (!marked && (folio_test_anon(folio) || folio_test_swapbacked(folio)))
		folio_set_dirty(folio);
}

#ifdef UML_HOST_DARWIN
static void darwin_uaccess_checkpoint(bool may_resched)
{
	if (!may_resched || !um_get_signals())
		return;

	/*
	 * The fault-enabled half of a futex access can retry this path while a
	 * sibling changes the same mm.  Native preemption normally bounds that
	 * kernel loop.  Darwin's cooperative PREEMPT_NONE carriers instead need
	 * an explicit safe point after all mmap and page-table locks have gone.
	 *
	 * The may_resched and logical-IRQ gates exclude atomic futex operations and
	 * any caller that cannot safely enter Linux interrupt code.  Without
	 * CONFIG_PREEMPTION, cond_resched() polls the per-CPU deadline before
	 * testing need_resched, because the cooperative timer is what raises that
	 * request and wakes the RCU grace-period thread.  It then schedules when
	 * requested and reports an urgent RCU quiescent state when no task switch
	 * is required.
	 */
	BUILD_BUG_ON(IS_ENABLED(CONFIG_PREEMPTION));
	cond_resched();
}
#endif

static struct page *maybe_map(unsigned long virt, int is_write)
{
	struct page *page;
	int dummy_code;

	/*
	 * A sibling thread can replace or remove current's PTE while this task is
	 * in a syscall.  The old UML walk sampled that PTE without its lock and
	 * then used the physical page after it could already have been recycled.
	 * pin_user_mapping() samples the entry under the appropriate page-table
	 * lock and returns a reference without changing the long-standing UML
	 * fault contract.  On a miss, handle_uaccess_fault() still performs
	 * demand paging, COW, and stack expansion, and the lookup runs again.
	 *
	 * The fault and that lookup do not share one hold of mmap_lock.  A
	 * sibling's fork() queued behind the fault takes the lock first and
	 * write-protects every private PTE again, and reclaim or migration can
	 * unmap the page without the lock at all.  Native uaccess re-executes
	 * its access after every fault until the fault handler gives up, so a
	 * miss here likewise ends only when handle_uaccess_fault() fails or the
	 * task is dying; a lost race is never -EFAULT.
	 */
	while ((page = pin_user_mapping(current->mm, virt, is_write)) == NULL) {
		if (handle_uaccess_fault(virt, is_write, &dummy_code) ||
		    fatal_signal_pending(current))
			return NULL;
#ifdef UML_HOST_DARWIN
		/* Only a fault that may sleep gets here. */
		darwin_uaccess_checkpoint(true);
#endif
	}
	if (IS_ERR(page))
		return NULL;

#ifdef UML_HOST_DARWIN
	/* A task can resume inside a syscall after a child left a different mm
	 * active.  Restore the current generation and verify that a concurrently
	 * replaced PTE did not leave stale software-MMU mapping metadata.
	 */
	{
		unsigned long generation =
			current->mm->context.id.darwin_generation;
		unsigned long long offset;
		unsigned long phys = page_to_phys(page);
		int fd = phys_mapping(phys, &offset);

		if (fd < 0 || darwin_uml_vm_activate(generation) < 0)
			goto fail;
		/* The software MMU can still map virt to a page this PTE no
		 * longer names, for example after a sibling's copy-on-write.
		 * Either side may be the stale one, so the pinned page is
		 * never installed: the host discards a mapping that names
		 * other backing and leaves an absent or equal one as it is.
		 * This access goes through the kernel's alias of the page;
		 * the guest's next access to a discarded virt faults, and a
		 * walker replays the current PTE.
		 */
		if (darwin_uml_vm_discard_if_stale(virt, fd, offset) < 0)
			goto fail;
	}
#endif

	return page;

#ifdef UML_HOST_DARWIN
fail:
	unpin_user_mapping(page, is_write);
	return NULL;
#endif
}

static int do_op_one_page(unsigned long addr, int len, int is_write,
		 int (*op)(unsigned long addr, int len, void *arg), void *arg)
{
	struct page *page;
	unsigned long user_addr = addr;
	int n;
	bool may_sleep = !faulthandler_disabled();

	page = maybe_map(addr, is_write);
#ifdef UML_HOST_DARWIN
	/* The kernel physical alias is assembled in a private 16 KiB Darwin
	 * shadow.  Refresh it from the shared physical backing before uaccess so
	 * it cannot read or later copy bytes which predate a sibling guest thread.
	 * A page that cannot be refreshed fails like one that cannot be mapped.
	 */
	if (page != NULL && darwin_uml_vm_sync_from_backing(
			(unsigned long)page_address(page)) < 0) {
		unpin_user_mapping(page, is_write);
		page = NULL;
	}
#endif
	if (!page) {
#ifdef UML_HOST_DARWIN
		darwin_uaccess_checkpoint(may_sleep);
#endif
		return -1;
	}

#ifdef CONFIG_64BIT
	pagefault_disable();
	addr = (unsigned long) page_address(page) +
		(addr & ~PAGE_MASK);
#else
	addr = (unsigned long) kmap_atomic(page) +
		(addr & ~PAGE_MASK);
#endif
	n = (*op)(addr, len, arg);

#ifdef CONFIG_64BIT
	pagefault_enable();
#else
	kunmap_atomic((void *)addr);
#endif

#ifdef UML_HOST_DARWIN
	/* A write through the physical alias is authoritative only for the range
	 * touched by this operation.  Copying the complete 4 KiB shadow would
	 * overwrite concurrent userspace writes to unrelated bytes in the page.
	 */
	if (is_write && n >= 0 && len != 0 &&
	    darwin_uml_vm_sync_from_buffer(user_addr, (void *)addr, len) < 0)
		n = -1;
#endif

	if (is_write && n >= 0)
		mark_user_page_dirty(user_addr, page, may_sleep);
	unpin_user_mapping(page, is_write);
#ifdef UML_HOST_DARWIN
	darwin_uaccess_checkpoint(may_sleep);
#endif
	return n;
}

static long buffer_op(unsigned long addr, int len, int is_write,
		      int (*op)(unsigned long, int, void *), void *arg)
{
	long size, remain, n;

	/* The native access ignores the top byte, as TBI0 does; access_ok()
	 * already decided whether this task may pass a tag. */
	addr = untagged_addr(addr);
	size = min(PAGE_ALIGN(addr) - addr, (unsigned long) len);
	remain = len;

	n = do_op_one_page(addr, size, is_write, op, arg);
	if (n != 0) {
		remain = (n < 0 ? remain : 0);
		goto out;
	}

	addr += size;
	remain -= size;
	if (remain == 0)
		goto out;

	while (addr < ((addr + remain) & PAGE_MASK)) {
		n = do_op_one_page(addr, PAGE_SIZE, is_write, op, arg);
		if (n != 0) {
			remain = (n < 0 ? remain : 0);
			goto out;
		}

		addr += PAGE_SIZE;
		remain -= PAGE_SIZE;
	}
	if (remain == 0)
		goto out;

	n = do_op_one_page(addr, remain, is_write, op, arg);
	if (n != 0) {
		remain = (n < 0 ? remain : 0);
		goto out;
	}

	return 0;
 out:
	return remain;
}

static int copy_chunk_from_user(unsigned long from, int len, void *arg)
{
	unsigned long *to_ptr = arg, to = *to_ptr;

	memcpy((void *) to, (void *) from, len);
	*to_ptr += len;
	return 0;
}

unsigned long raw_copy_from_user(void *to, const void __user *from, unsigned long n)
{
	return buffer_op((unsigned long) from, n, 0, copy_chunk_from_user, &to);
}
EXPORT_SYMBOL(raw_copy_from_user);

static int copy_chunk_to_user(unsigned long to, int len, void *arg)
{
	unsigned long *from_ptr = arg, from = *from_ptr;

	memcpy((void *) to, (void *) from, len);
	*from_ptr += len;
	return 0;
}

unsigned long raw_copy_to_user(void __user *to, const void *from, unsigned long n)
{
	return buffer_op((unsigned long) to, n, 1, copy_chunk_to_user, &from);
}
EXPORT_SYMBOL(raw_copy_to_user);

static int strncpy_chunk_from_user(unsigned long from, int len, void *arg)
{
	char **to_ptr = arg, *to = *to_ptr;
	int n;

	/*
	 * Copy only the string.  strncpy() would also zero the rest of the
	 * chunk, which runs to the end of the user page, one byte at a time.
	 * The native strncpy_from_user() does not pad either.
	 */
	n = strnlen((void *) from, len);
	memcpy(to, (void *) from, n);
	*to_ptr += n;

	if (n < len) {
		to[n] = '\0';
		return 1;
	}
	return 0;
}

long strncpy_from_user(char *dst, const char __user *src, long count)
{
	long n;
	char *ptr = dst;

	if (!access_ok(src, 1))
		return -EFAULT;
	n = buffer_op((unsigned long) src, count, 0, strncpy_chunk_from_user,
		      &ptr);
	if (n != 0)
		return -EFAULT;
	return strnlen(dst, count);
}
EXPORT_SYMBOL(strncpy_from_user);

static int clear_chunk(unsigned long addr, int len, void *unused)
{
	memset((void *) addr, 0, len);
	return 0;
}

unsigned long __clear_user(void __user *mem, unsigned long len)
{
	return buffer_op((unsigned long) mem, len, 1, clear_chunk, NULL);
}
EXPORT_SYMBOL(__clear_user);

static int strnlen_chunk(unsigned long str, int len, void *arg)
{
	int *len_ptr = arg, n;

	n = strnlen((void *) str, len);
	*len_ptr += n;

	if (n < len)
		return 1;
	return 0;
}

long strnlen_user(const char __user *str, long len)
{
	int count = 0, n;

	if (!access_ok(str, 1))
		return 0;
	n = buffer_op((unsigned long) str, len, 0, strnlen_chunk, &count);
	if (n == 0)
		return count + 1;
	return 0;
}
EXPORT_SYMBOL(strnlen_user);

/**
 * arch_futex_atomic_op_inuser() - Atomic arithmetic operation with constant
 *			  argument and comparison of the previous
 *			  futex value with another constant.
 *
 * @op:		operation to execute
 * @oparg:	argument to operation
 * @oval:	old value at uaddr
 * @uaddr:	pointer to user space address
 *
 * Return:
 * 0 - On success
 * -EFAULT - User access resulted in a page fault
 * -EAGAIN - Atomic operation was unable to complete due to contention
 * -ENOSYS - Operation not supported
 */

int arch_futex_atomic_op_inuser(int op, u32 oparg, int *oval, u32 __user *uaddr)
{
	u32 oldval, newval, observed;
	int ret;
	struct page *page;
	unsigned long addr = untagged_addr((unsigned long) uaddr);
	unsigned long user_addr = addr;

	ret = -EFAULT;
	if (!access_ok(uaddr, sizeof(*uaddr)))
		return -EFAULT;
	page = maybe_map(addr, 1);
	if (page == NULL)
		return -EFAULT;
	preempt_disable();

#ifdef CONFIG_64BIT
	pagefault_disable();
	addr = (unsigned long) page_address(page) +
			(((unsigned long) addr) & ~PAGE_MASK);
#else
	addr = (unsigned long) kmap_atomic(page) +
		((unsigned long) addr & ~PAGE_MASK);
#endif
	uaddr = (u32 *) addr;
	oldval = READ_ONCE(*uaddr);
	ret = 0;
	/* Native userspace on another vCPU can modify this word concurrently. */
	for (;;) {
		switch (op) {
		case FUTEX_OP_SET:
			newval = oparg;
			break;
		case FUTEX_OP_ADD:
			newval = oldval + oparg;
			break;
		case FUTEX_OP_OR:
			newval = oldval | oparg;
			break;
		case FUTEX_OP_ANDN:
			newval = oldval & ~oparg;
			break;
		case FUTEX_OP_XOR:
			newval = oldval ^ oparg;
			break;
		default:
			ret = -ENOSYS;
			goto out_atomic;
		}
		observed = cmpxchg(uaddr, oldval, newval);
		if (observed == oldval)
			break;
		oldval = observed;
	}
out_atomic:
#ifdef CONFIG_64BIT
	pagefault_enable();
#else
	kunmap_atomic((void *)addr);
#endif

	preempt_enable();
	if (ret == 0)
		mark_user_page_dirty(user_addr, page, false);
	unpin_user_mapping(page, 1);

	if (ret == 0)
		*oval = oldval;

	return ret;
}
EXPORT_SYMBOL(arch_futex_atomic_op_inuser);

/**
 * futex_atomic_cmpxchg_inatomic() - Compare and exchange the content of the
 *				uaddr with newval if the current value is
 *				oldval.
 * @uval:	pointer to store content of @uaddr
 * @uaddr:	pointer to user space address
 * @oldval:	old value
 * @newval:	new value to store to @uaddr
 *
 * Return:
 * 0 - On success
 * -EFAULT - User access resulted in a page fault
 * -EAGAIN - Atomic operation was unable to complete due to contention
 */

int futex_atomic_cmpxchg_inatomic(u32 *uval, u32 __user *uaddr,
			      u32 oldval, u32 newval)
{
	struct page *page;
	unsigned long user_addr = untagged_addr((unsigned long)uaddr);
	int ret = -EFAULT;

	if (!access_ok(uaddr, sizeof(*uaddr)))
		return -EFAULT;

	uaddr = (u32 __user *)user_addr;
	page = maybe_map((unsigned long) uaddr, 1);
	if (page == NULL)
		return -EFAULT;
	preempt_disable();

#ifdef CONFIG_64BIT
	pagefault_disable();
	uaddr = page_address(page) + (((unsigned long) uaddr) & ~PAGE_MASK);
#else
	uaddr = kmap_atomic(page) + ((unsigned long) uaddr & ~PAGE_MASK);
#endif

	/* Return the value observed by the atomic operation itself. */
	*uval = cmpxchg(uaddr, oldval, newval);

#ifdef CONFIG_64BIT
	pagefault_enable();
#else
	kunmap_atomic(uaddr);
#endif
	ret = 0;

	preempt_enable();
	/* A failed compare wrote nothing. */
	if (ret == 0 && *uval == oldval)
		mark_user_page_dirty(user_addr, page, false);
	unpin_user_mapping(page, 1);
	return ret;
}
EXPORT_SYMBOL(futex_atomic_cmpxchg_inatomic);

#ifdef CONFIG_UML_ARM64_AARCH32
/**
 * uml_xchg_user() - Atomically exchange a byte or a word of user memory.
 *
 * @uaddr:	user address of the byte, or of the word, which must be
 *		aligned
 * @size:	1 or 4
 * @value:	the value to store, replaced by the previous contents of the
 *		location, zero-extended
 *
 * It is SWP and SWPB for an AArch32 task.  The exchange is one host atomic
 * instruction on the page's kernel alias, which is the memory the engines'
 * software MMU maps for the task, as for the futex operations above.  It
 * is therefore atomic against exclusive pairs, atomic instructions and
 * futex operations on other vCPUs.  Unlike them it may sleep, to
 * demand-page or copy the page.
 *
 * Return:
 * 0 - On success
 * -EFAULT - The access is refused: the address is not a user address, it is
 *	     misaligned, or the page cannot be mapped for writing
 */
int uml_xchg_user(void __user *uaddr, unsigned int size, u32 *value)
{
	unsigned long addr = (unsigned long)uaddr;
	struct page *page;
	void *alias;

	might_sleep();
	if ((size != 1 && size != 4) || (addr & (size - 1)) ||
	    !access_ok(uaddr, size))
		return -EFAULT;
	page = maybe_map(addr, 1);
	if (page == NULL)
		return -EFAULT;

	preempt_disable();
	pagefault_disable();
	alias = page_address(page) + (addr & ~PAGE_MASK);
	if (size == 1)
		*value = xchg((u8 *)alias, (u8)*value);
	else
		*value = xchg((u32 *)alias, *value);
	pagefault_enable();
	preempt_enable();

	mark_user_page_dirty(addr, page, true);
	unpin_user_mapping(page, 1);
	return 0;
}
#endif
