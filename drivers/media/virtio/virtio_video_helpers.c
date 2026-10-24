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

#include "virtio_video.h"

struct virtio_video_convert_table {
	uint32_t virtio_value;
	uint32_t v4l2_value;
};

static struct virtio_video_convert_table level_table[] = {
	{ VIRTIO_VIDEO_LEVEL_HEVC_1, V4L2_MPEG_VIDEO_HEVC_LEVEL_1 },
	{ VIRTIO_VIDEO_LEVEL_HEVC_2, V4L2_MPEG_VIDEO_HEVC_LEVEL_2 },
	{ VIRTIO_VIDEO_LEVEL_HEVC_2_1, V4L2_MPEG_VIDEO_HEVC_LEVEL_2_1 },
	{ VIRTIO_VIDEO_LEVEL_HEVC_3, V4L2_MPEG_VIDEO_HEVC_LEVEL_3 },
	{ VIRTIO_VIDEO_LEVEL_HEVC_3_1, V4L2_MPEG_VIDEO_HEVC_LEVEL_3_1 },
	{ VIRTIO_VIDEO_LEVEL_HEVC_4, V4L2_MPEG_VIDEO_HEVC_LEVEL_4 },
	{ VIRTIO_VIDEO_LEVEL_HEVC_4_1, V4L2_MPEG_VIDEO_HEVC_LEVEL_4_1 },
	{ VIRTIO_VIDEO_LEVEL_HEVC_5, V4L2_MPEG_VIDEO_HEVC_LEVEL_5 },
	{ VIRTIO_VIDEO_LEVEL_HEVC_5_1, V4L2_MPEG_VIDEO_HEVC_LEVEL_5_1 },
	{ VIRTIO_VIDEO_LEVEL_HEVC_5_2, V4L2_MPEG_VIDEO_HEVC_LEVEL_5_2 },
	{ VIRTIO_VIDEO_LEVEL_HEVC_6, V4L2_MPEG_VIDEO_HEVC_LEVEL_6 },
	{ VIRTIO_VIDEO_LEVEL_HEVC_6_1, V4L2_MPEG_VIDEO_HEVC_LEVEL_6_1 },
	{ VIRTIO_VIDEO_LEVEL_HEVC_6_2, V4L2_MPEG_VIDEO_HEVC_LEVEL_6_2 },

	{ VIRTIO_VIDEO_LEVEL_H264_1_0, V4L2_MPEG_VIDEO_H264_LEVEL_1_0 },
	{ VIRTIO_VIDEO_LEVEL_H264_1_1, V4L2_MPEG_VIDEO_H264_LEVEL_1_1 },
	{ VIRTIO_VIDEO_LEVEL_H264_1_2, V4L2_MPEG_VIDEO_H264_LEVEL_1_2 },
	{ VIRTIO_VIDEO_LEVEL_H264_1_3, V4L2_MPEG_VIDEO_H264_LEVEL_1_3 },
	{ VIRTIO_VIDEO_LEVEL_H264_2_0, V4L2_MPEG_VIDEO_H264_LEVEL_2_0 },
	{ VIRTIO_VIDEO_LEVEL_H264_2_1, V4L2_MPEG_VIDEO_H264_LEVEL_2_1 },
	{ VIRTIO_VIDEO_LEVEL_H264_2_2, V4L2_MPEG_VIDEO_H264_LEVEL_2_2 },
	{ VIRTIO_VIDEO_LEVEL_H264_3_0, V4L2_MPEG_VIDEO_H264_LEVEL_3_0 },
	{ VIRTIO_VIDEO_LEVEL_H264_3_1, V4L2_MPEG_VIDEO_H264_LEVEL_3_1 },
	{ VIRTIO_VIDEO_LEVEL_H264_3_2, V4L2_MPEG_VIDEO_H264_LEVEL_3_2 },
	{ VIRTIO_VIDEO_LEVEL_H264_4_0, V4L2_MPEG_VIDEO_H264_LEVEL_4_0 },
	{ VIRTIO_VIDEO_LEVEL_H264_4_1, V4L2_MPEG_VIDEO_H264_LEVEL_4_1 },
	{ VIRTIO_VIDEO_LEVEL_H264_4_2, V4L2_MPEG_VIDEO_H264_LEVEL_4_2 },
	{ VIRTIO_VIDEO_LEVEL_H264_5_0, V4L2_MPEG_VIDEO_H264_LEVEL_5_0 },
	{ VIRTIO_VIDEO_LEVEL_H264_5_1, V4L2_MPEG_VIDEO_H264_LEVEL_5_1 },
	{ VIRTIO_VIDEO_LEVEL_H264_5_2, V4L2_MPEG_VIDEO_H264_LEVEL_5_2 },
	{ VIRTIO_VIDEO_LEVEL_H264_6_0, V4L2_MPEG_VIDEO_H264_LEVEL_6_0 },
	{ VIRTIO_VIDEO_LEVEL_H264_6_1, V4L2_MPEG_VIDEO_H264_LEVEL_6_1 },
	{ VIRTIO_VIDEO_LEVEL_H264_6_2, V4L2_MPEG_VIDEO_H264_LEVEL_6_2 },
	{ 0 },
};

