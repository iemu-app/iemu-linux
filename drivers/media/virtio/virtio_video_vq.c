// SPDX-License-Identifier: GPL-2.0+
/* Driver for virtio video device.
 *
 * Copyright 2020 OpenSynergy GmbH.
 *
 * Based on drivers/gpu/drm/virtio/virtgpu_vq.c
 * Copyright (C) 2015 Red Hat, Inc.
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program; if not, see <http://www.gnu.org/licenses/>.
 */

#include "virtio_video.h"

#define MAX_INLINE_CMD_SIZE   298
#define MAX_INLINE_RESP_SIZE  298
#define VBUFFER_SIZE          (sizeof(struct virtio_video_vbuffer) \
			       + MAX_INLINE_CMD_SIZE		   \
			       + MAX_INLINE_RESP_SIZE)

static int virtio_video_queue_event_buffer(struct virtio_video_device *vvd,
					   struct virtio_video_event *evt);
static void virtio_video_handle_event(struct virtio_video_device *vvd,
				      struct virtio_video_event *evt);

/*
 * A payload is allocated in chunks of a page, never as one piece: a scatter
 * list grows with the buffer it describes, and one in scattered pages is
 * hundreds of kilobytes, more than a guest with fragmented memory can always
 * find contiguous. The last chunk takes only what is left.
 */
struct virtio_video_payload *virtio_video_payload_alloc(size_t size)
{
	struct virtio_video_payload *payload;
	unsigned int nr_chunks, i;

	if (!size || size > VIRTIO_VIDEO_PAYLOAD_MAX)
		return ERR_PTR(-EINVAL);

	nr_chunks = DIV_ROUND_UP(size, VIRTIO_VIDEO_PAYLOAD_CHUNK);
	payload = kzalloc(struct_size(payload, sg, nr_chunks), GFP_KERNEL);
	if (!payload)
		return ERR_PTR(-ENOMEM);

	payload->size = size;
	payload->nr_chunks = nr_chunks;
	sg_init_table(payload->sg, nr_chunks);
	for (i = 0; i < nr_chunks; i++) {
		size_t len = min_t(size_t, size, VIRTIO_VIDEO_PAYLOAD_CHUNK);
		void *chunk = kzalloc(len, GFP_KERNEL);

		if (!chunk) {
			payload->nr_chunks = i;
			virtio_video_payload_free(payload);
			return ERR_PTR(-ENOMEM);
		}
		sg_set_buf(&payload->sg[i], chunk, len);
		size -= len;
	}

	return payload;
}

void virtio_video_payload_free(struct virtio_video_payload *payload)
{
	unsigned int i;

	if (!payload)
		return;

	for (i = 0; i < payload->nr_chunks; i++)
		kfree(sg_virt(&payload->sg[i]));
	kfree(payload);
}

/* Writes `len` bytes at `offset`, across the chunks they lie in. */
void virtio_video_payload_write(struct virtio_video_payload *payload,
				size_t offset, const void *data, size_t len)
{
	const u8 *src = data;

	if (WARN_ON_ONCE(offset > payload->size ||
			 len > payload->size - offset))
		return;

	while (len) {
		struct scatterlist *chunk =
			&payload->sg[offset / VIRTIO_VIDEO_PAYLOAD_CHUNK];
		size_t at = offset % VIRTIO_VIDEO_PAYLOAD_CHUNK;
		size_t n = min_t(size_t, len,
				 VIRTIO_VIDEO_PAYLOAD_CHUNK - at);

		memcpy(sg_virt(chunk) + at, src, n);
		offset += n;
		src += n;
		len -= n;
	}
}

/* Keeps the first `size` bytes, which were all that could be written. */
void virtio_video_payload_trim(struct virtio_video_payload *payload,
			       size_t size)
{
	unsigned int keep, i;

	if (WARN_ON_ONCE(!size || size > payload->size))
		return;

	keep = DIV_ROUND_UP(size, VIRTIO_VIDEO_PAYLOAD_CHUNK);
	for (i = keep; i < payload->nr_chunks; i++)
		kfree(sg_virt(&payload->sg[i]));
	payload->nr_chunks = keep;
	payload->size = size;
	payload->sg[keep - 1].length =
		size - (size_t)(keep - 1) * VIRTIO_VIDEO_PAYLOAD_CHUNK;
	sg_mark_end(&payload->sg[keep - 1]);
}

void virtio_video_resource_id_get(struct virtio_video_device *vvd, uint32_t *id)
{
	int handle;

	idr_preload(GFP_KERNEL);
	spin_lock(&vvd->resource_idr_lock);
	handle = idr_alloc(&vvd->resource_idr, NULL, 1, 0, GFP_NOWAIT);
	spin_unlock(&vvd->resource_idr_lock);
	idr_preload_end();
	*id = handle;
}

void virtio_video_resource_id_put(struct virtio_video_device *vvd, uint32_t id)
{
	spin_lock(&vvd->resource_idr_lock);
	idr_remove(&vvd->resource_idr, id);
	spin_unlock(&vvd->resource_idr_lock);
}

void virtio_video_stream_id_get(struct virtio_video_device *vvd,
				void *stream, uint32_t *id)
{
	int handle;

	idr_preload(GFP_KERNEL);
	spin_lock(&vvd->stream_idr_lock);
	handle = idr_alloc(&vvd->stream_idr, stream, 1, 0, 0);
	spin_unlock(&vvd->stream_idr_lock);
	idr_preload_end();
	*id = handle;
}

void virtio_video_stream_id_put(struct virtio_video_device *vvd, uint32_t id)
{
	spin_lock(&vvd->stream_idr_lock);
	idr_remove(&vvd->stream_idr, id);
	spin_unlock(&vvd->stream_idr_lock);
}

static bool vbuf_is_pending(struct virtio_video_device *vvd,
			    struct virtio_video_vbuffer *vbuf)
{
	struct virtio_video_vbuffer *entry;

	list_for_each_entry(entry, &vvd->pending_vbuf_list, pending_list_entry)
	{
		if (entry == vbuf && entry->id == vbuf->id)
			return true;
	}

	return false;
}

/*
 * A command that names its owner is pointed at by it for as long as it is
 * pending, and drops the pointer before its callback runs or it is freed, so
 * the owner can take the command back (virtio_video_cmd_orphan()) without
 * ever reaching a command that is gone. Under the queue's lock.
 */
static void vbuf_disown(struct virtio_video_vbuffer *vbuf)
{
	if (vbuf->owner) {
		*vbuf->owner = NULL;
		vbuf->owner = NULL;
	}
}

/* Frees a command on no list, apart from the data it was given. */
static void put_vbuf(struct virtio_video_device *vvd,
		     struct virtio_video_vbuffer *vbuf)
{
	if (vbuf->resp_buf != vbuf->buf + vbuf->size)
		kfree(vbuf->resp_buf);
	kmem_cache_free(vvd->vbufs, vbuf);
}

static void free_vbuf(struct virtio_video_device *vvd,
		      struct virtio_video_vbuffer *vbuf)
{
	vbuf_disown(vbuf);
	list_del(&vbuf->pending_list_entry);
	virtio_video_payload_free(vbuf->payload);
	put_vbuf(vvd, vbuf);
}

