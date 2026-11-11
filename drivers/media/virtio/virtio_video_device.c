// SPDX-License-Identifier: GPL-2.0+
/* Driver for virtio video device.
 *
 * Copyright 2020 OpenSynergy GmbH.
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

#include <linux/dma-buf.h>
#include <linux/virtio_dma_buf.h>
#include <media/v4l2-common.h>
#include <media/v4l2-event.h>
#include <media/v4l2-ioctl.h>
#include <media/videobuf2-dma-sg.h>

#include "virtio_video.h"

enum video_stream_state virtio_video_state(struct virtio_video_stream *stream)
{
	return atomic_read(&stream->state);
}

void virtio_video_state_reset(struct virtio_video_stream *stream)
{
	atomic_set(&stream->state, STREAM_STATE_IDLE);
}

void virtio_video_state_update(struct virtio_video_stream *stream,
			       enum video_stream_state new_state)
{
	enum video_stream_state prev_state;

	do {
	    prev_state = atomic_read(&stream->state);
	    if (prev_state == STREAM_STATE_ERROR)
		    return;
	} while (atomic_cmpxchg(&stream->state, prev_state, new_state) !=
		 prev_state);
}

int virtio_video_queue_setup(struct vb2_queue *vq, unsigned int *num_buffers,
			     unsigned int *num_planes, unsigned int sizes[],
			     struct device *alloc_devs[])
{
	int i;
	struct virtio_video_stream *stream = vb2_get_drv_priv(vq);
	struct video_format_info *p_info;

	if (virtio_video_state(stream) == STREAM_STATE_ERROR)
		return -EIO;

	if (*num_planes)
		return 0;

	if (V4L2_TYPE_IS_OUTPUT(vq->type))
		p_info = &stream->in_info;
	else
		p_info = &stream->out_info;

	*num_planes = p_info->num_planes;

	for (i = 0; i < p_info->num_planes; i++)
		sizes[i] = p_info->plane_format[i].plane_size;

	return 0;
}

/*
 * A plane's scatter list is written into the command's payload at `base`: a
 * header with the number of entries, then the entries. Each builder returns
 * through `size` how many bytes the list takes.
 */
static void sglist_header(struct virtio_video_payload *payload, size_t base,
			  unsigned int num_entries)
{
	__le32 num = cpu_to_le32(num_entries);

	virtio_video_payload_write(payload,
		base + offsetof(struct virtio_video_resource_sg_list,
				num_entries),
		&num, sizeof(num));
}

static void sglist_entry(struct virtio_video_payload *payload, size_t base,
			 unsigned int index, u64 addr, u32 length, u32 flags)
{
	struct virtio_video_resource_sg_entry entry = {
		.addr = cpu_to_le64(addr),
		.length = cpu_to_le32(length),
		.flags = cpu_to_le32(flags),
	};

	virtio_video_payload_write(payload,
				   base + VIRTIO_VIDEO_RESOURCE_SG_SIZE(index),
				   &entry, sizeof(entry));
}

static unsigned int
build_virtio_video_sglist_contig(struct virtio_video_payload *payload,
				 size_t base, struct vb2_buffer *vb,
				 unsigned int plane)
{
	sglist_entry(payload, base, 0,
		     vb2_dma_contig_plane_dma_addr(vb, plane),
		     vb->planes[plane].length, 0);
	sglist_header(payload, base, 1);

	return VIRTIO_VIDEO_RESOURCE_SG_SIZE(1);
}

static unsigned int
build_virtio_video_sglist(struct virtio_video_payload *payload, size_t base,
			  struct vb2_buffer *vb, unsigned int plane,
			  bool has_iommu)
{
	int i;
	struct scatterlist *sg;
	struct sg_table *sgt = vb2_dma_sg_plane_desc(vb, plane);

	for_each_sg(sgt->sgl, sg, sgt->nents, i)
		sglist_entry(payload, base, i,
			     has_iommu ? sg_dma_address(sg) : sg_phys(sg),
			     sg->length, 0);
	sglist_header(payload, base, sgt->nents);

	return VIRTIO_VIDEO_RESOURCE_SG_SIZE(sgt->nents);
}

/*
 * An imported buffer starts where the planes before it that share its dma-buf
 * end: V4L2 carries no per-plane offset on a capture buffer, so planes packed
 * into one dma-buf follow the negotiated plane sizes.
 */
static u64 virtio_video_plane_dmabuf_offset(struct vb2_buffer *vb,
					    unsigned int plane)
{
	u64 offset = 0;
	unsigned int i;

	for (i = 0; i < plane; i++)
		if (vb->planes[i].dbuf == vb->planes[plane].dbuf)
			offset += vb->planes[i].min_length;

	return offset;
}

/*
 * A host-visible dma-buf has no guest-physical address at all: it lives in a
 * virtio shared-memory region, which the host resolves to the same memory its
 * exporting device published. The importing device is told the region and the
 * offset instead.
 */
static int build_virtio_video_sglist_shm(struct virtio_video_device *vvd,
					 struct virtio_video_payload *payload,
					 size_t base, struct vb2_buffer *vb,
					 unsigned int plane, unsigned int *size)
{
	struct dma_buf *dbuf = vb->planes[plane].dbuf;
	u64 offset, region_offset, region_size;
	u64 length = vb->planes[plane].min_length;
	u8 region_id;

	if (!dbuf)
		return -ENODEV;

	/* Anything that does not name a region is described by addresses. */
	if (virtio_dma_buf_get_shm_region(dbuf, &region_id, &region_offset,
					  &region_size))
		return -ENODEV;

	if (!vvd->supp_shm_region) {
		v4l2_err(&vvd->v4l2_dev,
			 "host-visible buffers need VIRTIO_VIDEO_F_RESOURCE_SHM_REGION\n");
		return -ENOTTY;
	}

	offset = virtio_video_plane_dmabuf_offset(vb, plane);
	if (!length || offset > region_size || length > region_size - offset ||
	    region_offset > U64_MAX - region_size ||
	    length > U32_MAX)
		return -EINVAL;

	sglist_entry(payload, base, 0, region_offset + offset, length,
		     VIRTIO_VIDEO_RESOURCE_SG_FLAG_SHM_REGION |
		     ((u32)region_id << VIRTIO_VIDEO_RESOURCE_SG_SHM_ID_SHIFT));
	sglist_header(payload, base, 1);
	*size = VIRTIO_VIDEO_RESOURCE_SG_SIZE(1);

	return 0;
}