uint32_t virtio_video_level_to_v4l2(uint32_t level)
{
	size_t idx;

	for (idx = 0; idx < ARRAY_SIZE(level_table); idx++) {
		if (level_table[idx].virtio_value == level)
			return level_table[idx].v4l2_value;
	}

	return 0;
}

static struct virtio_video_convert_table profile_table[] = {
	{ VIRTIO_VIDEO_PROFILE_H264_CONSTRAINED_BASELINE, V4L2_MPEG_VIDEO_H264_PROFILE_CONSTRAINED_BASELINE },
	{ VIRTIO_VIDEO_PROFILE_H264_CONSTRAINED_HIGH, V4L2_MPEG_VIDEO_H264_PROFILE_CONSTRAINED_HIGH },
	{ VIRTIO_VIDEO_PROFILE_HEVC_MAIN, V4L2_MPEG_VIDEO_HEVC_PROFILE_MAIN },
	{ VIRTIO_VIDEO_PROFILE_HEVC_MAIN10, V4L2_MPEG_VIDEO_HEVC_PROFILE_MAIN_10 },
	{ VIRTIO_VIDEO_PROFILE_VP9_PROFILE0, V4L2_MPEG_VIDEO_VP9_PROFILE_0 },
	{ VIRTIO_VIDEO_PROFILE_VP9_PROFILE1, V4L2_MPEG_VIDEO_VP9_PROFILE_1 },
	{ VIRTIO_VIDEO_PROFILE_VP9_PROFILE2, V4L2_MPEG_VIDEO_VP9_PROFILE_2 },
	{ VIRTIO_VIDEO_PROFILE_VP9_PROFILE3, V4L2_MPEG_VIDEO_VP9_PROFILE_3 },
	{ VIRTIO_VIDEO_PROFILE_H264_BASELINE,
		V4L2_MPEG_VIDEO_H264_PROFILE_BASELINE },
	{ VIRTIO_VIDEO_PROFILE_H264_MAIN, V4L2_MPEG_VIDEO_H264_PROFILE_MAIN },
	{ VIRTIO_VIDEO_PROFILE_H264_EXTENDED,
		V4L2_MPEG_VIDEO_H264_PROFILE_EXTENDED },
	{ VIRTIO_VIDEO_PROFILE_H264_HIGH, V4L2_MPEG_VIDEO_H264_PROFILE_HIGH },
	{ VIRTIO_VIDEO_PROFILE_H264_HIGH10PROFILE,
		V4L2_MPEG_VIDEO_H264_PROFILE_HIGH_10 },
	{ VIRTIO_VIDEO_PROFILE_H264_HIGH422PROFILE,
		V4L2_MPEG_VIDEO_H264_PROFILE_HIGH_422},
	{ VIRTIO_VIDEO_PROFILE_H264_HIGH444PREDICTIVEPROFILE,
		V4L2_MPEG_VIDEO_H264_PROFILE_HIGH_444_PREDICTIVE },
	{ VIRTIO_VIDEO_PROFILE_H264_SCALABLEBASELINE,
		V4L2_MPEG_VIDEO_H264_PROFILE_SCALABLE_BASELINE },
	{ VIRTIO_VIDEO_PROFILE_H264_SCALABLEHIGH,
		V4L2_MPEG_VIDEO_H264_PROFILE_SCALABLE_HIGH },
	{ VIRTIO_VIDEO_PROFILE_H264_STEREOHIGH,
		V4L2_MPEG_VIDEO_H264_PROFILE_STEREO_HIGH },
	{ VIRTIO_VIDEO_PROFILE_H264_MULTIVIEWHIGH,
		V4L2_MPEG_VIDEO_H264_PROFILE_MULTIVIEW_HIGH },
	{ 0 },
};

uint32_t virtio_video_profile_to_v4l2(uint32_t profile)
{
	size_t idx;

	for (idx = 0; idx < ARRAY_SIZE(profile_table); idx++) {
		if (profile_table[idx].virtio_value == profile)
			return profile_table[idx].v4l2_value;
	}

	return 0;
}

