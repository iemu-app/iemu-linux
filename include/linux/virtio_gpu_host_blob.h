/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Host-visible Virtio-GPU blobs for in-kernel consumers.
 *
 * A guest driver that has to hand one of its buffers to the host renderer
 * cannot do it with guest pages: a renderer that imports host memory has no
 * way to name them. Such a buffer is allocated as a host-visible Virtio-GPU
 * blob instead. The host owns the memory, the guest reaches it through the
 * shared-memory aperture, and any renderer context can attach it, so the same
 * buffer serves both the driver that fills it and the client that renders
 * from it.
 *
 * Every allocation is a multiple of the aperture's mapping granule, which is
 * the host page size rather than the guest's, so a buffer is mappable in both
 * guest page profiles.
 */
#ifndef _LINUX_VIRTIO_GPU_HOST_BLOB_H
#define _LINUX_VIRTIO_GPU_HOST_BLOB_H

#include <linux/types.h>

struct dma_buf;
struct vm_area_struct;
struct virtio_gpu_host_blob;

#if IS_REACHABLE(CONFIG_DRM_VIRTIO_GPU)
/* True once a Virtio-GPU device that can allocate host-visible blobs is up. */
bool virtio_gpu_host_blob_available(void);
struct virtio_gpu_host_blob *virtio_gpu_host_blob_create(size_t size);
void virtio_gpu_host_blob_destroy(struct virtio_gpu_host_blob *blob);
/* Names the blob for another virtio device: its aperture region and offset. */
int virtio_gpu_host_blob_region(struct virtio_gpu_host_blob *blob,
				u8 *region_id, u64 *offset, u64 *size);
/* How many references the blob has, one per live user mapping plus the owner. */
unsigned int virtio_gpu_host_blob_users(struct virtio_gpu_host_blob *blob);
int virtio_gpu_host_blob_mmap(struct virtio_gpu_host_blob *blob,
			      struct vm_area_struct *vma);
struct dma_buf *virtio_gpu_host_blob_export(struct virtio_gpu_host_blob *blob,
					    int flags);
#else
static inline bool virtio_gpu_host_blob_available(void)
{
	return false;
}

static inline struct virtio_gpu_host_blob *virtio_gpu_host_blob_create(size_t size)
{
	return ERR_PTR(-ENODEV);
}

static inline void virtio_gpu_host_blob_destroy(struct virtio_gpu_host_blob *blob)
{
}

static inline int virtio_gpu_host_blob_region(struct virtio_gpu_host_blob *blob,
					      u8 *region_id, u64 *offset,
					      u64 *size)
{
	return -ENODEV;
}

static inline unsigned int
virtio_gpu_host_blob_users(struct virtio_gpu_host_blob *blob)
{
	return 0;
}

static inline int virtio_gpu_host_blob_mmap(struct virtio_gpu_host_blob *blob,
					    struct vm_area_struct *vma)
{
	return -ENODEV;
}

static inline struct dma_buf *
virtio_gpu_host_blob_export(struct virtio_gpu_host_blob *blob, int flags)
{
	return ERR_PTR(-ENODEV);
}
#endif

#endif /* _LINUX_VIRTIO_GPU_HOST_BLOB_H */
