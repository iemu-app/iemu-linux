/* SPDX-License-Identifier: GPL-2.0 */
/* 
 * Copyright (C) 2002 - 2007 Jeff Dike (jdike@{addtoit,linux.intel}.com)
 */

#ifndef __MEM_H__
#define __MEM_H__

extern int phys_mapping(unsigned long phys, unsigned long long *offset_out);
#ifdef UML_HOST_DARWIN
extern unsigned long uml_image_window_room(void);
#endif

#ifdef UML_HOST_DARWIN
#define UML_VHOST_USER_SHMEM_ALIGNMENT	(16ULL * 1024ULL)
#define UML_VHOST_USER_SHMEM_SIZE	(1024ULL * 1024ULL * 1024ULL)
#define UML_VHOST_USER_SHMEM_RESERVATION_SIZE \
	(UML_VHOST_USER_SHMEM_SIZE + 2 * UML_VHOST_USER_SHMEM_ALIGNMENT)

void uml_vhost_user_shmem_reserve(void);
int uml_vhost_user_shmem_claim(void *owner, unsigned long long size,
			       unsigned long long *phys_out,
			       unsigned long long *size_out);
int uml_vhost_user_shmem_map(void *owner, int fd,
			     unsigned long long fd_offset,
			     unsigned long long shm_offset,
			     unsigned long long length,
			     unsigned long long flags);
int uml_vhost_user_shmem_unmap(void *owner,
			       unsigned long long shm_offset,
			       unsigned long long length);
void uml_vhost_user_shmem_reset(void *owner);
void uml_vhost_user_shmem_release(void *owner);
#endif

extern unsigned long uml_physmem;
static inline unsigned long uml_to_phys(void *virt)
{
	return(((unsigned long) virt) - uml_physmem);
}

static inline void *uml_to_virt(unsigned long phys)
{
	return((void *) uml_physmem + phys);
}

#endif