static struct virtio_video_convert_table format_table[] = {
	{ VIRTIO_VIDEO_FORMAT_ARGB8888, V4L2_PIX_FMT_ARGB32 },
	{ VIRTIO_VIDEO_FORMAT_BGRA8888, V4L2_PIX_FMT_ABGR32 },
	{ VIRTIO_VIDEO_FORMAT_RGBA8888, V4L2_PIX_FMT_RGB32 },
	{ VIRTIO_VIDEO_FORMAT_NV12, V4L2_PIX_FMT_NV12M },
	{ VIRTIO_VIDEO_FORMAT_P010, V4L2_PIX_FMT_P010 },
	{ VIRTIO_VIDEO_FORMAT_MJPEG, V4L2_PIX_FMT_MJPEG },
	{ VIRTIO_VIDEO_FORMAT_YUV420, V4L2_PIX_FMT_YUV420M },
	{ VIRTIO_VIDEO_FORMAT_YVU420, V4L2_PIX_FMT_YVU420 },
	{ VIRTIO_VIDEO_FORMAT_YUV422, V4L2_PIX_FMT_YUYV },
	{ VIRTIO_VIDEO_FORMAT_MPEG2, V4L2_PIX_FMT_MPEG2 },
	{ VIRTIO_VIDEO_FORMAT_MPEG4, V4L2_PIX_FMT_MPEG4 },
	{ VIRTIO_VIDEO_FORMAT_H264, V4L2_PIX_FMT_H264 },
	{ VIRTIO_VIDEO_FORMAT_HEVC, V4L2_PIX_FMT_HEVC },
	{ VIRTIO_VIDEO_FORMAT_VP8, V4L2_PIX_FMT_VP8 },
	{ VIRTIO_VIDEO_FORMAT_VP9, V4L2_PIX_FMT_VP9 },
	/*
	 * Further names of the same wire formats, which the encoder lists
	 * alongside the ones above. The lookup in the wire direction takes the
	 * first row, so they change no decoder answer.
	 */
	{ VIRTIO_VIDEO_FORMAT_NV12, V4L2_PIX_FMT_NV12 },
	{ VIRTIO_VIDEO_FORMAT_YUV420, V4L2_PIX_FMT_YUV420 },
	{ VIRTIO_VIDEO_FORMAT_NV16, V4L2_PIX_FMT_NV16M },
	{ VIRTIO_VIDEO_FORMAT_NV16, V4L2_PIX_FMT_NV16 },
	{ VIRTIO_VIDEO_FORMAT_NV24, V4L2_PIX_FMT_NV24 },
	{ VIRTIO_VIDEO_FORMAT_RGBA8888, V4L2_PIX_FMT_RGBA32 },
	{ VIRTIO_VIDEO_FORMAT_MJPEG, V4L2_PIX_FMT_JPEG },
	{ 0 },
};

uint32_t virtio_video_format_to_v4l2(uint32_t format)
{
	size_t idx;

	for (idx = 0; idx < ARRAY_SIZE(format_table); idx++) {
		if (format_table[idx].virtio_value == format)
			return format_table[idx].v4l2_value;
	}

	return 0;
}

uint32_t virtio_video_v4l2_format_to_virtio(uint32_t v4l2_format)
{
	size_t idx;

	for (idx = 0; idx < ARRAY_SIZE(format_table); idx++) {
		if (format_table[idx].v4l2_value == v4l2_format)
			return format_table[idx].virtio_value;
	}

	return 0;
}

struct video_format *virtio_video_find_video_format(struct list_head *fmts_list,
						    uint32_t format)
{
	struct video_format *fmt = NULL;

	list_for_each_entry(fmt, fmts_list, formats_list_entry) {
		if (fmt->desc.format == format ||
		    (fmt->alt_format && fmt->alt_format == format))
			return fmt;
	}

	return NULL;
}

void virtio_video_format_from_info(struct video_format_info *info,
				   struct v4l2_pix_format_mplane *pix_mp)
{
	int i;

	pix_mp->width = info->frame_width;
	pix_mp->height = info->frame_height;
	pix_mp->field = V4L2_FIELD_NONE;
	pix_mp->colorspace = V4L2_COLORSPACE_REC709;
	pix_mp->xfer_func = 0;
	pix_mp->ycbcr_enc = 0;
	pix_mp->quantization = 0;
	memset(pix_mp->reserved, 0, sizeof(pix_mp->reserved));
	memset(pix_mp->plane_fmt[0].reserved, 0,
	       sizeof(pix_mp->plane_fmt[0].reserved));

	pix_mp->num_planes = info->num_planes;
	pix_mp->pixelformat = info->fourcc_format;

	for (i = 0; i < info->num_planes; i++) {
		pix_mp->plane_fmt[i].bytesperline =
					 info->plane_format[i].stride;
		pix_mp->plane_fmt[i].sizeimage =
					 info->plane_format[i].plane_size;
	}
}