/*
 * A buffer this driver allocated as a host-visible blob is named the same way
 * an imported one is: by its shared-memory region and its offset in it. The
 * blob is one allocation per plane, so the plane starts where the blob does.
 */
static int build_virtio_video_sglist_blob(struct virtio_video_device *vvd,
					  struct virtio_video_payload *payload,
					  size_t base, struct vb2_buffer *vb,
					  unsigned int plane, unsigned int *size)
{
	u64 region_offset, region_size;
	u64 length = vb->planes[plane].min_length;
	u8 region_id;
	int ret;

	if (!vvd->supp_shm_region)
		return -ENOTTY;

	ret = virtio_video_blob_region(vb, plane, &region_id, &region_offset,
				       &region_size);
	if (ret)
		return ret;

	if (!length || length > region_size || length > U32_MAX ||
	    region_offset > U64_MAX - region_size)
		return -EINVAL;

	sglist_entry(payload, base, 0, region_offset, length,
		     VIRTIO_VIDEO_RESOURCE_SG_FLAG_SHM_REGION |
		     ((u32)region_id << VIRTIO_VIDEO_RESOURCE_SG_SHM_ID_SHIFT));
	sglist_header(payload, base, 1);
	*size = VIRTIO_VIDEO_RESOURCE_SG_SIZE(1);

	return 0;
}

/*
 * An imported dma-buf's scatter list belongs to its exporter, which may
 * describe memory that has no struct page. Only the mapped DMA addresses are
 * meaningful there, and the plane covers exactly its negotiated extent from
 * its offset in the dma-buf.
 */
static int build_virtio_video_sglist_dmabuf(struct virtio_video_device *vvd,
					    struct virtio_video_payload *payload,
					    size_t base, struct vb2_buffer *vb,
					    unsigned int plane, unsigned int *size)
{
	struct sg_table *sgt;
	struct scatterlist *sg;
	u64 skip, limit, want = vb->planes[plane].min_length;
	unsigned int i, used = 0;
	int ret;

	ret = build_virtio_video_sglist_shm(vvd, payload, base, vb, plane,
					    size);
	if (ret != -ENODEV)
		return ret;

	if (!vvd->supp_non_contig) {
		*size = build_virtio_video_sglist_contig(payload, base, vb,
							 plane);
		return 0;
	}

	sgt = vb2_dma_sg_plane_desc(vb, plane);
	if (!sgt || !sgt->nents || !want)
		return -EINVAL;

	/*
	 * Planes that share a dma-buf follow one another in it, so a plane's
	 * extent is bounded by the dma-buf and not by the plane's own length,
	 * which a client may state as that plane's size alone.
	 */
	skip = virtio_video_plane_dmabuf_offset(vb, plane);
	limit = vb->planes[plane].dbuf ? vb->planes[plane].dbuf->size :
					 vb->planes[plane].length;
	if (skip > limit || want > limit - skip)
		return -EINVAL;

	for_each_sgtable_dma_sg(sgt, sg, i) {
		u64 addr = sg_dma_address(sg);
		u64 length = sg_dma_len(sg);

		if (skip >= length) {
			skip -= length;
			continue;
		}
		addr += skip;
		length -= skip;
		skip = 0;
		if (length > want)
			length = want;
		if (used == sgt->nents || length > U32_MAX)
			return -EINVAL;
		sglist_entry(payload, base, used, addr, length, 0);
		used++;
		want -= length;
		if (!want)
			break;
	}

	if (want)
		return -EINVAL;

	sglist_header(payload, base, used);
	*size = VIRTIO_VIDEO_RESOURCE_SG_SIZE(used);

	return 0;
}

static size_t virtio_video_sglist_capacity(struct vb2_buffer *vb,
					   struct virtio_video_device *vvd)
{
	size_t capacity = 0;
	unsigned int i, nents;

	for (i = 0; i < vb->num_planes; i++) {
		if (!vvd->supp_non_contig) {
			nents = 1;
		} else {
			struct sg_table *sgt = vb2_dma_sg_plane_desc(vb, i);

			nents = sgt ? sgt->nents : 1;
			if (!nents)
				nents = 1;
		}
		capacity += VIRTIO_VIDEO_RESOURCE_SG_SIZE(nents);
	}

	return capacity;
}

/*
 * Attaches a buffer to a stream of the device by sending the scatter list of
 * each plane, one after another, as the payload of a RESOURCE_ATTACH command.
 * The list is proportional to the buffer's runs of pages, so it is built in
 * chunks and sent as a descriptor each; no allocation here is larger than one
 * chunk. A zero *resource_id asks for a new resource ID, which is returned
 * through it; a non-zero one attaches the buffer again under the ID the
 * device last knew it by (a camera does after the device was reset).
 */