void virtio_video_cmd_cb(struct virtqueue *vq)
{
	struct virtio_video_device *vvd = vq->vdev->priv;
	struct virtio_video_vbuffer *vbuf;
	unsigned long flags;
	unsigned int len;

	spin_lock_irqsave(&vvd->commandq.qlock, flags);
	while (vvd->commandq.ready) {
		virtqueue_disable_cb(vq);

		while ((vbuf = virtqueue_get_buf(vq, &len))) {
			if (!vbuf_is_pending(vvd, vbuf))
				continue;

			/* Nothing waits for an answer its waiter gave up on. */
			if (vbuf->abandoned) {
				free_vbuf(vvd, vbuf);
				continue;
			}

			/* The used length is the device's word: keep it inside the buffer. */
			vbuf->resp_len = min_t(unsigned int, len, vbuf->resp_size);
			vbuf_disown(vbuf);
			if (vbuf->resp_cb)
				vbuf->resp_cb(vvd, vbuf);

			if (vbuf->is_sync) {
				vbuf->answered = true;
				complete(&vbuf->reclaimed);
			} else {
				free_vbuf(vvd, vbuf);
			}
		}

		if (unlikely(virtqueue_is_broken(vq)))
			break;

		if (virtqueue_enable_cb(vq))
			break;
	}
	spin_unlock_irqrestore(&vvd->commandq.qlock, flags);

	wake_up(&vvd->commandq.reclaim_queue);
}

/*
 * Handling an event sends commands and waits for their answers, so it runs
 * without the queue lock; the queue is touched only under it, while it is
 * still ready.
 */
void virtio_video_process_events(struct work_struct *work)
{
	struct virtio_video_device *vvd = container_of(work,
			struct virtio_video_device, eventq.work);
	struct virtqueue *vq;
	struct virtio_video_event *evt;
	unsigned int len;

	mutex_lock(&vvd->eventq.lock);
	while (vvd->eventq.ready) {
		vq = vvd->eventq.vq;
		virtqueue_disable_cb(vq);

		while ((evt = virtqueue_get_buf(vq, &len))) {
			mutex_unlock(&vvd->eventq.lock);
			if (len == sizeof(*evt))
				virtio_video_handle_event(vvd, evt);
			mutex_lock(&vvd->eventq.lock);
			if (!vvd->eventq.ready)
				goto out;
			virtio_video_queue_event_buffer(vvd, evt);
		}

		if (unlikely(virtqueue_is_broken(vq)))
			break;

		if (virtqueue_enable_cb(vq))
			break;
	}
out:
	mutex_unlock(&vvd->eventq.lock);
}

void virtio_video_event_cb(struct virtqueue *vq)
{
	struct virtio_video_device *vvd = vq->vdev->priv;

	schedule_work(&vvd->eventq.work);
}

static struct virtio_video_vbuffer *
virtio_video_get_vbuf(struct virtio_video_device *vvd, int size, int resp_size,
		      void *resp_buf, virtio_video_resp_cb resp_cb)
{
	struct virtio_video_vbuffer *vbuf;

	vbuf = kmem_cache_alloc(vvd->vbufs, GFP_KERNEL);
	if (!vbuf)
		return ERR_PTR(-ENOMEM);
	memset(vbuf, 0, VBUFFER_SIZE);

	BUG_ON(size > MAX_INLINE_CMD_SIZE);
	vbuf->buf = (void *)vbuf + sizeof(*vbuf);
	vbuf->size = size;

	vbuf->resp_cb = resp_cb;
	vbuf->resp_size = resp_size;
	/* Only a synchronous command may name a buffer of its caller. */
	vbuf->caller_resp = resp_buf;
	if (resp_size <= MAX_INLINE_RESP_SIZE) {
		vbuf->resp_buf = vbuf->buf + size;
	} else {
		vbuf->resp_buf = kzalloc(resp_size, GFP_KERNEL);
		if (!vbuf->resp_buf) {
			kmem_cache_free(vvd->vbufs, vbuf);
			return ERR_PTR(-ENOMEM);
		}
	}

	return vbuf;
}

int virtio_video_alloc_vbufs(struct virtio_video_device *vvd)
{
	/*
	 * A decoder and an encoder are two devices of this driver, and a slab
	 * cache that does not merge with another, as with slab_debug, needs a
	 * name of its own. When the cache does merge while the kernel boots,
	 * SLUB keeps the pointer to the name and reads it once sysfs is up, so
	 * the name lives as long as the device.
	 */
	snprintf(vvd->vbufs_name, sizeof(vvd->vbufs_name),
		 "virtio-video-%s-vbufs", dev_name(&vvd->vdev->dev));
	vvd->vbufs =
		kmem_cache_create(vvd->vbufs_name, VBUFFER_SIZE,
				  __alignof__(struct virtio_video_vbuffer), 0,
				  NULL);
	if (!vvd->vbufs)
		return -ENOMEM;

	return 0;
}

/*
 * Stop both queues and delete them, once the device can no longer use a
 * buffer it was given. A transport's reset need not reach the device
 * itself: vhost-user's does not. del_vqs() disables the rings and then asks
 * the backend for its features, and that request is what makes a backend that
 * keeps requests across a ring disable, as the codecs' does, reset its device
 * and drop what it holds. Nothing the device may still write is freed before
 * that; virtio_video_cancel_cmds() then returns the commands.
 */
void virtio_video_stop_queues(struct virtio_video_device *vvd)
{
	struct virtio_device *vdev = vvd->vdev;
	unsigned long flags;

	spin_lock_irqsave(&vvd->commandq.qlock, flags);
	vvd->commandq.ready = false;
	spin_unlock_irqrestore(&vvd->commandq.qlock, flags);
	wake_up_all(&vvd->commandq.reclaim_queue);

	mutex_lock(&vvd->eventq.lock);
	vvd->eventq.ready = false;
	mutex_unlock(&vvd->eventq.lock);

	virtio_reset_device(vdev);
	vdev->config->del_vqs(vdev);
	vvd->commandq.vq = NULL;
	vvd->eventq.vq = NULL;
}

/*
 * Answer every command still pending as the device would answer one it could
 * not complete: with an empty response. A response callback sees a failed
 * command, so a queued buffer returns to vb2 in error; a synchronous command
 * wakes its waiter, which frees it, and any other is freed here, as is one
 * whose waiter gave up on it.
 */
void virtio_video_cancel_cmds(struct virtio_video_device *vvd)
{
	struct virtio_video_vbuffer *vbuf, *next;
	unsigned long flags;

	spin_lock_irqsave(&vvd->commandq.qlock, flags);
	list_for_each_entry_safe(vbuf, next, &vvd->pending_vbuf_list,
				 pending_list_entry) {
		/* Its waiter already has its answer, and frees it. */
		if (vbuf->answered)
			continue;
		if (vbuf->abandoned) {
			free_vbuf(vvd, vbuf);
			continue;
		}

		vbuf->resp_len = 0;
		vbuf_disown(vbuf);
		if (vbuf->resp_cb)
			vbuf->resp_cb(vvd, vbuf);

		if (vbuf->is_sync) {
			vbuf->answered = true;
			complete(&vbuf->reclaimed);
		} else {
			free_vbuf(vvd, vbuf);
		}
	}
	spin_unlock_irqrestore(&vvd->commandq.qlock, flags);
}

/*
 * Takes back a command whose owner no longer wants its answer: the command
 * stays on the ring and its callback runs, but finds no private data. Returns
 * whether the command was still pending, and so whether its callback will not
 * run for the owner. The owner's pointer is cleared under the queue's lock, so
 * a callback that is running when this is called has finished by the time
 * this returns.
 */
bool virtio_video_cmd_orphan(struct virtio_video_device *vvd,
			     struct virtio_video_vbuffer **owner)
{
	struct virtio_video_vbuffer *vbuf;
	unsigned long flags;

	spin_lock_irqsave(&vvd->commandq.qlock, flags);
	vbuf = *owner;
	if (vbuf) {
		vbuf->priv = NULL;
		vbuf_disown(vbuf);
	}
	spin_unlock_irqrestore(&vvd->commandq.qlock, flags);

	return vbuf != NULL;
}

