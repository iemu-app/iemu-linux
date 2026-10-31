// SPDX-License-Identifier: GPL-2.0
/*
 * Host-visible blobs for in-kernel consumers.
 *
 * The renderer allocates a logically contiguous host shared-memory blob when a
 * context asks for a mappable blob that names no existing host object. That
 * allocation needs no rendering object of its own, and any context can attach
 * the resource afterwards, which is what lets a buffer another driver filled
 * be rendered from. This file owns one renderer context for the kernel and
 * hands out such blobs.
 */
#include "virtgpu_drv.h"

#include <linux/dma-buf.h>
#include <linux/err.h>
#include <linux/mutex.h>
#include <linux/sizes.h>
#include <linux/virtio_gpu_host_blob.h>


#define VIRTIO_GPU_HOST_VISIBLE_ALIGNMENT	SZ_16K

/*
 * One device serves the kernel. A second one would need its consumers to say
 * which renderer their buffer has to be visible to, and nothing asks that.
 */
static DEFINE_MUTEX(virtio_gpu_host_blob_lock);
static struct virtio_gpu_device *virtio_gpu_host_blob_vgdev;
static u32 virtio_gpu_host_blob_ctx_id;

void virtio_gpu_host_blob_register(struct virtio_gpu_device *vgdev)
{
	mutex_lock(&virtio_gpu_host_blob_lock);
	if (!virtio_gpu_host_blob_vgdev)
		virtio_gpu_host_blob_vgdev = vgdev;
	mutex_unlock(&virtio_gpu_host_blob_lock);
}

void virtio_gpu_host_blob_unregister(struct virtio_gpu_device *vgdev)
{
	mutex_lock(&virtio_gpu_host_blob_lock);
	if (virtio_gpu_host_blob_vgdev == vgdev) {
		if (virtio_gpu_host_blob_ctx_id) {
			virtio_gpu_cmd_context_destroy(vgdev,
						       virtio_gpu_host_blob_ctx_id);
			virtio_gpu_notify(vgdev);
			ida_free(&vgdev->ctx_id_ida,
				 virtio_gpu_host_blob_ctx_id - 1);
			virtio_gpu_host_blob_ctx_id = 0;
		}
		virtio_gpu_host_blob_vgdev = NULL;
	}
	mutex_unlock(&virtio_gpu_host_blob_lock);
}

/* Callers hold virtio_gpu_host_blob_lock. */
static struct virtio_gpu_device *virtio_gpu_host_blob_device(void)
{
	struct virtio_gpu_device *vgdev = virtio_gpu_host_blob_vgdev;

	if (!vgdev || !vgdev->has_virgl_3d || !vgdev->has_resource_blob ||
	    !vgdev->has_host_visible || !vgdev->has_context_init)
		return NULL;
	if (!(vgdev->capset_id_mask & (1ULL << VIRTIO_GPU_CAPSET_VENUS)))
		return NULL;

	return vgdev;
}

bool virtio_gpu_host_blob_available(void)
{
	bool available;

	mutex_lock(&virtio_gpu_host_blob_lock);
	available = virtio_gpu_host_blob_device() != NULL;
	mutex_unlock(&virtio_gpu_host_blob_lock);

	return available;
}
EXPORT_SYMBOL_GPL(virtio_gpu_host_blob_available);

/* Callers hold virtio_gpu_host_blob_lock. */
static int virtio_gpu_host_blob_context(struct virtio_gpu_device *vgdev,
					u32 *ctx_id)
{
	static const char name[] = "kernel-host-blob";
	int handle;

	if (virtio_gpu_host_blob_ctx_id) {
		*ctx_id = virtio_gpu_host_blob_ctx_id;
		return 0;
	}

	handle = ida_alloc(&vgdev->ctx_id_ida, GFP_KERNEL);
	if (handle < 0)
		return handle;

	virtio_gpu_host_blob_ctx_id = handle + 1;
	/*
	 * The renderer decides how to serve a blob from the context's capset,
	 * and only the Venus one answers a blob that names no host object.
	 */
	virtio_gpu_cmd_context_create(vgdev, virtio_gpu_host_blob_ctx_id,
				      VIRTIO_GPU_CAPSET_VENUS,
				      sizeof(name) - 1, name);
	*ctx_id = virtio_gpu_host_blob_ctx_id;

	return 0;
}

struct virtio_gpu_host_blob *virtio_gpu_host_blob_create(size_t size)
{
	struct virtio_gpu_object_params params = { 0 };
	struct virtio_gpu_device *vgdev;
	struct virtio_gpu_object *bo;
	u32 ctx_id;
	int ret;

	if (!size || size > SIZE_MAX - (VIRTIO_GPU_HOST_VISIBLE_ALIGNMENT - 1))
		return ERR_PTR(-EINVAL);