int virtio_video_attach_buffer(struct virtio_video_device *vvd,
			       uint32_t stream_id, struct vb2_buffer *vb,
			       uint32_t *resource_id)
{
	int ret = 0;
	struct virtio_video_payload *payload;
	size_t buf_size = 0, offset = 0;
	unsigned int i, used, nents;
	uint32_t id = *resource_id;
	struct vb2_queue *vq = vb->vb2_queue;
	enum v4l2_buf_type queue_type = vq->type;
	bool blob = vb->memory != VB2_MEMORY_DMABUF &&
		    vq->mem_ops == &virtio_video_blob_memops;

	if (blob) {
		buf_size = vb->num_planes * VIRTIO_VIDEO_RESOURCE_SG_SIZE(1);
	} else if (vb->memory == VB2_MEMORY_DMABUF) {
		buf_size = virtio_video_sglist_capacity(vb, vvd);
	} else if (vvd->supp_non_contig) {
		for (i = 0; i < vb->num_planes; i++) {
			nents = vb2_dma_sg_plane_desc(vb, i)->nents;
			buf_size += VIRTIO_VIDEO_RESOURCE_SG_SIZE(nents);
		}
	} else {
		buf_size = vb->num_planes * VIRTIO_VIDEO_RESOURCE_SG_SIZE(1);
	}

	payload = virtio_video_payload_alloc(buf_size);
	if (IS_ERR(payload)) {
		ret = PTR_ERR(payload);
		if (ret == -EINVAL)
			v4l2_err(&vvd->v4l2_dev,
				 "the scatter list of a buffer is %zu bytes\n",
				 buf_size);
		return ret;
	}

	for (i = 0; i < vb->num_planes; i++) {
		if (blob) {
			ret = build_virtio_video_sglist_blob(vvd, payload,
							     offset, vb, i,
							     &used);
		} else if (vb->memory == VB2_MEMORY_DMABUF) {
			ret = build_virtio_video_sglist_dmabuf(vvd, payload,
							       offset, vb, i,
							       &used);
		} else if (vvd->supp_non_contig) {
			used = build_virtio_video_sglist(payload, offset, vb, i,
							 vvd->has_iommu);
		} else {
			used = build_virtio_video_sglist_contig(payload,
								offset, vb, i);
		}
		if (ret) {
			virtio_video_payload_free(payload);
			return ret;
		}
		offset += used;
	}
	/* A plane may need fewer entries than its buffer has runs of pages. */
	if (offset < buf_size)
		virtio_video_payload_trim(payload, offset);

	if (!id)
		virtio_video_resource_id_get(vvd, &id);

	ret = virtio_video_cmd_resource_attach(vvd, stream_id, id,
					       to_virtio_queue_type(queue_type),
					       payload);
	if (ret) {
		if (!*resource_id)
			virtio_video_resource_id_put(vvd, id);
		virtio_video_payload_free(payload);
		return ret;
	}

	*resource_id = id;

	return 0;
}

int virtio_video_buf_init(struct vb2_buffer *vb)
{
	int ret;
	uint32_t resource_id = 0;
	struct virtio_video_stream *stream = vb2_get_drv_priv(vb->vb2_queue);
	struct virtio_video_buffer *virtio_vb = to_virtio_vb(vb);
	struct virtio_video_device *vvd = to_virtio_vd(stream->video_dev);

	ret = virtio_video_attach_buffer(vvd, stream->stream_id, vb,
					 &resource_id);
	if (ret)
		return ret;

	virtio_vb->queued = false;
	virtio_vb->resource_id = resource_id;

	return 0;
}

void virtio_video_buf_cleanup(struct vb2_buffer *vb)
{
	struct virtio_video_stream *stream = vb2_get_drv_priv(vb->vb2_queue);
	struct virtio_video_buffer *virtio_vb = to_virtio_vb(vb);
	struct virtio_video_device *vvd = to_virtio_vd(stream->video_dev);

	virtio_video_resource_id_put(vvd, virtio_vb->resource_id);
}

void virtio_video_buf_queue(struct vb2_buffer *vb)
{
	int i, ret;
	struct virtio_video_buffer *virtio_vb;
	uint32_t data_size[VB2_MAX_PLANES] = {0};
	struct virtio_video_stream *stream = vb2_get_drv_priv(vb->vb2_queue);
	struct virtio_video_device *vvd = to_virtio_vd(stream->video_dev);

	for (i = 0; i < vb->num_planes; ++i)
		data_size[i] = vb->planes[i].bytesused;

	virtio_vb = to_virtio_vb(vb);

	ret = virtio_video_cmd_resource_queue(vvd, stream->stream_id,
					      virtio_vb, data_size,
					      vb->num_planes,
					      to_virtio_queue_type(vb->type));
	if (ret) {
		/* Nothing else would ever return it, so its queue never stops. */
		if (ret != -ENODEV)
			v4l2_err(&vvd->v4l2_dev, "failed to queue buffer\n");
		virtio_video_buf_done(virtio_vb, VIRTIO_VIDEO_DEQUEUE_FLAG_ERR, 0,
				      NULL);
		return;
	}

	virtio_vb->queued = true;
}

int virtio_video_qbuf(struct file *file, void *priv,
		      struct v4l2_buffer *buf)
{
	struct virtio_video_stream *stream = file2stream(file);

	if (virtio_video_state(stream) == STREAM_STATE_ERROR)
		return -EIO;

	return v4l2_m2m_ioctl_qbuf(file, priv, buf);
}

int virtio_video_dqbuf(struct file *file, void *priv,
		       struct v4l2_buffer *buf)
{
	struct virtio_video_stream *stream = file2stream(file);

	if (virtio_video_state(stream) == STREAM_STATE_ERROR)
		return -EIO;

	return v4l2_m2m_ioctl_dqbuf(file, priv, buf);
}

int virtio_video_querycap(struct file *file, void *fh,
			  struct v4l2_capability *cap)
{
	struct video_device *video_dev = video_devdata(file);
	struct virtio_video_device *vvd = video_drvdata(file);

	if (strscpy(cap->driver, DRIVER_NAME, sizeof(cap->driver)) < 0)
		v4l2_err(&vvd->v4l2_dev, "failed to copy driver name\n");
	if (strscpy(cap->card, video_dev->name, sizeof(cap->card)) < 0)
		v4l2_err(&vvd->v4l2_dev, "failed to copy card name\n");

	snprintf(cap->bus_info, sizeof(cap->bus_info), "virtio:%s",
		 video_dev->name);

	cap->device_caps = video_dev->device_caps;
	return 0;
}

int virtio_video_enum_framesizes(struct file *file, void *fh,
				 struct v4l2_frmsizeenum *f)
{
	struct virtio_video_stream *stream = file2stream(file);
	struct virtio_video_device *vvd = to_virtio_vd(stream->video_dev);
	struct video_format *fmt;
	struct video_format_frame *frm;
	struct virtio_video_format_frame *frame;
	int idx = f->index;

	fmt = virtio_video_find_video_format(&vvd->input_fmt_list,
					     f->pixel_format);
	if (fmt == NULL)
		fmt = virtio_video_find_video_format(&vvd->output_fmt_list,
						     f->pixel_format);
	if (fmt == NULL)
		return -EINVAL;

	if (idx >= fmt->desc.num_frames)
		return -EINVAL;