/* Every command buffer has been freed, and the queues are gone. */
void virtio_video_free_vbufs(struct virtio_video_device *vvd)
{
	kmem_cache_destroy(vvd->vbufs);
	vvd->vbufs = NULL;

	kfree(vvd->evts);
	vvd->evts = NULL;
}

static void *virtio_video_alloc_req(struct virtio_video_device *vvd,
				    struct virtio_video_vbuffer **vbuffer_p,
				    int size)
{
	struct virtio_video_vbuffer *vbuf;

	vbuf = virtio_video_get_vbuf(vvd, size,
				     sizeof(struct virtio_video_cmd_hdr),
				     NULL, NULL);
	if (IS_ERR(vbuf)) {
		*vbuffer_p = NULL;
		return ERR_CAST(vbuf);
	}
	*vbuffer_p = vbuf;

	return vbuf->buf;
}

void *
virtio_video_alloc_req_resp(struct virtio_video_device *vvd,
			    virtio_video_resp_cb cb,
			    struct virtio_video_vbuffer **vbuffer_p,
			    int req_size, int resp_size,
			    void *resp_buf)
{
	struct virtio_video_vbuffer *vbuf;

	vbuf = virtio_video_get_vbuf(vvd, req_size, resp_size, resp_buf, cb);
	if (IS_ERR(vbuf)) {
		*vbuffer_p = NULL;
		return ERR_CAST(vbuf);
	}
	*vbuffer_p = vbuf;

	return vbuf->buf;
}

/*
 * Whether a command of `descriptors` ring entries can be added, or never will
 * be because the queue is gone.
 */
static bool virtio_video_cmd_room(struct virtio_video_device *vvd,
				  unsigned int descriptors)
{
	unsigned long flags;
	bool room;

	spin_lock_irqsave(&vvd->commandq.qlock, flags);
	room = !vvd->commandq.ready ||
	       vvd->commandq.vq->num_free >= descriptors;
	spin_unlock_irqrestore(&vvd->commandq.qlock, flags);

	return room;
}

/*
 * A command that cannot be queued, because the device is gone or the ring
 * refused it, is freed here; its payload stays the caller's.
 */
int
virtio_video_queue_cmd_buffer(struct virtio_video_device *vvd,
			      struct virtio_video_vbuffer *vbuf)
{
	unsigned long flags;
	struct scatterlist *sgs[3], vreq, vresp;
	int outcnt = 0, incnt = 0;
	unsigned int descriptors = 1;
	int ret;

	sg_init_one(&vreq, vbuf->buf, vbuf->size);
	sgs[outcnt + incnt] = &vreq;
	outcnt++;

	/* Every chunk of the payload is a descriptor of its own. */
	if (vbuf->payload) {
		sgs[outcnt + incnt] = vbuf->payload->sg;
		outcnt++;
		descriptors += vbuf->payload->nr_chunks;
	}

	if (vbuf->resp_size) {
		sg_init_one(&vresp, vbuf->resp_buf, vbuf->resp_size);
		sgs[outcnt + incnt] = &vresp;
		incnt++;
		descriptors++;
	}

	spin_lock_irqsave(&vvd->commandq.qlock, flags);
	for (;;) {
		if (!vvd->commandq.ready) {
			ret = -ENODEV;
			break;
		}
		/*
		 * A command longer than the ring would wait for room that never
		 * comes. The ring is only there while the queue is ready.
		 */
		if (descriptors > virtqueue_get_vring_size(vvd->commandq.vq)) {
			ret = -EINVAL;
			break;
		}
		ret = virtqueue_add_sgs(vvd->commandq.vq, sgs, outcnt, incnt,
					vbuf, GFP_ATOMIC);
		if (ret != -ENOSPC)
			break;
		spin_unlock_irqrestore(&vvd->commandq.qlock, flags);
		wait_event(vvd->commandq.reclaim_queue,
			   virtio_video_cmd_room(vvd, descriptors));
		spin_lock_irqsave(&vvd->commandq.qlock, flags);
	}
	if (!ret) {
		/* Under the lock, so the answer cannot arrive before this. */
		vbuf->id = vvd->vbufs_sent++;
		list_add_tail(&vbuf->pending_list_entry,
			      &vvd->pending_vbuf_list);
		if (vbuf->owner)
			*vbuf->owner = vbuf;
		virtqueue_kick(vvd->commandq.vq);
	}
	spin_unlock_irqrestore(&vvd->commandq.qlock, flags);

	if (ret)
		put_vbuf(vvd, vbuf);

	return ret;
}

static int
virtio_video_queue_cmd_buffer_sync(struct virtio_video_device *vvd,
				   struct virtio_video_vbuffer *vbuf)
{
	unsigned long flags;
	bool answered, gone;
	int ret;

	vbuf->is_sync = true;
	init_completion(&vbuf->reclaimed);

	ret = virtio_video_queue_cmd_buffer(vvd, vbuf);
	if (ret)
		return ret;

	wait_for_completion_timeout(&vbuf->reclaimed, 5 * HZ);

	spin_lock_irqsave(&vvd->commandq.qlock, flags);
	answered = vbuf->answered;
	if (answered)
		list_del(&vbuf->pending_list_entry);
	else
		/*
		 * The device still has it and may yet answer, into memory the
		 * command owns: whoever takes it back frees it.
		 */
		vbuf->abandoned = true;
	/* A command the removal cancelled has no answer. */
	gone = !vvd->commandq.ready;
	spin_unlock_irqrestore(&vvd->commandq.qlock, flags);

	if (!answered)
		return gone ? -ENODEV : -ETIMEDOUT;

	ret = gone ? -ENODEV : 0;
	if (!ret && vbuf->caller_resp)
		memcpy(vbuf->caller_resp, vbuf->resp_buf, vbuf->resp_size);
	virtio_video_payload_free(vbuf->payload);
	put_vbuf(vvd, vbuf);

	return ret;
}

static int virtio_video_queue_event_buffer(struct virtio_video_device *vvd,
					   struct virtio_video_event *evt)
{
	int ret;
	struct scatterlist sg;
	struct virtqueue *vq = vvd->eventq.vq;

	memset(evt, 0, sizeof(struct virtio_video_event));
	sg_init_one(&sg, evt, sizeof(struct virtio_video_event));

	ret = virtqueue_add_inbuf(vq, &sg, 1, evt, GFP_KERNEL);
	if (ret) {
		v4l2_err(&vvd->v4l2_dev, "failed to queue event buffer\n");
		return ret;
	}

	virtqueue_kick(vq);

	return 0;
}

static void virtio_video_handle_event(struct virtio_video_device *vvd,
				      struct virtio_video_event *evt)
{
	struct virtio_video_stream *stream;
	uint32_t stream_id = evt->stream_id;
	struct video_device *vd = &vvd->video_dev;

	/* A camera's events name a camera, not a stream. */
	if (vvd->camera) {
		virtio_video_camera_event(vvd, le32_to_cpu(evt->event_type),
					  le32_to_cpu(evt->stream_id));
		return;
	}

	mutex_lock(vd->lock);

	stream = idr_find(&vvd->stream_idr, stream_id);
	if (!stream) {
		v4l2_warn(&vvd->v4l2_dev, "stream_id=%u not found for event\n",
			  stream_id);
		mutex_unlock(vd->lock);
		return;
	}