void virtio_video_format_fill_default_info(struct video_format_info *dst_info,
					  struct video_format_info *src_info)
{
	memcpy(dst_info, src_info, sizeof(*dst_info));
}

/*
 * The layout the device gives a raw picture in a guest buffer. Its rows lie at
 * the pitch a guest allocator gives a buffer the host GPU samples, a multiple
 * of 16 bytes (of 32 for planar luma, with half of that for each chroma
 * plane), and the plane heights stay tight, so a plane starts where the rows
 * of the earlier planes end. The device states this layout in the plane
 * formats it negotiates, so S_FMT and G_FMT report it and TRY_FMT has to
 * predict it: a client that compares the two rejects a format whose strides
 * appear only once it is set. The rule is the device's (raw_pitch.hpp in the
 * host), the strides are what the device answers once the format is set, and
 * a format the device does not lay out like this returns -ENOENT for the
 * caller to describe.
 */
int virtio_video_fill_raw_layout(struct v4l2_pix_format_mplane *pix_mp,
				 u32 fourcc, u32 width, u32 height)
{
	const struct v4l2_format_info *info = v4l2_format_info(fourcc);
	struct {
		u64 stride;
		u64 rows;
	} comp[3];
	u32 chroma_rows = DIV_ROUND_UP(height, 2);
	unsigned int comps, i;
	u64 size;

	if (!info)
		return -ENOENT;

	switch (fourcc) {
	case V4L2_PIX_FMT_NV12:
	case V4L2_PIX_FMT_NV12M:
	case V4L2_PIX_FMT_NV21:
	case V4L2_PIX_FMT_NV21M:
		comps = 2;
		comp[0].stride = ALIGN(width, 16);
		comp[0].rows = height;
		comp[1].stride = comp[0].stride;
		comp[1].rows = chroma_rows;
		break;
	case V4L2_PIX_FMT_YUV420:
	case V4L2_PIX_FMT_YUV420M:
	case V4L2_PIX_FMT_YVU420:
	case V4L2_PIX_FMT_YVU420M:
		comps = 3;
		comp[0].stride = ALIGN(width, 32);
		comp[0].rows = height;
		comp[1].stride = comp[0].stride / 2;
		comp[1].rows = chroma_rows;
		comp[2] = comp[1];
		break;
	case V4L2_PIX_FMT_P010:
		comps = 2;
		comp[0].stride = ALIGN((u64)width * 2, 16);
		comp[0].rows = height;
		comp[1].stride = comp[0].stride;
		comp[1].rows = chroma_rows;
		break;
	case V4L2_PIX_FMT_NV16:
	case V4L2_PIX_FMT_NV16M:
		comps = 2;
		comp[0].stride = ALIGN(width, 16);
		comp[0].rows = height;
		comp[1].stride = comp[0].stride;
		comp[1].rows = height;
		break;
	case V4L2_PIX_FMT_NV24:
		comps = 2;
		comp[0].stride = ALIGN(width, 16);
		comp[0].rows = height;
		comp[1].stride = ALIGN((u64)width * 2, 16);
		comp[1].rows = height;
		break;
	case V4L2_PIX_FMT_ABGR32:
	case V4L2_PIX_FMT_ARGB32:
	case V4L2_PIX_FMT_RGB32:
	case V4L2_PIX_FMT_RGBA32:
		comps = 1;
		comp[0].stride = ALIGN((u64)width * 4, 16);
		comp[0].rows = height;
		break;
	default:
		return -ENOENT;
	}

	/* One buffer for all the planes, or one for each. */
	if (info->mem_planes != 1 && info->mem_planes != comps)
		return -ENOENT;

	for (i = 0; i < comps; i++)
		if (comp[i].stride * comp[i].rows > U32_MAX || comp[i].stride > U32_MAX)
			return -EINVAL;

	memset(pix_mp->plane_fmt, 0, sizeof(pix_mp->plane_fmt));
	pix_mp->width = width;
	pix_mp->height = height;
	pix_mp->pixelformat = fourcc;
	pix_mp->num_planes = info->mem_planes;
	if (info->mem_planes == 1) {
		for (size = 0, i = 0; i < comps; i++)
			size += comp[i].stride * comp[i].rows;
		if (size > U32_MAX)
			return -EINVAL;
		pix_mp->plane_fmt[0].bytesperline = comp[0].stride;
		pix_mp->plane_fmt[0].sizeimage = size;
	} else {
		for (i = 0; i < comps; i++) {
			pix_mp->plane_fmt[i].bytesperline = comp[i].stride;
			pix_mp->plane_fmt[i].sizeimage = comp[i].stride * comp[i].rows;
		}
	}

	return 0;
}