	frm = &fmt->frames[idx];
	frame = &frm->frame;

	if (frame->width.min == frame->width.max &&
	    frame->height.min == frame->height.max) {
		f->type = V4L2_FRMSIZE_TYPE_DISCRETE;
		f->discrete.width = frame->width.min;
		f->discrete.height = frame->height.min;
		return 0;
	}

	/* A continuous range is a stepwise range whose step is one, and the
	 * two carry the same information. Report the stepwise form: a client
	 * that reads only that one, as Chromium's V4L2 decoder does, otherwise
	 * keeps a built-in maximum coded size and refuses a larger stream
	 * before it ever opens a decoder.
	 */
	f->type = V4L2_FRMSIZE_TYPE_STEPWISE;
	f->stepwise.min_width = frame->width.min;
	f->stepwise.max_width = frame->width.max;
	f->stepwise.min_height = frame->height.min;
	f->stepwise.max_height = frame->height.max;
	f->stepwise.step_width = frame->width.step ? frame->width.step : 1;
	f->stepwise.step_height = frame->height.step ? frame->height.step : 1;
	return 0;
}

static bool in_stepped_interval(struct virtio_video_format_range range,
				uint32_t point)
{
	if (point < range.min || point > range.max)
		return false;

	if (range.step == 0 && range.min == range.max && range.min == point)
		return true;

	if (range.step != 0 && (point - range.min) % range.step == 0)
		return true;

	return false;
}

int virtio_video_enum_framemintervals(struct file *file, void *fh,
				      struct v4l2_frmivalenum *f)
{
	struct virtio_video_stream *stream = file2stream(file);
	struct virtio_video_device *vvd = to_virtio_vd(stream->video_dev);
	struct video_format *fmt;
	struct video_format_frame *frm;
	struct virtio_video_format_frame *frame;
	struct virtio_video_format_range *frate;
	int idx = f->index;
	int f_idx;

	fmt = virtio_video_find_video_format(&vvd->input_fmt_list,
					     f->pixel_format);
	if (fmt == NULL)
		fmt = virtio_video_find_video_format(&vvd->output_fmt_list,
						     f->pixel_format);
	if (fmt == NULL)
		return -EINVAL;

	frm = NULL;
	for (f_idx = 0; f_idx < fmt->desc.num_frames; f_idx++) {
		frame = &fmt->frames[f_idx].frame;
		if (in_stepped_interval(frame->width, f->width) &&
		    in_stepped_interval(frame->height, f->height)) {
			frm = &fmt->frames[f_idx];
			break;
		}
	}

	if (!frm || f->index >= frm->frame.num_rates)
		return -EINVAL;

	frate = &frm->frame_rates[idx];
	if (frate->max == frate->min) {
		f->type = V4L2_FRMIVAL_TYPE_DISCRETE;
		f->discrete.numerator = 1;
		f->discrete.denominator = frate->max;
	} else {
		f->stepwise.min.numerator = 1;
		f->stepwise.min.denominator = frate->max;
		f->stepwise.max.numerator = 1;
		f->stepwise.max.denominator = frate->min;
		f->stepwise.step.numerator = 1;
		f->stepwise.step.denominator = frate->step;
		if (frate->step == 1)
			f->type = V4L2_FRMIVAL_TYPE_CONTINUOUS;
		else
			f->type = V4L2_FRMIVAL_TYPE_STEPWISE;
	}
	return 0;
}

int virtio_video_stream_get_params(struct virtio_video_device *vvd,
				   struct virtio_video_stream *stream)
{
	int ret;

	ret = virtio_video_cmd_get_params(vvd, stream,
					  VIRTIO_VIDEO_QUEUE_TYPE_INPUT);
	if (ret) {
		v4l2_err(&vvd->v4l2_dev, "failed to get stream in params\n");
		return ret;
	}

	ret = virtio_video_cmd_get_params(vvd, stream,
					  VIRTIO_VIDEO_QUEUE_TYPE_OUTPUT);
	if (ret)
		v4l2_err(&vvd->v4l2_dev, "failed to get stream out params\n");

	return ret;
}

int virtio_video_stream_get_controls(struct virtio_video_device *vvd,
				     struct virtio_video_stream *stream)
{
	int ret;

	ret = virtio_video_cmd_get_control(vvd, stream,
					   VIRTIO_VIDEO_CONTROL_PROFILE);
	if (ret) {
		v4l2_err(&vvd->v4l2_dev, "failed to get stream profile\n");
		goto err_get_ctrl;
	}

	ret = virtio_video_cmd_get_control(vvd, stream,
					   VIRTIO_VIDEO_CONTROL_LEVEL);
	if (ret) {
		v4l2_err(&vvd->v4l2_dev, "failed to get stream level\n");
		goto err_get_ctrl;
	}

	ret = virtio_video_cmd_get_control(vvd, stream,
					   VIRTIO_VIDEO_CONTROL_BITRATE);
	if (ret)
		v4l2_err(&vvd->v4l2_dev, "failed to get stream bitrate\n");

err_get_ctrl:
	return ret;
}

int virtio_video_g_fmt(struct file *file, void *fh, struct v4l2_format *f)
{
	struct video_format_info *info;
	struct v4l2_pix_format_mplane *pix_mp = &f->fmt.pix_mp;
	struct virtio_video_stream *stream = file2stream(file);

	if (!V4L2_TYPE_IS_OUTPUT(f->type))
		info = &stream->out_info;
	else
		info = &stream->in_info;

	virtio_video_format_from_info(info, pix_mp);

	return 0;
}