	switch (le32_to_cpu(evt->event_type)) {
	case VIRTIO_VIDEO_EVENT_DECODER_RESOLUTION_CHANGED:
		v4l2_dbg(1, vvd->debug, &vvd->v4l2_dev,
			 "stream_id=%u: resolution change event\n", stream_id);
		virtio_video_cmd_get_params(vvd, stream,
					   VIRTIO_VIDEO_QUEUE_TYPE_OUTPUT);
		virtio_video_queue_res_chg_event(stream);
		if (virtio_video_state(stream) == STREAM_STATE_INIT) {
			virtio_video_state_update(stream,
						  STREAM_STATE_DYNAMIC_RES_CHANGE);
			wake_up(&vvd->wq);
		}
		break;
	case VIRTIO_VIDEO_EVENT_ERROR:
		v4l2_err(&vvd->v4l2_dev, "stream_id=%i: error event\n",
			 stream_id);
		virtio_video_state_update(stream, STREAM_STATE_ERROR);
		virtio_video_handle_error(stream);
		break;
	default:
		v4l2_warn(&vvd->v4l2_dev, "stream_id=%i: unknown event\n",
			  stream_id);
		break;
	}

	mutex_unlock(vd->lock);
}

int virtio_video_alloc_events(struct virtio_video_device *vvd)
{
	int ret;
	size_t i;
	struct virtio_video_event *evts;
	size_t num =  vvd->eventq.vq->num_free;

	evts = kzalloc(num * sizeof(struct virtio_video_event), GFP_KERNEL);
	if (!evts) {
		v4l2_err(&vvd->v4l2_dev, "failed to alloc event buffers!!!\n");
		return -ENOMEM;
	}
	vvd->evts = evts;

	for (i = 0; i < num; i++) {
		ret = virtio_video_queue_event_buffer(vvd, &evts[i]);
		if (ret) {
			v4l2_err(&vvd->v4l2_dev,
				 "failed to queue event buffer\n");
			return ret;
		}
	}

	return 0;
}

int virtio_video_cmd_stream_create(struct virtio_video_device *vvd,
				   uint32_t stream_id,
				   enum virtio_video_format format,
				   const char *tag)
{
	struct virtio_video_stream_create *req_p;
	struct virtio_video_vbuffer *vbuf;

	req_p = virtio_video_alloc_req(vvd, &vbuf, sizeof(*req_p));
	if (IS_ERR(req_p))
		return PTR_ERR(req_p);

	req_p->hdr.type = cpu_to_le32(VIRTIO_VIDEO_CMD_STREAM_CREATE);
	req_p->hdr.stream_id = cpu_to_le32(stream_id);
	req_p->in_mem_type = cpu_to_le32(VIRTIO_VIDEO_MEM_TYPE_GUEST_PAGES);
	req_p->out_mem_type = cpu_to_le32(VIRTIO_VIDEO_MEM_TYPE_GUEST_PAGES);
	req_p->coded_format = cpu_to_le32(format);
	if (strscpy(req_p->tag, tag, sizeof(req_p->tag) - 1) < 0)
		v4l2_err(&vvd->v4l2_dev, "failed to copy stream tag\n");
	req_p->tag[sizeof(req_p->tag) - 1] = 0;

	return virtio_video_queue_cmd_buffer(vvd, vbuf);
}

int virtio_video_cmd_stream_destroy(struct virtio_video_device *vvd,
				    uint32_t stream_id)
{
	struct virtio_video_stream_destroy *req_p;
	struct virtio_video_vbuffer *vbuf;

	req_p = virtio_video_alloc_req(vvd, &vbuf, sizeof(*req_p));
	if (IS_ERR(req_p))
		return PTR_ERR(req_p);

	req_p->hdr.type = cpu_to_le32(VIRTIO_VIDEO_CMD_STREAM_DESTROY);
	req_p->hdr.stream_id = cpu_to_le32(stream_id);

	return virtio_video_queue_cmd_buffer(vvd, vbuf);
}

int virtio_video_cmd_stream_drain(struct virtio_video_device *vvd,
				  uint32_t stream_id)
{
	struct virtio_video_stream_drain *req_p;
	struct virtio_video_vbuffer *vbuf;

	req_p = virtio_video_alloc_req(vvd, &vbuf, sizeof(*req_p));
	if (IS_ERR(req_p))
		return PTR_ERR(req_p);

	req_p->hdr.type = cpu_to_le32(VIRTIO_VIDEO_CMD_STREAM_DRAIN);
	req_p->hdr.stream_id = cpu_to_le32(stream_id);

	return virtio_video_queue_cmd_buffer(vvd, vbuf);
}

int virtio_video_cmd_resource_attach(struct virtio_video_device *vvd,
				     uint32_t stream_id, uint32_t resource_id,
				     enum virtio_video_queue_type queue_type,
				     struct virtio_video_payload *payload)
{
	struct virtio_video_resource_attach *req_p;
	struct virtio_video_vbuffer *vbuf;

	req_p = virtio_video_alloc_req(vvd, &vbuf, sizeof(*req_p));
	if (IS_ERR(req_p))
		return PTR_ERR(req_p);

	req_p->cmd_type = cpu_to_le32(VIRTIO_VIDEO_CMD_RESOURCE_ATTACH);
	req_p->stream_id = cpu_to_le32(stream_id);
	req_p->queue_type = cpu_to_le32(queue_type);
	req_p->resource_id = cpu_to_le32(resource_id);

	vbuf->payload = payload;

	return virtio_video_queue_cmd_buffer(vvd, vbuf);
}

int virtio_video_cmd_queue_detach_resources(struct virtio_video_device *vvd,
				struct virtio_video_stream *stream,
				enum virtio_video_queue_type queue_type)
{
	int ret;
	struct virtio_video_queue_detach_resources *req_p;
	struct virtio_video_vbuffer *vbuf;

	req_p = virtio_video_alloc_req(vvd, &vbuf, sizeof(*req_p));
	if (IS_ERR(req_p))
		return PTR_ERR(req_p);

	req_p->cmd_type = cpu_to_le32(VIRTIO_VIDEO_CMD_QUEUE_DETACH_RESOURCES);
	req_p->stream_id = cpu_to_le32(stream->stream_id);
	req_p->queue_type = cpu_to_le32(queue_type);

	ret = virtio_video_queue_cmd_buffer_sync(vvd, vbuf);
	if (ret == -ETIMEDOUT)
		v4l2_err(&vvd->v4l2_dev,
			 "timed out waiting for resource destruction for %s\n",
			 (queue_type == VIRTIO_VIDEO_QUEUE_TYPE_INPUT) ?
			 "OUTPUT" : "CAPTURE");
	return ret;
}

/*
 * Whether the device answered with a whole response of the expected type.  The
 * inline response buffer starts zeroed, so a short or error reply would
 * otherwise read as a successful one full of zeros.
 */
static bool virtio_video_resp_is(const struct virtio_video_vbuffer *vbuf,
				 size_t size, uint32_t type)
{
	const struct virtio_video_cmd_hdr *hdr = (const void *)vbuf->resp_buf;

	return vbuf->resp_len >= size && le32_to_cpu(hdr->type) == type;
}

static void
virtio_video_cmd_resource_queue_cb(struct virtio_video_device *vvd,
				   struct virtio_video_vbuffer *vbuf)
{
	uint32_t flags;
	uint64_t timestamp;
	struct virtio_video_buffer *virtio_vb = vbuf->priv;
	struct virtio_video_resource_queue_resp *resp =
		(struct virtio_video_resource_queue_resp *)vbuf->resp_buf;

	uint32_t data_sizes[VIRTIO_VIDEO_MAX_PLANES];
	unsigned int i;

	/* The buffer still has to go back to vb2, as a failed one. */
	if (!virtio_video_resp_is(vbuf, sizeof(*resp),
				  VIRTIO_VIDEO_RESP_OK_RESOURCE_QUEUE)) {
		virtio_video_buf_done(virtio_vb, VIRTIO_VIDEO_DEQUEUE_FLAG_ERR,
				      0, NULL);
		return;
	}
	flags = le32_to_cpu(resp->flags);
	timestamp = le64_to_cpu(resp->timestamp);
	for (i = 0; i < VIRTIO_VIDEO_MAX_PLANES; i++)
		data_sizes[i] = le32_to_cpu(resp->data_sizes[i]);

