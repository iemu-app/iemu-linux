// SPDX-License-Identifier: GPL-2.0-only
/*
 * Map the vDSO into an arm64 UML guest task.
 *
 * The image is the ELF object that this directory builds: the system calls
 * that tell the time, each a plain system call.  Every task gets the same
 * read-only pages, mapped where the task's address space has room, as native
 * arm64 does, and finds them through AT_SYSINFO_EHDR.
 */

#include <linux/binfmts.h>
#include <linux/elf.h>
#include <linux/init.h>
#include <linux/mm.h>
#include <linux/printk.h>
#include <linux/sched.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <asm/elf.h>

extern char uml_arm64_vdso_start[], uml_arm64_vdso_end[];

static unsigned long vdso_pages __ro_after_init;

static int vdso_mremap(const struct vm_special_mapping *sm,
		       struct vm_area_struct *new_vma)
{
	current->mm->context.vdso = new_vma->vm_start;
	return 0;
}

static struct vm_special_mapping vdso_mapping __ro_after_init = {
	.name	= "[vdso]",
	.mremap	= vdso_mremap,
};

static int __init vdso_init(void)
{
	size_t size = uml_arm64_vdso_end - uml_arm64_vdso_start;
	struct page **pagelist;
	unsigned long i;

	if (memcmp(uml_arm64_vdso_start, ELFMAG, SELFMAG)) {
		pr_err("vDSO is not a valid ELF object\n");
		return -EINVAL;
	}

	vdso_pages = DIV_ROUND_UP(size, PAGE_SIZE);
	/* The special mapping's page list ends with a null entry. */
	pagelist = kcalloc(vdso_pages + 1, sizeof(*pagelist), GFP_KERNEL);
	if (!pagelist)
		goto oom;

	for (i = 0; i < vdso_pages; i++) {
		size_t chunk = min_t(size_t, size - i * PAGE_SIZE, PAGE_SIZE);

		pagelist[i] = alloc_page(GFP_KERNEL | __GFP_ZERO);
		if (!pagelist[i])
			goto oom_pages;
		memcpy(page_address(pagelist[i]),
		       uml_arm64_vdso_start + i * PAGE_SIZE, chunk);
	}
	vdso_mapping.pages = pagelist;
	return 0;

oom_pages:
	while (i--)
		__free_page(pagelist[i]);
	kfree(pagelist);
oom:
	pr_err("cannot allocate the vDSO; tasks start without one\n");
	return -ENOMEM;
}
subsys_initcall(vdso_init);

int uml_arm64_vdso_map(struct mm_struct *mm)
{
	unsigned long len = vdso_pages << PAGE_SHIFT;
	struct vm_area_struct *vma;
	unsigned long base;

	if (!vdso_mapping.pages)
		return 0;

	base = get_unmapped_area(NULL, 0, len, 0, 0);
	if (IS_ERR_VALUE(base))
		return base;

	/*
	 * As native arm64 maps its vDSO: sealed where system mappings are, and
	 * writable only by a debugger's copy-on-write.
	 */
	vma = _install_special_mapping(mm, base, len,
				       VM_READ | VM_EXEC | VM_MAYREAD |
				       VM_MAYWRITE | VM_MAYEXEC |
				       VM_SEALED_SYSMAP, &vdso_mapping);
	if (IS_ERR(vma))
		return PTR_ERR(vma);

	mm->context.vdso = base;
	return 0;
}