int virtio_video_s_fmt(struct file *file, void *fh, struct v4l2_format *f)
{
	int i, ret;
	struct virtio_video_stream *stream = file2stream(file);
	struct v4l2_pix_format_mplane *pix_mp = &f->fmt.pix_mp;
	struct virtio_video_device *vvd = to_virtio_vd(stream->video_dev);
	struct video_format_info info;
	struct video_format_info *p_info;
	uint32_t queue;

	ret = virtio_video_try_fmt(stream, f);
	if (ret)
		return ret;

	if (V4L2_TYPE_IS_OUTPUT(f->type)) {
		virtio_video_format_fill_default_info(&info, &stream->in_info);
		queue = VIRTIO_VIDEO_QUEUE_TYPE_INPUT;
	} else {
		virtio_video_format_fill_default_info(&info, &stream->out_info);
		queue = VIRTIO_VIDEO_QUEUE_TYPE_OUTPUT;
	}

	info.frame_width = pix_mp->width;
	info.frame_height = pix_mp->height;
	info.num_planes = pix_mp->num_planes;
	info.fourcc_format = pix_mp->pixelformat;

	for (i = 0; i < info.num_planes; i++) {
		info.plane_format[i].stride =
					 pix_mp->plane_fmt[i].bytesperline;
		info.plane_format[i].plane_size =
					 pix_mp->plane_fmt[i].sizeimage;
	}

	virtio_video_cmd_set_params(vvd, stream, &info, queue);
	virtio_video_stream_get_params(vvd, stream);

	if (V4L2_TYPE_IS_OUTPUT(f->type))
		p_info = &stream->in_info;
	else
		p_info = &stream->out_info;

	virtio_video_format_from_info(p_info, pix_mp);

	return 0;
}

int virtio_video_g_selection(struct file *file, void *fh,
			 struct v4l2_selection *sel)
{
	struct video_format_info *info;
	struct virtio_video_stream *stream = file2stream(file);
	struct virtio_video_device *vvd = video_drvdata(file);

	if (V4L2_TYPE_IS_OUTPUT(sel->type))
		return -EINVAL;
	info = &stream->out_info;

	switch (sel->target) {
	case V4L2_SEL_TGT_COMPOSE:
	case V4L2_SEL_TGT_COMPOSE_BOUNDS:
	case V4L2_SEL_TGT_COMPOSE_PADDED:
	case V4L2_SEL_TGT_COMPOSE_DEFAULT:
		sel->r.width = info->frame_width;
		sel->r.height = info->frame_height;
		break;
	case V4L2_SEL_TGT_CROP_BOUNDS:
	case V4L2_SEL_TGT_CROP_DEFAULT:
	case V4L2_SEL_TGT_CROP:
		sel->r.top = info->crop.top;
		sel->r.left = info->crop.left;
		sel->r.width = info->frame_width;
		sel->r.height = info->frame_height;
		break;
	default:
		v4l2_dbg(1, vvd->debug, &vvd->v4l2_dev,
			 "unsupported/invalid selection target: %d\n",
			 sel->target);
		return -EINVAL;
	}

	return 0;
}

int virtio_video_try_fmt(struct virtio_video_stream *stream,
			 struct v4l2_format *f)
{
	int i, idx = 0;
	struct v4l2_pix_format_mplane *pix_mp = &f->fmt.pix_mp;
	struct virtio_video_device *vvd = to_virtio_vd(stream->video_dev);
	struct video_format *fmt;
	bool found = false;
	struct video_format_frame *frm;
	struct virtio_video_format_frame *frame;

	if (virtio_video_state(stream) == STREAM_STATE_ERROR)
		return -EIO;

	if (V4L2_TYPE_IS_OUTPUT(f->type))
		fmt = virtio_video_find_video_format(&vvd->input_fmt_list,
						     pix_mp->pixelformat);
	else
		fmt = virtio_video_find_video_format(&vvd->output_fmt_list,
						     pix_mp->pixelformat);

	if (!fmt) {
		if (f->type == V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE)
			virtio_video_format_from_info(&stream->out_info,
						      pix_mp);
		else if (f->type == V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE)
			virtio_video_format_from_info(&stream->in_info,
						      pix_mp);
		else
			return -EINVAL;
		return 0;
	}

	for (i = 0; i < fmt->desc.num_frames && !found; i++) {
		frm = &fmt->frames[i];
		frame = &frm->frame;
		if (!within_range(frame->width.min, pix_mp->width,
				  frame->width.max))
			continue;

		if (!within_range(frame->height.min, pix_mp->height,
				  frame->height.max))
			continue;
		idx = i;
		/*
		 * Try to find a more suitable frame size. Go with the current
		 * one otherwise.
		 */
		if (needs_alignment(pix_mp->width, frame->width.step))
			continue;

		if (needs_alignment(pix_mp->height, frame->height.step))
			continue;

		stream->current_frame = frm;
		found = true;
	}

	if (!found) {
		frm = &fmt->frames[idx];
		if (!frm)
			return -EINVAL;

		frame = &frm->frame;
		pix_mp->width = clamp(pix_mp->width, frame->width.min,
				      frame->width.max);
		if (frame->width.step != 0)
			pix_mp->width = ALIGN(pix_mp->width, frame->width.step);

		pix_mp->height = clamp(pix_mp->height, frame->height.min,
				       frame->height.max);
		if (frame->height.step != 0)
			pix_mp->height = ALIGN(pix_mp->height,
					       frame->height.step);
		stream->current_frame = frm;
	}

	/*
	 * A resolved format has to come back with the plane layout S_FMT would
	 * produce. A client that filters its candidates with TRY_FMT, as
	 * Chromium's V4L2 decoder does, drops a capture format whose plane
	 * count or strides disagree with the ones G_FMT reports for it. The
	 * device lays a raw picture out at the pitch a guest allocator gives
	 * its buffers (virtio_video_fill_raw_layout()), so that rule answers
	 * without a round trip to it. A format the rule does not describe takes
	 * the V4L2 core's table, and failing that keeps the plane count the
	 * stream carries. A coded format has no plane layout and stays the
	 * single buffer the input queue accepts.
	 */
	if (V4L2_TYPE_IS_OUTPUT(f->type)) {
		u32 packet = stream->in_info.plane_format[0].plane_size;

		pix_mp->num_planes = 1;
		pix_mp->plane_fmt[0].bytesperline = 0;
		if (pix_mp->plane_fmt[0].sizeimage < packet)
			pix_mp->plane_fmt[0].sizeimage = packet;
	} else if (virtio_video_fill_raw_layout(pix_mp, pix_mp->pixelformat,
						pix_mp->width,
						pix_mp->height) &&
		   v4l2_fill_pixfmt_mp(pix_mp, pix_mp->pixelformat,
				       pix_mp->width, pix_mp->height) < 0) {
		pix_mp->num_planes = stream->out_info.num_planes;
	}