	virtio_video_buf_done(virtio_vb, flags, timestamp, data_sizes);
}

int virtio_video_cmd_resource_queue(struct virtio_video_device *vvd,
				    uint32_t stream_id,
				    struct virtio_video_buffer *virtio_vb,
				    uint32_t data_size[],
				    uint8_t num_data_size,
				    enum virtio_video_queue_type queue_type)
{
	uint8_t i;
	struct virtio_video_resource_queue *req_p;
	struct virtio_video_resource_queue_resp *resp_p;
	struct virtio_video_vbuffer *vbuf;
	size_t resp_size = sizeof(struct virtio_video_resource_queue_resp);

	req_p = virtio_video_alloc_req_resp(vvd,
					    &virtio_video_cmd_resource_queue_cb,
					    &vbuf, sizeof(*req_p), resp_size,
					    NULL);
	if (IS_ERR(req_p))
		return PTR_ERR(req_p);

	req_p->cmd_type = cpu_to_le32(VIRTIO_VIDEO_CMD_RESOURCE_QUEUE);
	req_p->stream_id = cpu_to_le32(stream_id);
	req_p->queue_type = cpu_to_le32(queue_type);
	req_p->resource_id = cpu_to_le32(virtio_vb->resource_id);
	req_p->flags = 0;
	req_p->timestamp =
		cpu_to_le64(virtio_vb->v4l2_m2m_vb.vb.vb2_buf.timestamp);

	for (i = 0; i < num_data_size; ++i)
		req_p->data_sizes[i] = cpu_to_le32(data_size[i]);

	resp_p = (struct virtio_video_resource_queue_resp *)vbuf->resp_buf;
	memset(resp_p, 0, sizeof(*resp_p));

	vbuf->priv = virtio_vb;

	return virtio_video_queue_cmd_buffer(vvd, vbuf);
}

int virtio_video_cmd_queue_clear(struct virtio_video_device *vvd,
				 struct virtio_video_stream *stream,
				 enum virtio_video_queue_type queue_type)
{
	int ret;
	struct virtio_video_queue_clear *req_p;
	struct virtio_video_vbuffer *vbuf;

	req_p = virtio_video_alloc_req(vvd, &vbuf, sizeof(*req_p));
	if (IS_ERR(req_p))
		return PTR_ERR(req_p);

	req_p->hdr.type = cpu_to_le32(VIRTIO_VIDEO_CMD_QUEUE_CLEAR);
	req_p->hdr.stream_id = cpu_to_le32(stream->stream_id);
	req_p->queue_type = cpu_to_le32(queue_type);

	ret = virtio_video_queue_cmd_buffer_sync(vvd, vbuf);
	if (ret == -ETIMEDOUT)
		v4l2_err(&vvd->v4l2_dev,
			 "timed out waiting for %s queue clear\n",
			 (queue_type == VIRTIO_VIDEO_QUEUE_TYPE_INPUT) ?
			 "OUTPUT" : "CAPTURE");
	return ret;
}

int virtio_video_cmd_query_capability(struct virtio_video_device *vvd,
				      void *resp_buf, size_t resp_size,
				      enum virtio_video_queue_type queue_type)
{
	int ret;
	struct virtio_video_query_capability *req_p;
	struct virtio_video_vbuffer *vbuf;

	req_p = virtio_video_alloc_req_resp(vvd, NULL, &vbuf, sizeof(*req_p),
					    resp_size, resp_buf);
	if (IS_ERR(req_p))
		return PTR_ERR(req_p);

	req_p->hdr.type = cpu_to_le32(VIRTIO_VIDEO_CMD_QUERY_CAPABILITY);
	req_p->queue_type = cpu_to_le32(queue_type);

	ret = virtio_video_queue_cmd_buffer_sync(vvd, vbuf);
	if (ret == -ETIMEDOUT)
		v4l2_err(&vvd->v4l2_dev,
			 "timed out waiting for capabilities for %s\n",
			 (queue_type == VIRTIO_VIDEO_QUEUE_TYPE_INPUT) ?
			 "OUTPUT" : "CAPTURE");
	return ret;
}

int virtio_video_query_control_level(struct virtio_video_device *vvd,
				     void *resp_buf, size_t resp_size,
				     enum virtio_video_format format)
{
	int ret;
	struct virtio_video_query_control *req_p;
	struct virtio_video_query_control_level *ctrl_l;
	struct virtio_video_vbuffer *vbuf;
	uint32_t req_size = 0;

	req_size = sizeof(struct virtio_video_query_control) +
		sizeof(struct virtio_video_query_control_level);

	req_p = virtio_video_alloc_req_resp(vvd, NULL, &vbuf, req_size,
					    resp_size, resp_buf);
	if (IS_ERR(req_p))
		return PTR_ERR(req_p);

	req_p->hdr.type = cpu_to_le32(VIRTIO_VIDEO_CMD_QUERY_CONTROL);
	req_p->control = cpu_to_le32(VIRTIO_VIDEO_CONTROL_LEVEL);
	ctrl_l = (void *)((char *)req_p +
			  sizeof(struct virtio_video_query_control));
	ctrl_l->format = cpu_to_le32(format);

	ret = virtio_video_queue_cmd_buffer_sync(vvd, vbuf);
	if (ret == -ETIMEDOUT)
		v4l2_err(&vvd->v4l2_dev,
			 "timed out waiting for level query\n");
	return ret;
}

int virtio_video_query_control_profile(struct virtio_video_device *vvd,
				       void *resp_buf, size_t resp_size,
				       enum virtio_video_format format)
{
	int ret;
	struct virtio_video_query_control *req_p;
	struct virtio_video_query_control_profile *ctrl_p;
	struct virtio_video_vbuffer *vbuf;
	uint32_t req_size = 0;

	req_size = sizeof(struct virtio_video_query_control) +
		sizeof(struct virtio_video_query_control_profile);

	req_p = virtio_video_alloc_req_resp(vvd, NULL, &vbuf, req_size,
					    resp_size, resp_buf);
	if (IS_ERR(req_p))
		return PTR_ERR(req_p);

	req_p->hdr.type = cpu_to_le32(VIRTIO_VIDEO_CMD_QUERY_CONTROL);
	req_p->control = cpu_to_le32(VIRTIO_VIDEO_CONTROL_PROFILE);
	ctrl_p = (void *)((char *)req_p +
			  sizeof(struct virtio_video_query_control));
	ctrl_p->format = cpu_to_le32(format);

	ret = virtio_video_queue_cmd_buffer_sync(vvd, vbuf);
	if (ret == -ETIMEDOUT)
		v4l2_err(&vvd->v4l2_dev,
			 "timed out waiting for profile query\n");
	return ret;
}

static void
virtio_video_cmd_get_params_cb(struct virtio_video_device *vvd,
			       struct virtio_video_vbuffer *vbuf)
{
	int i;
	struct virtio_video_get_params_resp *resp =
		(struct virtio_video_get_params_resp *)vbuf->resp_buf;
	struct virtio_video_params *params = &resp->params;
	struct virtio_video_stream *stream = vbuf->priv;
	enum virtio_video_queue_type queue_type;
	struct video_format_info *format_info;
	uint32_t num_planes;

	/* The stored plane count later indexes the fixed plane arrays of the
	 * stream, of vb2's queue setup and of VIDIOC_G_FMT.
	 */
	num_planes = le32_to_cpu(params->num_planes);
	if (!virtio_video_resp_is(vbuf, sizeof(*resp),
				  VIRTIO_VIDEO_RESP_OK_GET_PARAMS) ||
	    num_planes > VIRTIO_VIDEO_MAX_PLANES)
		return;

