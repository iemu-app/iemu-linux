// SPDX-License-Identifier: GPL-2.0

#include <arch.h>
#include <linux/extable.h>
#include <asm/extable.h>
#include <sysdep/ptrace.h>

int arch_fixup(unsigned long address, struct uml_pt_regs *regs)
{
	const struct exception_table_entry *fixup;

	fixup = search_exception_tables(address);
	if (!fixup)
		return 0;

	UPT_IP(regs) = (unsigned long)&fixup->fixup + fixup->fixup;
	return 1;
}

void mc_set_rip(void *machine_context, void *target)
{
#ifdef UML_HOST_DARWIN
	extern void darwin_mc_set_rip(void *, void *);

	darwin_mc_set_rip(machine_context, target);
#else
	(void)machine_context;
	(void)target;
#endif
}