	return 0;
}

static int virtio_video_queue_free(struct virtio_video_device *vvd,
				   struct virtio_video_stream *stream,
				   enum v4l2_buf_type type)
{
	int ret;
	enum virtio_video_queue_type queue_type = to_virtio_queue_type(type);

	ret = virtio_video_cmd_queue_detach_resources(vvd, stream, queue_type);
	if (ret) {
		v4l2_warn(&vvd->v4l2_dev,
			  "failed to destroy resources\n");
		return ret;
	}

	return 0;
}

int virtio_video_reqbufs(struct file *file, void *priv,
			 struct v4l2_requestbuffers *rb)
{
	int ret;
	struct virtio_video_stream *stream = file2stream(file);
	struct v4l2_m2m_ctx *m2m_ctx = stream->fh.m2m_ctx;
	struct virtio_video_device *vvd = video_drvdata(file);
	struct vb2_queue *vq = v4l2_m2m_get_vq(m2m_ctx, rb->type);

	if (rb->count == 0) {
		ret = virtio_video_queue_free(vvd, stream, vq->type);
		if (ret < 0)
			return ret;
	}

	return v4l2_m2m_reqbufs(file, m2m_ctx, rb);
}

int virtio_video_subscribe_event(struct v4l2_fh *fh,
				 const struct v4l2_event_subscription *sub)
{
	switch (sub->type) {
	case V4L2_EVENT_SOURCE_CHANGE:
		return v4l2_src_change_event_subscribe(fh, sub);
	default:
		return v4l2_ctrl_subscribe_event(fh, sub);
	}
}

void virtio_video_queue_eos_event(struct virtio_video_stream *stream)
{
	static const struct v4l2_event eos_event = {
		.type = V4L2_EVENT_EOS
	};

	v4l2_event_queue_fh(&stream->fh, &eos_event);
}

void virtio_video_queue_res_chg_event(struct virtio_video_stream *stream)
{
	static const struct v4l2_event ev_src_ch = {
		.type = V4L2_EVENT_SOURCE_CHANGE,
		.u.src_change.changes =
			V4L2_EVENT_SRC_CH_RESOLUTION,
	};

	v4l2_event_queue_fh(&stream->fh, &ev_src_ch);
}

void virtio_video_handle_error(struct virtio_video_stream *stream)
{
	virtio_video_queue_release_buffers
		(stream, VIRTIO_VIDEO_QUEUE_TYPE_INPUT);

	virtio_video_queue_release_buffers
		(stream, VIRTIO_VIDEO_QUEUE_TYPE_OUTPUT);
}

int virtio_video_queue_release_buffers(struct virtio_video_stream *stream,
				       enum virtio_video_queue_type queue_type)
{
	int ret;
	struct virtio_video_device *vvd = to_virtio_vd(stream->video_dev);
	struct vb2_v4l2_buffer *v4l2_vb;

	/* Raw frames an encoder holds back never reached the device. */
	if (vvd->encoder && queue_type == VIRTIO_VIDEO_QUEUE_TYPE_INPUT)
		virtio_video_enc_return_held(stream);

	ret = virtio_video_cmd_queue_clear(vvd, stream, queue_type);
	if (ret) {
		/* A removed device has already returned every buffer. */
		if (ret != -ENODEV)
			v4l2_err(&vvd->v4l2_dev, "failed to clear queue\n");
		return ret;
	}

	for (;;) {
		if (queue_type == VIRTIO_VIDEO_QUEUE_TYPE_INPUT)
			v4l2_vb = v4l2_m2m_src_buf_remove(stream->fh.m2m_ctx);
		else
			v4l2_vb = v4l2_m2m_dst_buf_remove(stream->fh.m2m_ctx);
		if (!v4l2_vb)
			break;
		v4l2_m2m_buf_done(v4l2_vb, VB2_BUF_STATE_ERROR);
	}

	return 0;
}

void virtio_video_buf_done(struct virtio_video_buffer *virtio_vb,
			   uint32_t flags, uint64_t timestamp,
			   const uint32_t *data_sizes)
{
	int i;
	enum vb2_buffer_state done_state = VB2_BUF_STATE_DONE;
	struct vb2_v4l2_buffer *v4l2_vb = &virtio_vb->v4l2_m2m_vb.vb;
	struct vb2_buffer *vb = &v4l2_vb->vb2_buf;
	struct vb2_queue *vb2_queue = vb->vb2_queue;
	struct virtio_video_stream *stream = vb2_get_drv_priv(vb2_queue);
	struct video_format_info *p_info;

	virtio_vb->queued = false;

	if (flags & VIRTIO_VIDEO_DEQUEUE_FLAG_ERR)
		done_state = VB2_BUF_STATE_ERROR;

	if (flags & VIRTIO_VIDEO_DEQUEUE_FLAG_KEY_FRAME)
		v4l2_vb->flags |= V4L2_BUF_FLAG_KEYFRAME;

	if (flags & VIRTIO_VIDEO_DEQUEUE_FLAG_BFRAME)
		v4l2_vb->flags |= V4L2_BUF_FLAG_BFRAME;

	if (flags & VIRTIO_VIDEO_DEQUEUE_FLAG_PFRAME)
		v4l2_vb->flags |= V4L2_BUF_FLAG_PFRAME;

	if (flags & VIRTIO_VIDEO_DEQUEUE_FLAG_EOS) {
		v4l2_vb->flags |= V4L2_BUF_FLAG_LAST;
		virtio_video_state_update(stream, STREAM_STATE_STOPPED);
		virtio_video_queue_eos_event(stream);
	}

	/*
	 * A capture buffer names the picture it answers whether or not it holds
	 * one: a client matches a failed buffer to the frame it belonged to by
	 * the timestamp, and the buffer's own would be a stale one.
	 */
	if (!V4L2_TYPE_IS_OUTPUT(vb2_queue->type))
		vb->timestamp = timestamp;

	if ((flags & VIRTIO_VIDEO_DEQUEUE_FLAG_ERR) ||
	    (flags & VIRTIO_VIDEO_DEQUEUE_FLAG_EOS)) {
		vb->planes[0].bytesused = 0;

		v4l2_m2m_buf_done(v4l2_vb, done_state);
		return;
	}

	if (!V4L2_TYPE_IS_OUTPUT(vb2_queue->type)) {
		struct virtio_video_device *vvd =
			to_virtio_vd(stream->video_dev);

		if (vvd->encoder) {
			/*
			 * A coded buffer holds as many bytes as the device
			 * wrote; one that claims more than it can hold failed.
			 */
			if (!data_sizes ||
			    data_sizes[0] > vb2_plane_size(vb, 0)) {
				v4l2_vb->flags &= ~(V4L2_BUF_FLAG_KEYFRAME |
						    V4L2_BUF_FLAG_PFRAME |
						    V4L2_BUF_FLAG_BFRAME);
				vb->planes[0].bytesused = 0;
				v4l2_m2m_buf_done(v4l2_vb, VB2_BUF_STATE_ERROR);
				return;
			}
			vb->planes[0].bytesused = data_sizes[0];
		} else {
			p_info = &stream->out_info;
			for (i = 0; i < p_info->num_planes; i++)
				vb->planes[i].bytesused =
					p_info->plane_format[i].plane_size;
		}
	}

	v4l2_m2m_buf_done(v4l2_vb, done_state);
}