	queue_type = le32_to_cpu(params->queue_type);
	if (queue_type == VIRTIO_VIDEO_QUEUE_TYPE_INPUT)
		format_info = &stream->in_info;
	else
		format_info = &stream->out_info;

	format_info->frame_rate = le32_to_cpu(params->frame_rate);
	format_info->frame_width = le32_to_cpu(params->frame_width);
	format_info->frame_height = le32_to_cpu(params->frame_height);
	format_info->min_buffers = le32_to_cpu(params->min_buffers);
	format_info->max_buffers = le32_to_cpu(params->max_buffers);
	if (!vvd->encoder)
		format_info->fourcc_format =
			virtio_video_format_to_v4l2(le32_to_cpu(params->format));
	else if (queue_type == VIRTIO_VIDEO_QUEUE_TYPE_INPUT)
		format_info->fourcc_format =
			virtio_video_enc_raw_to_v4l2(le32_to_cpu(params->format),
						     num_planes);
	else
		format_info->fourcc_format =
			virtio_video_enc_coded_to_v4l2(le32_to_cpu(params->format));

	format_info->crop.top = le32_to_cpu(params->crop.top);
	format_info->crop.left = le32_to_cpu(params->crop.left);
	format_info->crop.width = le32_to_cpu(params->crop.width);
	format_info->crop.height = le32_to_cpu(params->crop.height);

	format_info->num_planes = num_planes;
	for (i = 0; i < num_planes; i++) {
		struct virtio_video_plane_format *plane_formats =
						 &params->plane_formats[i];
		struct video_plane_format *plane_format =
						 &format_info->plane_format[i];

		plane_format->plane_size =
				 le32_to_cpu(plane_formats->plane_size);
		plane_format->stride = le32_to_cpu(plane_formats->stride);
	}
}

int virtio_video_cmd_get_params(struct virtio_video_device *vvd,
				struct virtio_video_stream *stream,
				enum virtio_video_queue_type queue_type)
{
	int ret;
	struct virtio_video_get_params *req_p;
	struct virtio_video_vbuffer *vbuf;
	struct virtio_video_get_params_resp *resp_p;
	size_t resp_size = sizeof(struct virtio_video_get_params_resp);

	req_p = virtio_video_alloc_req_resp(vvd,
					&virtio_video_cmd_get_params_cb,
					&vbuf, sizeof(*req_p), resp_size,
					NULL);
	if (IS_ERR(req_p))
		return PTR_ERR(req_p);

	req_p->hdr.type = cpu_to_le32(VIRTIO_VIDEO_CMD_GET_PARAMS);
	req_p->hdr.stream_id = cpu_to_le32(stream->stream_id);
	req_p->queue_type = cpu_to_le32(queue_type);

	resp_p = (struct virtio_video_get_params_resp *)vbuf->resp_buf;

	vbuf->priv = stream;

	ret = virtio_video_queue_cmd_buffer_sync(vvd, vbuf);
	if (ret == -ETIMEDOUT)
		v4l2_err(&vvd->v4l2_dev,
			 "timed out waiting for get_params\n");
	return ret;
}

int
virtio_video_cmd_set_params(struct virtio_video_device *vvd,
			    struct virtio_video_stream *stream,
			    struct video_format_info *format_info,
			    enum virtio_video_queue_type queue_type)
{
	int i;
	struct virtio_video_set_params *req_p;
	struct virtio_video_vbuffer *vbuf;

	req_p = virtio_video_alloc_req(vvd, &vbuf, sizeof(*req_p));
	if (IS_ERR(req_p))
		return PTR_ERR(req_p);

	req_p->hdr.type = cpu_to_le32(VIRTIO_VIDEO_CMD_SET_PARAMS);
	req_p->hdr.stream_id = cpu_to_le32(stream->stream_id);
	req_p->params.queue_type = cpu_to_le32(queue_type);
	req_p->params.frame_rate = cpu_to_le32(format_info->frame_rate);
	req_p->params.frame_width = cpu_to_le32(format_info->frame_width);
	req_p->params.frame_height = cpu_to_le32(format_info->frame_height);
	req_p->params.format = virtio_video_v4l2_format_to_virtio(
				 cpu_to_le32(format_info->fourcc_format));
	req_p->params.min_buffers = cpu_to_le32(format_info->min_buffers);
	req_p->params.max_buffers = cpu_to_le32(format_info->max_buffers);
	req_p->params.num_planes = cpu_to_le32(format_info->num_planes);
	/* The decoder's request has never carried a rectangle. */
	if (vvd->encoder) {
		req_p->params.crop.left = cpu_to_le32(format_info->crop.left);
		req_p->params.crop.top = cpu_to_le32(format_info->crop.top);
		req_p->params.crop.width = cpu_to_le32(format_info->crop.width);
		req_p->params.crop.height = cpu_to_le32(format_info->crop.height);
	}

	for (i = 0; i < format_info->num_planes; i++) {
		struct virtio_video_plane_format *plane_formats =
			&req_p->params.plane_formats[i];
		struct video_plane_format *plane_format =
			&format_info->plane_format[i];
		plane_formats->plane_size =
				 cpu_to_le32(plane_format->plane_size);
		plane_formats->stride = cpu_to_le32(plane_format->stride);
	}

	return virtio_video_queue_cmd_buffer(vvd, vbuf);
}

static void
virtio_video_cmd_get_ctrl_profile_cb(struct virtio_video_device *vvd,
				     struct virtio_video_vbuffer *vbuf)
{
	struct virtio_video_get_control_resp *resp =
		(struct virtio_video_get_control_resp *)vbuf->resp_buf;
	struct virtio_video_control_val_profile *resp_p = NULL;
	struct virtio_video_stream *stream = vbuf->priv;
	struct video_control_info *control = &stream->control;

	if (!virtio_video_resp_is(vbuf, sizeof(*resp) + sizeof(*resp_p),
				  VIRTIO_VIDEO_RESP_OK_GET_CONTROL))
		return;
	resp_p = (void *)((char *)resp +
			  sizeof(struct virtio_video_get_control_resp));

	control->profile = le32_to_cpu(resp_p->profile);
}

static void
virtio_video_cmd_get_ctrl_level_cb(struct virtio_video_device *vvd,
				   struct virtio_video_vbuffer *vbuf)
{
	struct virtio_video_get_control_resp *resp =
		(struct virtio_video_get_control_resp *)vbuf->resp_buf;
	struct virtio_video_control_val_level *resp_p;
	struct virtio_video_stream *stream = vbuf->priv;
	struct video_control_info *control = &stream->control;

	if (!virtio_video_resp_is(vbuf, sizeof(*resp) + sizeof(*resp_p),
				  VIRTIO_VIDEO_RESP_OK_GET_CONTROL))
		return;
	resp_p = (void *)((char *)resp +
			  sizeof(struct virtio_video_get_control_resp));

	control->level = le32_to_cpu(resp_p->level);
}

static void
virtio_video_cmd_get_ctrl_bitrate_cb(struct virtio_video_device *vvd,
				     struct virtio_video_vbuffer *vbuf)
{
	struct virtio_video_get_control_resp *resp =
		(struct virtio_video_get_control_resp *)vbuf->resp_buf;
	struct virtio_video_control_val_bitrate *resp_p = NULL;
	struct virtio_video_stream *stream = vbuf->priv;
	struct video_control_info *control = &stream->control;

	if (!virtio_video_resp_is(vbuf, sizeof(*resp) + sizeof(*resp_p),
				  VIRTIO_VIDEO_RESP_OK_GET_CONTROL))
		return;
	resp_p = (void *)((char *) resp +
			  sizeof(struct virtio_video_get_control_resp));

