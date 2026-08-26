/* SPDX-License-Identifier: GPL-2.0 */
#ifndef __UM_DARWIN_ADDRESS_SPACE_H
#define __UM_DARWIN_ADDRESS_SPACE_H

extern unsigned long uml_physmem;
extern unsigned long uml_darwin_native_end;

static inline unsigned long uml_darwin_native_address_start(void)
{
	return uml_physmem;
}

static inline unsigned long uml_darwin_native_address_end(void)
{
	return uml_darwin_native_end;
}

static inline int uml_darwin_guest_range(unsigned long address,
					 unsigned long length)
{
	unsigned long native_start = uml_darwin_native_address_start();
	unsigned long native_end = uml_darwin_native_address_end();
	unsigned long end;

	if (address >= UML_DARWIN_GUEST_ADDRESS_LIMIT ||
	    (address >= native_start &&
	     address < native_end))
		return 0;
	if (length == 0)
		return 1;
	if (length > UML_DARWIN_GUEST_ADDRESS_LIMIT - address)
		return 0;
	end = address + length;
	return end <= native_start ||
		address >= native_end;
}

#endif
