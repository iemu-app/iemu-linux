#ifndef _ASM_UM_VMALLOC_H
#define _ASM_UM_VMALLOC_H

#ifdef UML_HOST_DARWIN
/*
 * A 16 KiB Darwin host page backs four 4 KiB guest pages. The host maps a
 * kernel slot as one shared page only when it covers one aligned group of
 * four consecutive frames; any other slot gets a private copy that other
 * aliases of its frames do not see.
 */
#define arch_vmap_group_order arch_vmap_group_order
static inline unsigned int arch_vmap_group_order(void)
{
	return 2;
}
#endif

#endif /* _ASM_UM_VMALLOC_H */