	control->bitrate = le32_to_cpu(resp_p->bitrate);
}

int virtio_video_cmd_get_control(struct virtio_video_device *vvd,
				 struct virtio_video_stream *stream,
				 enum virtio_video_control_type control)
{
	int ret;
	struct virtio_video_get_control *req_p;
	struct virtio_video_get_control_resp *resp_p;
	struct virtio_video_vbuffer *vbuf;
	size_t resp_size = sizeof(struct virtio_video_get_control_resp);
	virtio_video_resp_cb cb;

	switch (control) {
	case VIRTIO_VIDEO_CONTROL_PROFILE:
		resp_size += sizeof(struct virtio_video_control_val_profile);
		cb = &virtio_video_cmd_get_ctrl_profile_cb;
		break;
	case VIRTIO_VIDEO_CONTROL_LEVEL:
		resp_size += sizeof(struct virtio_video_control_val_level);
		cb = &virtio_video_cmd_get_ctrl_level_cb;
		break;
	case VIRTIO_VIDEO_CONTROL_BITRATE:
		resp_size += sizeof(struct virtio_video_control_val_bitrate);
		cb = &virtio_video_cmd_get_ctrl_bitrate_cb;
		break;
	default:
		return -EINVAL;
	}

	req_p = virtio_video_alloc_req_resp(vvd, cb, &vbuf,
					    sizeof(*req_p), resp_size, NULL);
	if (IS_ERR(req_p))
		return PTR_ERR(req_p);

	req_p->hdr.type = cpu_to_le32(VIRTIO_VIDEO_CMD_GET_CONTROL);
	req_p->hdr.stream_id = cpu_to_le32(stream->stream_id);
	req_p->control = cpu_to_le32(control);

	resp_p = (struct virtio_video_get_control_resp *)vbuf->resp_buf;

	vbuf->priv = stream;

	ret = virtio_video_queue_cmd_buffer_sync(vvd, vbuf);
	if (ret == -ETIMEDOUT)
		v4l2_err(&vvd->v4l2_dev,
			 "timed out waiting for get_control\n");
	return ret;
}


/*
 * The encoder's commands. Each synchronous one copies its answer to a buffer
 * of its caller's and reports how many bytes the device wrote, which the
 * copy alone does not say, through this callback, run for an answer its
 * waiter still waits for.
 */
struct virtio_video_answer {
	unsigned int len;
};

static void virtio_video_answer_cb(struct virtio_video_device *vvd,
				   struct virtio_video_vbuffer *vbuf)
{
	struct virtio_video_answer *answer = vbuf->priv;

	answer->len = vbuf->resp_len;
}

/* The errno of a response to a command that sets or gets V4L2 controls. */
static int virtio_video_controls_status(const void *resp, unsigned int len,
					unsigned int num_controls)
{
	const struct virtio_video_v4l2_controls_resp *controls = resp;

	if (len < sizeof(controls->hdr))
		return -EIO;

	switch (le32_to_cpu(controls->hdr.type)) {
	case VIRTIO_VIDEO_RESP_OK_NODATA:
		return 0;
	case VIRTIO_VIDEO_RESP_OK_V4L2_CONTROLS:
		if (len < sizeof(*controls))
			return -EIO;
		/* Short of every control means one of them failed. */
		if (le32_to_cpu(controls->error_index) < num_controls)
			return -EINVAL;
		return 0;
	case VIRTIO_VIDEO_RESP_ERR_UNSUPPORTED_CONTROL:
		return -EINVAL;
	case VIRTIO_VIDEO_RESP_ERR_INVALID_PARAMETER:
		return -ERANGE;
	case VIRTIO_VIDEO_RESP_ERR_BUSY:
		return -EBUSY;
	default:
		return -EIO;
	}
}

int virtio_video_cmd_query_v4l2_controls(struct virtio_video_device *vvd,
					 uint32_t start_index, void *resp_buf,
					 size_t resp_size, size_t *resp_len)
{
	int ret;
	struct virtio_video_query_v4l2_controls *req_p;
	struct virtio_video_vbuffer *vbuf;
	struct virtio_video_answer answer = {};

	req_p = virtio_video_alloc_req_resp(vvd, virtio_video_answer_cb, &vbuf,
					    sizeof(*req_p), resp_size,
					    resp_buf);
	if (IS_ERR(req_p))
		return PTR_ERR(req_p);

	req_p->hdr.type = cpu_to_le32(VIRTIO_VIDEO_CMD_QUERY_V4L2_CONTROLS);
	req_p->start_index = cpu_to_le32(start_index);
	vbuf->priv = &answer;

	ret = virtio_video_queue_cmd_buffer_sync(vvd, vbuf);
	if (ret == -ETIMEDOUT)
		v4l2_err(&vvd->v4l2_dev,
			 "timed out waiting for the control query\n");
	if (!ret)
		*resp_len = answer.len;

	return ret;
}

int virtio_video_cmd_set_v4l2_control(struct virtio_video_device *vvd,
				      uint32_t stream_id,
				      uint32_t id, int64_t value,
				      const void *payload, uint32_t size)
{
	int ret;
	struct virtio_video_v4l2_controls *req_p;
	struct virtio_video_v4l2_control_value *entry;
	struct virtio_video_v4l2_controls_resp resp = {};
	struct virtio_video_vbuffer *vbuf;
	struct virtio_video_answer answer = {};
	size_t req_size = sizeof(*req_p) + sizeof(*entry) + ALIGN(size, 8);

	/* A compound control is a few dozen bytes. */
	if (req_size > MAX_INLINE_CMD_SIZE)
		return -EINVAL;

	req_p = virtio_video_alloc_req_resp(vvd, virtio_video_answer_cb, &vbuf,
					    req_size, sizeof(resp), &resp);
	if (IS_ERR(req_p))
		return PTR_ERR(req_p);

	req_p->hdr.type = cpu_to_le32(VIRTIO_VIDEO_CMD_SET_V4L2_CONTROLS);
	req_p->hdr.stream_id = cpu_to_le32(stream_id);
	req_p->num_controls = cpu_to_le32(1);
	entry = (void *)(req_p + 1);
	entry->id = cpu_to_le32(id);
	entry->size = cpu_to_le32(size);
	if (size)
		memcpy(entry + 1, payload, size);
	else
		entry->value = cpu_to_le64(value);
	vbuf->priv = &answer;

	ret = virtio_video_queue_cmd_buffer_sync(vvd, vbuf);
	if (ret == -ETIMEDOUT)
		v4l2_err(&vvd->v4l2_dev,
			 "timed out waiting for control %#x to be set\n", id);
	if (ret)
		return ret;

	return virtio_video_controls_status(&resp, answer.len, 1);
}

