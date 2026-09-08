// SPDX-License-Identifier: GPL-2.0+
/*
 * Capture buffers a renderer can import.
 *
 * A client that decodes into a buffer it then renders from asks for MMAP
 * buffers and exports them, because that is what the V4L2 stateful decoder
 * interface offers it. Guest pages cannot answer that: the renderer imports
 * host memory, so a buffer made of guest pages is rejected at import and the
 * client falls back to a copy. These buffers are host-visible Virtio-GPU
 * blobs instead, so the same allocation is what the decoder fills, what the
 * client maps, and what the renderer imports.
 *
 * Without a Virtio-GPU device able to allocate them the queue keeps its
 * ordinary allocator, and the capture path behaves exactly as before.
 */
#include <linux/dma-buf.h>
#include <linux/module.h>
#include <linux/refcount.h>
#include <linux/slab.h>
#include <linux/virtio_gpu_host_blob.h>

#include <media/videobuf2-dma-sg.h>

#include "virtio_video.h"

struct virtio_video_blob_buffer {
	/*
	 * Names the allocator and comes first: the operations below are also
	 * called with the state of an imported buffer, which is the
	 * scatter-list implementation's and starts with a device pointer, and
	 * only this word tells the two apart where no buffer is passed.
	 */
	const struct vb2_mem_ops *ops;
	struct virtio_gpu_host_blob *blob;
	unsigned long size;
};

static void *virtio_video_blob_alloc(struct vb2_buffer *vb, struct device *dev,
				     unsigned long size)
{
	struct virtio_video_blob_buffer *buffer;

	buffer = kzalloc(sizeof(*buffer), GFP_KERNEL);
	if (!buffer)
		return ERR_PTR(-ENOMEM);

	buffer->blob = virtio_gpu_host_blob_create(size);
	if (IS_ERR(buffer->blob)) {
		void *err = ERR_CAST(buffer->blob);

		kfree(buffer);
		return err;
	}

	buffer->ops = &virtio_video_blob_memops;
	buffer->size = size;

	return buffer;
}

static void virtio_video_blob_put(void *buf_priv)
{
	struct virtio_video_blob_buffer *buffer = buf_priv;

	if (!buffer)
		return;

	virtio_gpu_host_blob_destroy(buffer->blob);
	kfree(buffer);
}

static int virtio_video_blob_mmap(void *buf_priv, struct vm_area_struct *vma)
{
	struct virtio_video_blob_buffer *buffer = buf_priv;

	if (!buffer)
		return -EINVAL;

	return virtio_gpu_host_blob_mmap(buffer->blob, vma);
}

/*
 * The exported descriptor is the blob's own, so an importer resolves it to the
 * memory the host already owns rather than to anything this driver copies.
 */
static struct dma_buf *virtio_video_blob_get_dmabuf(struct vb2_buffer *vb,
						    void *buf_priv,
						    unsigned long flags)
{
	struct virtio_video_blob_buffer *buffer = buf_priv;
	struct dma_buf *dbuf;

	if (!buffer)
		return NULL;

	dbuf = virtio_gpu_host_blob_export(buffer->blob, flags);

	return IS_ERR(dbuf) ? NULL : dbuf;
}

static unsigned int virtio_video_blob_num_users(void *buf_priv)
{
	struct virtio_video_blob_buffer *buffer = buf_priv;

	if (!buffer)
		return 0;

	/* An imported buffer is counted by the implementation that attached it. */
	if (buffer->ops != &virtio_video_blob_memops)
		return vb2_dma_sg_memops.num_users(buf_priv);

	return virtio_gpu_host_blob_users(buffer->blob);
}

/*
 * The cookie of a buffer this driver allocated is the blob itself, which
 * virtio_video_blob_region() reads. An imported buffer's is its scatter list,
 * which vb2_dma_sg_plane_desc() reads, so each memory type answers with its own
 * implementation's; returning the blob's for an imported buffer made the
 * driver read the attachment as a scatter list, find no entries in it and
 * refuse every import.
 */
static void *virtio_video_blob_cookie(struct vb2_buffer *vb, void *buf_priv)
{
	if (vb->memory == VB2_MEMORY_DMABUF)
		return vb2_dma_sg_memops.cookie(vb, buf_priv);

	return buf_priv;
}

/*
 * Imported buffers keep the scatter-list implementation: their memory belongs
 * to whoever exported it and nothing here allocates it. Only the allocating
 * half of the contract is replaced, which is why the table is built from that
 * implementation rather than written out.
 *
 * Cache maintenance is dropped with it. A host-visible blob is not guest RAM:
 * the host reaches it through its own mapping, and this host's transport
 * copies an imported guest-page buffer through that same mapping, so there is
 * no device writing behind the guest's back for a sync to order against.
 */
struct vb2_mem_ops virtio_video_blob_memops;
static bool virtio_video_blob_memops_ready;

void virtio_video_blob_init_memops(void)
{
	if (virtio_video_blob_memops_ready)
		return;
	virtio_video_blob_memops_ready = true;
	virtio_video_blob_memops = vb2_dma_sg_memops;
	virtio_video_blob_memops.alloc = virtio_video_blob_alloc;
	virtio_video_blob_memops.put = virtio_video_blob_put;
	virtio_video_blob_memops.mmap = virtio_video_blob_mmap;
	virtio_video_blob_memops.get_dmabuf = virtio_video_blob_get_dmabuf;
	virtio_video_blob_memops.num_users = virtio_video_blob_num_users;
	virtio_video_blob_memops.cookie = virtio_video_blob_cookie;
	virtio_video_blob_memops.vaddr = NULL;
	virtio_video_blob_memops.prepare = NULL;
	virtio_video_blob_memops.finish = NULL;
	virtio_video_blob_memops.get_userptr = NULL;
	virtio_video_blob_memops.put_userptr = NULL;
}

bool virtio_video_blob_capture(struct virtio_video_device *vvd)
{
	/*
	 * The host resolves such a buffer by its shared-memory region, so a
	 * device that cannot be told about one keeps guest pages.
	 */
	return vvd->supp_shm_region && virtio_gpu_host_blob_available();
}

int virtio_video_blob_region(struct vb2_buffer *vb, unsigned int plane,
			     u8 *region_id, u64 *offset, u64 *size)
{
	struct virtio_video_blob_buffer *buffer = vb2_plane_cookie(vb, plane);

	if (!buffer)
		return -ENODEV;

	return virtio_gpu_host_blob_region(buffer->blob, region_id, offset,
					   size);
}