static int virtio_video_device_open(struct file *file)
{
	int ret;
	uint32_t stream_id;
	char name[TASK_COMM_LEN];
	struct virtio_video_stream *stream;
	struct video_format *default_fmt;
	enum virtio_video_format format;
	struct video_device *video_dev = video_devdata(file);
	struct virtio_video_device *vvd = video_drvdata(file);

	default_fmt = list_first_entry_or_null(vvd->ops->get_fmt_list(vvd),
					       struct video_format,
					       formats_list_entry);
	if (!default_fmt) {
		v4l2_err(&vvd->v4l2_dev, "device failed to start\n");
		return -EIO;
	}

	stream = kzalloc(sizeof(*stream), GFP_KERNEL);
	if (!stream)
		return -ENOMEM;

	get_task_comm(name, current);
	format = virtio_video_v4l2_format_to_virtio(default_fmt->desc.format);
	virtio_video_stream_id_get(vvd, stream, &stream_id);
	ret = virtio_video_cmd_stream_create(vvd, stream_id, format, name);
	if (ret) {
		v4l2_err(&vvd->v4l2_dev, "failed to create stream\n");
		goto err_stream_create;
	}

	stream->video_dev = video_dev;
	stream->stream_id = stream_id;

	virtio_video_state_reset(stream);

	ret = virtio_video_stream_get_params(vvd, stream);
	if (ret)
		goto err_stream_destroy;

	if (!vvd->encoder && format >= VIRTIO_VIDEO_FORMAT_CODED_MIN &&
	    format <= VIRTIO_VIDEO_FORMAT_CODED_MAX) {
		ret = virtio_video_stream_get_controls(vvd, stream);
		if (ret)
			goto err_stream_destroy;
	}

	if (vvd->ops->init_stream) {
		ret = vvd->ops->init_stream(stream);
		if (ret)
			goto err_stream_destroy;
	}

	mutex_init(&stream->vq_mutex);
	v4l2_fh_init(&stream->fh, video_dev);
	stream->fh.ctrl_handler = &stream->ctrl_handler;

	stream->fh.m2m_ctx = v4l2_m2m_ctx_init(vvd->m2m_dev, stream,
					       vvd->ops->init_queues);
	if (IS_ERR(stream->fh.m2m_ctx)) {
		ret = PTR_ERR(stream->fh.m2m_ctx);
		goto err_init_ctx;
	}

	v4l2_m2m_set_src_buffered(stream->fh.m2m_ctx, true);
	v4l2_m2m_set_dst_buffered(stream->fh.m2m_ctx, true);

	file->private_data = &stream->fh;
	v4l2_fh_add(&stream->fh, file);

	if (vvd->ops->init_ctrls) {
		ret = vvd->ops->init_ctrls(stream);
		if (ret) {
			v4l2_err(&vvd->v4l2_dev, "failed to init controls\n");
			goto err_init_ctrls;
		}
	}
	return 0;

err_init_ctrls:
	v4l2_fh_del(&stream->fh, file);
	mutex_lock(video_dev->lock);
	v4l2_m2m_ctx_release(stream->fh.m2m_ctx);
	mutex_unlock(video_dev->lock);
err_init_ctx:
	v4l2_fh_exit(&stream->fh);
	v4l2_ctrl_handler_free(&stream->ctrl_handler);
err_stream_destroy:
	/* The device made the stream; it must not outlive the failed open. */
	virtio_video_cmd_stream_destroy(vvd, stream_id);
err_stream_create:
	virtio_video_stream_id_put(vvd, stream_id);
	kfree(stream->ctrl_refs);
	kfree(stream);
	return ret;
}

static int virtio_video_device_release(struct file *file)
{
	struct virtio_video_stream *stream = file2stream(file);
	struct video_device *video_dev = video_devdata(file);
	struct virtio_video_device *vvd = video_drvdata(file);

	mutex_lock(video_dev->lock);

	v4l2_fh_del(&stream->fh, file);
	v4l2_m2m_ctx_release(stream->fh.m2m_ctx);

	v4l2_fh_exit(&stream->fh);
	v4l2_ctrl_handler_free(&stream->ctrl_handler);

	virtio_video_cmd_stream_destroy(vvd, stream->stream_id);
	virtio_video_stream_id_put(vvd, stream->stream_id);

	kfree(stream->ctrl_refs);
	kfree(stream);

	mutex_unlock(video_dev->lock);

	return 0;
}

static const struct v4l2_file_operations virtio_video_device_m2m_fops = {
	.owner		= THIS_MODULE,
	.open		= virtio_video_device_open,
	.release	= virtio_video_device_release,
	.poll		= v4l2_m2m_fop_poll,
	.unlocked_ioctl	= video_ioctl2,
	.mmap		= v4l2_m2m_fop_mmap,
};

static void virtio_video_device_run(void *priv)
{

}