int virtio_video_cmd_get_v4l2_control(struct virtio_video_device *vvd,
				      uint32_t stream_id,
				      uint32_t id, int64_t *value,
				      void *payload, uint32_t size)
{
	int ret;
	struct virtio_video_v4l2_controls *req_p;
	struct virtio_video_v4l2_control_value *entry;
	struct virtio_video_vbuffer *vbuf;
	struct virtio_video_answer answer = {};
	struct virtio_video_v4l2_controls_resp *resp;
	size_t resp_size = sizeof(*resp) + sizeof(*entry) + ALIGN(size, 8);
	u64 offset;

	resp = kzalloc(resp_size, GFP_KERNEL);
	if (!resp)
		return -ENOMEM;

	req_p = virtio_video_alloc_req_resp(vvd, virtio_video_answer_cb, &vbuf,
					    sizeof(*req_p) + sizeof(*entry),
					    resp_size, resp);
	if (IS_ERR(req_p)) {
		ret = PTR_ERR(req_p);
		goto out;
	}

	req_p->hdr.type = cpu_to_le32(VIRTIO_VIDEO_CMD_GET_V4L2_CONTROLS);
	req_p->hdr.stream_id = cpu_to_le32(stream_id);
	req_p->num_controls = cpu_to_le32(1);
	entry = (void *)(req_p + 1);
	entry->id = cpu_to_le32(id);
	vbuf->priv = &answer;

	ret = virtio_video_queue_cmd_buffer_sync(vvd, vbuf);
	if (ret == -ETIMEDOUT)
		v4l2_err(&vvd->v4l2_dev,
			 "timed out waiting for control %#x\n", id);
	if (ret)
		goto out;

	ret = virtio_video_controls_status(resp, answer.len, 1);
	if (ret)
		goto out;

	/* The values follow the header, then the payload area. */
	if (answer.len < resp_size - ALIGN(size, 8) ||
	    le32_to_cpu(resp->num_controls) != 1) {
		ret = -EIO;
		goto out;
	}
	entry = (void *)(resp + 1);
	if (le32_to_cpu(entry->id) != id ||
	    le32_to_cpu(entry->size) != size) {
		ret = -EIO;
		goto out;
	}
	if (!size) {
		*value = le64_to_cpu(entry->value);
		goto out;
	}
	offset = le64_to_cpu(entry->value);
	if (offset > ALIGN(size, 8) - size ||
	    answer.len < sizeof(*resp) + sizeof(*entry) + offset + size) {
		ret = -EIO;
		goto out;
	}
	memcpy(payload, (u8 *)(entry + 1) + offset, size);
out:
	kfree(resp);
	return ret;
}

int virtio_video_cmd_set_stream_info(struct virtio_video_device *vvd,
				     struct virtio_video_stream *stream,
				     enum virtio_video_queue_type queue_type,
				     const struct video_stream_info *info)
{
	struct virtio_video_set_stream_info *req_p;
	struct virtio_video_vbuffer *vbuf;

	req_p = virtio_video_alloc_req(vvd, &vbuf, sizeof(*req_p));
	if (IS_ERR(req_p))
		return PTR_ERR(req_p);

	req_p->hdr.type = cpu_to_le32(VIRTIO_VIDEO_CMD_SET_STREAM_INFO);
	req_p->hdr.stream_id = cpu_to_le32(stream->stream_id);
	req_p->info.queue_type = cpu_to_le32(queue_type);
	req_p->info.frame_interval_numerator =
		cpu_to_le32(info->interval_numerator);
	req_p->info.frame_interval_denominator =
		cpu_to_le32(info->interval_denominator);
	req_p->info.colorspace = cpu_to_le32(info->colorspace);
	req_p->info.xfer_func = cpu_to_le32(info->xfer_func);
	req_p->info.ycbcr_enc = cpu_to_le32(info->ycbcr_enc);
	req_p->info.quantization = cpu_to_le32(info->quantization);

	return virtio_video_queue_cmd_buffer(vvd, vbuf);
}

int virtio_video_cmd_get_stream_info(struct virtio_video_device *vvd,
				     struct virtio_video_stream *stream,
				     enum virtio_video_queue_type queue_type,
				     struct video_stream_info *info)
{
	int ret;
	struct virtio_video_get_stream_info *req_p;
	struct virtio_video_get_stream_info_resp resp = {};
	struct virtio_video_vbuffer *vbuf;
	struct virtio_video_answer answer = {};

	req_p = virtio_video_alloc_req_resp(vvd, virtio_video_answer_cb, &vbuf,
					    sizeof(*req_p), sizeof(resp),
					    &resp);
	if (IS_ERR(req_p))
		return PTR_ERR(req_p);

	req_p->hdr.type = cpu_to_le32(VIRTIO_VIDEO_CMD_GET_STREAM_INFO);
	req_p->hdr.stream_id = cpu_to_le32(stream->stream_id);
	req_p->queue_type = cpu_to_le32(queue_type);
	vbuf->priv = &answer;

	ret = virtio_video_queue_cmd_buffer_sync(vvd, vbuf);
	if (ret == -ETIMEDOUT)
		v4l2_err(&vvd->v4l2_dev,
			 "timed out waiting for the stream information\n");
	if (ret)
		return ret;

	/* An answer of the wrong kind leaves what the caller already has. */
	if (answer.len < sizeof(resp) ||
	    le32_to_cpu(resp.hdr.type) != VIRTIO_VIDEO_RESP_OK_STREAM_INFO)
		return -EIO;

	info->interval_numerator =
		le32_to_cpu(resp.info.frame_interval_numerator);
	info->interval_denominator =
		le32_to_cpu(resp.info.frame_interval_denominator);
	info->colorspace = le32_to_cpu(resp.info.colorspace);
	info->xfer_func = le32_to_cpu(resp.info.xfer_func);
	info->ycbcr_enc = le32_to_cpu(resp.info.ycbcr_enc);
	info->quantization = le32_to_cpu(resp.info.quantization);

	return 0;
}

/*
 * Sends one command and waits for its answer, which is copied to `resp` for
 * `resp_size` bytes; `resp_len` says how many of them the device wrote. The
 * camera's commands use it, because each of them depends on the device's word
 * that it took effect.
 */
int virtio_video_cmd_sync(struct virtio_video_device *vvd, const void *req,
			  size_t req_size, void *resp, size_t resp_size,
			  size_t *resp_len)
{
	struct virtio_video_vbuffer *vbuf;
	struct virtio_video_answer answer = {};
	void *buf;
	int ret;

	if (req_size > MAX_INLINE_CMD_SIZE)
		return -EINVAL;

	buf = virtio_video_alloc_req_resp(vvd, virtio_video_answer_cb, &vbuf,
					  req_size, resp_size, resp);
	if (IS_ERR(buf))
		return PTR_ERR(buf);

	memcpy(buf, req, req_size);
	vbuf->priv = &answer;

	ret = virtio_video_queue_cmd_buffer_sync(vvd, vbuf);
	if (ret)
		return ret;

	if (resp_len)
		*resp_len = answer.len;

	return 0;
}

/* The errno an answer's header type stands for. */
int virtio_video_resp_errno(uint32_t type)
{
	switch (type) {
	case VIRTIO_VIDEO_RESP_OK_NODATA:
	case VIRTIO_VIDEO_RESP_OK_QUERY_CAPABILITY:
	case VIRTIO_VIDEO_RESP_OK_RESOURCE_QUEUE:
	case VIRTIO_VIDEO_RESP_OK_GET_PARAMS:
	case VIRTIO_VIDEO_RESP_OK_QUERY_CONTROL:
	case VIRTIO_VIDEO_RESP_OK_GET_CONTROL:
	case VIRTIO_VIDEO_RESP_OK_QUERY_V4L2_CONTROLS:
	case VIRTIO_VIDEO_RESP_OK_V4L2_CONTROLS:
	case VIRTIO_VIDEO_RESP_OK_STREAM_INFO:
	case VIRTIO_VIDEO_RESP_OK_CAMERA_QUERY:
		return 0;
	case VIRTIO_VIDEO_RESP_ERR_INVALID_STREAM_ID:
		return -ENOENT;
	case VIRTIO_VIDEO_RESP_ERR_INVALID_PARAMETER:
	case VIRTIO_VIDEO_RESP_ERR_INVALID_RESOURCE_ID:
	case VIRTIO_VIDEO_RESP_ERR_UNSUPPORTED_CONTROL:
		return -EINVAL;
	case VIRTIO_VIDEO_RESP_ERR_OUT_OF_MEMORY:
		return -ENOMEM;
	case VIRTIO_VIDEO_RESP_ERR_BUSY:
		return -EBUSY;
	default:
		return -EIO;
	}
}