	mutex_lock(&virtio_gpu_host_blob_lock);
	vgdev = virtio_gpu_host_blob_device();
	if (!vgdev) {
		mutex_unlock(&virtio_gpu_host_blob_lock);
		return ERR_PTR(-ENODEV);
	}

	ret = virtio_gpu_host_blob_context(vgdev, &ctx_id);
	if (ret) {
		mutex_unlock(&virtio_gpu_host_blob_lock);
		return ERR_PTR(ret);
	}

	params.blob = true;
	params.blob_mem = VIRTGPU_BLOB_MEM_HOST3D;
	/*
	 * Exactly mappable: the renderer serves a blob from its own shared
	 * memory only when that is all the guest asked of it, and any further
	 * flag sends the request down the path that needs a host object.
	 */
	params.blob_flags = VIRTGPU_BLOB_FLAG_USE_MAPPABLE;
	params.blob_id = 0;
	params.ctx_id = ctx_id;
	params.size = ALIGN(size, VIRTIO_GPU_HOST_VISIBLE_ALIGNMENT);

	ret = virtio_gpu_vram_create(vgdev, &params, &bo, false);
	/*
	 * Queueing a command does not send it: the context, the blob and its
	 * mapping wait in the control queue until a caller notifies. A DRM
	 * client's ioctl does, this caller has no ioctl, and the first thing
	 * its client does is wait for the host's answer, so nothing else would
	 * send them until some other user of the device happened to.
	 */
	virtio_gpu_notify(vgdev);
	mutex_unlock(&virtio_gpu_host_blob_lock);
	if (ret)
		return ERR_PTR(ret);

	bo->host3d_blob = true;
	bo->blob_mem = params.blob_mem;
	bo->blob_flags = params.blob_flags;

	return (struct virtio_gpu_host_blob *)bo;
}
EXPORT_SYMBOL_GPL(virtio_gpu_host_blob_create);

void virtio_gpu_host_blob_destroy(struct virtio_gpu_host_blob *blob)
{
	struct virtio_gpu_object *bo = (struct virtio_gpu_object *)blob;

	drm_gem_object_put(&bo->base.base);
}
EXPORT_SYMBOL_GPL(virtio_gpu_host_blob_destroy);

int virtio_gpu_host_blob_region(struct virtio_gpu_host_blob *blob,
				u8 *region_id, u64 *offset, u64 *size)
{
	struct virtio_gpu_object *bo = (struct virtio_gpu_object *)blob;
	struct virtio_gpu_object_vram *vram;
	struct virtio_gpu_device *vgdev;

	vgdev = bo->base.base.dev->dev_private;
	vram = to_virtio_gpu_vram(bo);

	wait_event(vgdev->resp_wq, vram->map_state != STATE_INITIALIZING);
	if (vram->map_state != STATE_OK ||
	    !drm_mm_node_allocated(&vram->vram_node))
		return -ENXIO;

	*region_id = VIRTIO_GPU_SHM_ID_HOST_VISIBLE;
	*offset = vram->vram_node.start - vgdev->host_visible_region.addr;
	*size = vram->vram_node.size;

	return 0;
}
EXPORT_SYMBOL_GPL(virtio_gpu_host_blob_region);

unsigned int virtio_gpu_host_blob_users(struct virtio_gpu_host_blob *blob)
{
	struct virtio_gpu_object *bo = (struct virtio_gpu_object *)blob;

	/* Every user mapping holds its own reference through the vm ops. */
	return kref_read(&bo->base.base.refcount);
}
EXPORT_SYMBOL_GPL(virtio_gpu_host_blob_users);

int virtio_gpu_host_blob_mmap(struct virtio_gpu_host_blob *blob,
			      struct vm_area_struct *vma)
{
	struct virtio_gpu_object *bo = (struct virtio_gpu_object *)blob;
	struct drm_gem_object *obj = &bo->base.base;

	/*
	 * The object's own mmap subtracts the fake offset a user mapping
	 * carries. An in-kernel caller has already chosen the range, so give
	 * the call the offset it expects to remove.
	 */
	vma->vm_pgoff = drm_vma_node_start(&obj->vma_node);

	return obj->funcs->mmap(obj, vma);
}
EXPORT_SYMBOL_GPL(virtio_gpu_host_blob_mmap);

struct dma_buf *virtio_gpu_host_blob_export(struct virtio_gpu_host_blob *blob,
					    int flags)
{
	struct virtio_gpu_object *bo = (struct virtio_gpu_object *)blob;

	/*
	 * The driver's own exporter, not the generic one: an importer resolves
	 * a descriptor back to this object only when the descriptor carries
	 * Virtio-GPU's dma-buf ops, and only that exporter names the blob's
	 * shared-memory region to another virtio device.
	 */
	return virtgpu_gem_prime_export(&bo->base.base, flags);
}
EXPORT_SYMBOL_GPL(virtio_gpu_host_blob_export);