static void virtio_video_device_job_abort(void *priv)
{
	struct virtio_video_stream *stream = priv;
	struct virtio_video_device *vvd = to_virtio_vd(stream->video_dev);

	v4l2_m2m_job_finish(vvd->m2m_dev, stream->fh.m2m_ctx);
}

static const struct v4l2_m2m_ops virtio_video_device_m2m_ops = {
	.device_run	= virtio_video_device_run,
	.job_abort	= virtio_video_device_job_abort,
};

static int virtio_video_device_register(struct virtio_video_device *vvd)
{
	int ret;
	struct video_device *vd;

	vd = &vvd->video_dev;

	ret = video_register_device(vd, VFL_TYPE_VIDEO, vvd->vid_dev_nr);
	if (ret) {
		v4l2_err(&vvd->v4l2_dev, "failed to register video device\n");
		return ret;
	}

	v4l2_info(&vvd->v4l2_dev, "Device '%s' registered as /dev/video%d\n",
		  vd->name, vd->num);

	return 0;
}

static void virtio_video_device_unregister(struct virtio_video_device *vvd)
{
	video_unregister_device(&vvd->video_dev);
}

static int
virtio_video_query_capability(struct virtio_video_device *vvd,
			      void *resp_buf,
			      enum virtio_video_queue_type queue_type)
{
	int ret;
	int resp_size = vvd->max_caps_len;

	ret = virtio_video_cmd_query_capability(vvd, resp_buf, resp_size,
						queue_type);
	if (ret)
		v4l2_err(&vvd->v4l2_dev, "failed to query capability\n");

	return ret;
}

int virtio_video_device_init(struct virtio_video_device *vvd)
{
	int ret;
	struct video_device *vd;
	struct v4l2_m2m_dev *m2m_dev;
	void *input_resp_buf, *output_resp_buf;

	output_resp_buf = kzalloc(vvd->max_caps_len, GFP_KERNEL);
	if (!output_resp_buf)
		return -ENOMEM;

	ret = virtio_video_query_capability(vvd, output_resp_buf,
					    VIRTIO_VIDEO_QUEUE_TYPE_OUTPUT);
	if (ret) {
		v4l2_err(&vvd->v4l2_dev, "failed to get output caps\n");
		goto err_output_cap;
	}

	input_resp_buf = kzalloc(vvd->max_caps_len, GFP_KERNEL);
	if (!input_resp_buf) {
		ret = -ENOMEM;
		goto err_input_buf;
	}

	ret = virtio_video_query_capability(vvd, input_resp_buf,
					    VIRTIO_VIDEO_QUEUE_TYPE_INPUT);
	if (ret) {
		v4l2_err(&vvd->v4l2_dev, "failed to get input caps\n");
		goto err_input_cap;
	}

	m2m_dev = v4l2_m2m_init(&virtio_video_device_m2m_ops);
	if (IS_ERR(m2m_dev)) {
		v4l2_err(&vvd->v4l2_dev, "failed to init m2m device\n");
		ret = PTR_ERR(m2m_dev);
		goto err_m2m_dev;
	}

	vvd->m2m_dev = m2m_dev;
	vd = &vvd->video_dev;
	vd->lock = &vvd->video_dev_mutex;
	vd->v4l2_dev = &vvd->v4l2_dev;
	vd->vfl_dir = VFL_DIR_M2M;
	vd->ioctl_ops = NULL;
	vd->fops = &virtio_video_device_m2m_fops;
	vd->device_caps = V4L2_CAP_STREAMING | V4L2_CAP_VIDEO_M2M_MPLANE;
	vd->release = video_device_release_empty;

	/* Use the selection API instead */
	if (!vvd->encoder) {
		v4l2_disable_ioctl(vd, VIDIOC_CROPCAP);
		v4l2_disable_ioctl(vd, VIDIOC_G_CROP);
	}

	video_set_drvdata(vd, vvd);

	INIT_LIST_HEAD(&vvd->input_fmt_list);
	INIT_LIST_HEAD(&vvd->output_fmt_list);
	INIT_LIST_HEAD(&vvd->controls_fmt_list);
	INIT_LIST_HEAD(&vvd->v4l2_ctrl_list);

	vvd->num_output_fmts = 0;
	vvd->num_input_fmts = 0;

	if (vvd->encoder)
		ret = virtio_video_enc_init(vvd);
	else
		ret = virtio_video_dec_init(vvd);
	if (ret)
		goto parse_cap_err;

	ret = virtio_video_parse_virtio_capabilities(vvd, input_resp_buf,
						     output_resp_buf);
	if (ret) {
		v4l2_err(&vvd->v4l2_dev, "failed to parse a function\n");
		goto parse_cap_err;
	}

	if (vvd->encoder)
		ret = virtio_video_query_v4l2_controls(vvd);
	else
		ret = virtio_video_parse_virtio_control(vvd);
	if (ret) {
		v4l2_err(&vvd->v4l2_dev, "failed to query controls\n");
		goto parse_ctrl_err;
	}

	ret = virtio_video_device_register(vvd);
	if (ret) {
		v4l2_err(&vvd->v4l2_dev,
			 "failed to init virtio video device\n");
		goto register_err;
	}

	goto out_cleanup;

register_err:
	virtio_video_clean_control(vvd);
	virtio_video_clean_v4l2_controls(vvd);
parse_ctrl_err:
	virtio_video_clean_capability(vvd);
parse_cap_err:
	v4l2_m2m_release(vvd->m2m_dev);
err_m2m_dev:
err_input_cap:
out_cleanup:
	kfree(input_resp_buf);
err_input_buf:
err_output_cap:
	kfree(output_resp_buf);

	return ret;
}

/*
 * No open or ioctl reaches the driver after this, and every poll and event
 * waiter is woken. A file still open keeps the device until its release.
 */
void virtio_video_device_deinit(struct virtio_video_device *vvd)
{
	virtio_video_device_unregister(vvd);
}

/* What only the last reference to the video device may free. */
void virtio_video_device_free(struct virtio_video_device *vvd)
{
	v4l2_m2m_release(vvd->m2m_dev);
	virtio_video_clean_control(vvd);
	virtio_video_clean_v4l2_controls(vvd);
	virtio_video_clean_capability(vvd);
}
