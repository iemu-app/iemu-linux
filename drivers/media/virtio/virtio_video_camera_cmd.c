// SPDX-License-Identifier: GPL-2.0+
/*
 * The Virtio camera's commands.
 *
 * The camera takes the codecs' stream commands for everything but its queries
 * and the creation of a stream, and it answers each of them, so the driver
 * waits for the answer wherever it depends on the device's word that the
 * command took effect. The one command that does not wait is the one that
 * hands the device a buffer: its answer is the frame.
 */
#include "virtio_video_camera.h"

static int cam_cmd_status(const void *resp, size_t len, size_t want,
			  u32 type_ok)
{
	const struct virtio_video_cmd_hdr *hdr = resp;
	u32 type;

	if (len < sizeof(*hdr))
		return -EIO;

	type = le32_to_cpu(hdr->type);
	if (type != type_ok)
		return virtio_video_resp_errno(type) ?: -EIO;
	if (len < want)
		return -EIO;

	return 0;
}

/* Sends a command that is answered with a bare header. */
static int cam_cmd_nodata(struct virtio_video_device *vvd, const void *req,
			  size_t size)
{
	struct virtio_video_cmd_hdr resp = {};
	size_t len = 0;
	int ret;

	ret = virtio_video_cmd_sync(vvd, req, size, &resp, sizeof(resp), &len);
	if (ret)
		return ret;

	return cam_cmd_status(&resp, len, sizeof(resp),
			      VIRTIO_VIDEO_RESP_OK_NODATA);
}

int virtio_video_cam_cmd_query(struct virtio_video_device *vvd, u32 start,
			       void *resp, size_t resp_size, size_t *len)
{
	struct virtio_video_camera_query req = {
		.hdr.type = cpu_to_le32(VIRTIO_VIDEO_CMD_CAMERA_QUERY),
		.start_index = cpu_to_le32(start),
	};
	int ret;

	ret = virtio_video_cmd_sync(vvd, &req, sizeof(req), resp, resp_size,
				    len);
	if (ret)
		return ret;

	return cam_cmd_status(resp, *len,
			      sizeof(struct virtio_video_camera_query_resp),
			      VIRTIO_VIDEO_RESP_OK_CAMERA_QUERY);
}

int virtio_video_cam_cmd_query_formats(struct virtio_video_device *vvd,
				       u32 camera, u32 kind, void *resp,
				       size_t resp_size)
{
	struct virtio_video_camera_query_formats req = {
		.hdr.type = cpu_to_le32(VIRTIO_VIDEO_CMD_CAMERA_QUERY_FORMATS),
		.camera_index = cpu_to_le32(camera),
		.kind = cpu_to_le32(kind),
	};
	size_t len = 0;
	int ret;

	ret = virtio_video_cmd_sync(vvd, &req, sizeof(req), resp, resp_size,
				    &len);
	if (ret)
		return ret;

	return cam_cmd_status(resp, len,
			      sizeof(struct virtio_video_query_capability_resp),
			      VIRTIO_VIDEO_RESP_OK_QUERY_CAPABILITY);
}

int virtio_video_cam_cmd_query_controls(struct virtio_video_device *vvd,
					u32 camera, u32 start, void *resp,
					size_t resp_size, size_t *len)
{
	struct virtio_video_camera_query_controls req = {
		.hdr.type = cpu_to_le32(VIRTIO_VIDEO_CMD_CAMERA_QUERY_CONTROLS),
		.camera_index = cpu_to_le32(camera),
		.start_index = cpu_to_le32(start),
	};
	int ret;

	ret = virtio_video_cmd_sync(vvd, &req, sizeof(req), resp, resp_size,
				    len);
	if (ret)
		return ret;

	return cam_cmd_status(resp, *len,
			      sizeof(struct virtio_video_query_v4l2_controls_resp),
			      VIRTIO_VIDEO_RESP_OK_QUERY_V4L2_CONTROLS);
}

int virtio_video_cam_cmd_stream_create(struct virtio_video_device *vvd,
				       u32 stream_id, u32 camera, u32 kind,
				       const char *tag)
{
	struct virtio_video_camera_stream_create req = {
		.hdr.type = cpu_to_le32(VIRTIO_VIDEO_CMD_CAMERA_STREAM_CREATE),
		.hdr.stream_id = cpu_to_le32(stream_id),
		.camera_index = cpu_to_le32(camera),
		.kind = cpu_to_le32(kind),
	};

	strscpy((char *)req.tag, tag, sizeof(req.tag));

	return cam_cmd_nodata(vvd, &req, sizeof(req));
}

int virtio_video_cam_cmd_set_params(struct virtio_video_device *vvd,
				    u32 stream_id,
				    const struct virtio_video_params *params)
{
	struct virtio_video_set_params req = {
		.hdr.type = cpu_to_le32(VIRTIO_VIDEO_CMD_SET_PARAMS),
		.hdr.stream_id = cpu_to_le32(stream_id),
		.params = *params,
	};

	return cam_cmd_nodata(vvd, &req, sizeof(req));
}

/*
 * Reads a stream's parameters. -ENOENT says the device has no such stream,
 * which is how a driver finds that the device was reset.
 */
int virtio_video_cam_cmd_get_params(struct virtio_video_device *vvd,
				    u32 stream_id,
				    struct virtio_video_params *params)
{
	struct virtio_video_get_params req = {
		.hdr.type = cpu_to_le32(VIRTIO_VIDEO_CMD_GET_PARAMS),
		.hdr.stream_id = cpu_to_le32(stream_id),
		.queue_type = cpu_to_le32(VIRTIO_VIDEO_QUEUE_TYPE_OUTPUT),
	};
	struct virtio_video_get_params_resp resp = {};
	size_t len = 0;
	int ret;

	ret = virtio_video_cmd_sync(vvd, &req, sizeof(req), &resp,
				    sizeof(resp), &len);
	if (ret)
		return ret;

	ret = cam_cmd_status(&resp, len, sizeof(resp),
			     VIRTIO_VIDEO_RESP_OK_GET_PARAMS);
	if (ret)
		return ret;

	*params = resp.params;

	return 0;
}

/*
 * Stops a stream's capture and completes what it holds as failed
 * (QUEUE_CLEAR); the completions follow the answer. With `detach` the stream
 * also forgets the buffers it was given.
 */
int virtio_video_cam_cmd_clear(struct virtio_video_device *vvd, u32 stream_id,
			       bool detach)
{
	if (detach) {
		struct virtio_video_queue_detach_resources req = {
			.cmd_type = cpu_to_le32(VIRTIO_VIDEO_CMD_QUEUE_DETACH_RESOURCES),
			.stream_id = cpu_to_le32(stream_id),
			.queue_type = cpu_to_le32(VIRTIO_VIDEO_QUEUE_TYPE_OUTPUT),
		};

		return cam_cmd_nodata(vvd, &req, sizeof(req));
	} else {
		struct virtio_video_queue_clear req = {
			.hdr.type = cpu_to_le32(VIRTIO_VIDEO_CMD_QUEUE_CLEAR),
			.hdr.stream_id = cpu_to_le32(stream_id),
			.queue_type = cpu_to_le32(VIRTIO_VIDEO_QUEUE_TYPE_OUTPUT),
		};

		return cam_cmd_nodata(vvd, &req, sizeof(req));
	}
}

int virtio_video_cam_cmd_set_interval(struct virtio_video_device *vvd,
				      u32 stream_id, u32 numerator,
				      u32 denominator)
{
	struct virtio_video_set_stream_info req = {
		.hdr.type = cpu_to_le32(VIRTIO_VIDEO_CMD_SET_STREAM_INFO),
		.hdr.stream_id = cpu_to_le32(stream_id),
		.info.queue_type = cpu_to_le32(VIRTIO_VIDEO_QUEUE_TYPE_OUTPUT),
		.info.frame_interval_numerator = cpu_to_le32(numerator),
		.info.frame_interval_denominator = cpu_to_le32(denominator),
	};

	return cam_cmd_nodata(vvd, &req, sizeof(req));
}

int virtio_video_cam_cmd_get_interval(struct virtio_video_device *vvd,
				      u32 stream_id, u32 *numerator,
				      u32 *denominator)
{
	struct virtio_video_get_stream_info req = {
		.hdr.type = cpu_to_le32(VIRTIO_VIDEO_CMD_GET_STREAM_INFO),
		.hdr.stream_id = cpu_to_le32(stream_id),
		.queue_type = cpu_to_le32(VIRTIO_VIDEO_QUEUE_TYPE_OUTPUT),
	};
	struct virtio_video_get_stream_info_resp resp = {};
	size_t len = 0;
	int ret;

	ret = virtio_video_cmd_sync(vvd, &req, sizeof(req), &resp,
				    sizeof(resp), &len);
	if (ret)
		return ret;

	ret = cam_cmd_status(&resp, len, sizeof(resp),
			     VIRTIO_VIDEO_RESP_OK_STREAM_INFO);
	if (ret)
		return ret;

	*numerator = le32_to_cpu(resp.info.frame_interval_numerator);
	*denominator = le32_to_cpu(resp.info.frame_interval_denominator);

	return 0;
}

/*
 * The answer to a RESOURCE_QUEUE is the buffer's frame, so the driver does not
 * wait for it; the callback hands the buffer back to vb2. The command points
 * the buffer at itself while it is pending, which lets the buffer's owner take
 * it back and stop the callback reaching a buffer that is gone.
 */
static void cam_queue_cb(struct virtio_video_device *vvd,
			 struct virtio_video_vbuffer *vbuf)
{
	const struct virtio_video_camera_queue_resp *resp = (void *)vbuf->resp_buf;
	struct virtio_video_cam_buffer *buf = vbuf->priv;

	/* The buffer was taken back: nothing waits for the answer. */
	if (!buf)
		return;

	if (vbuf->resp_len < sizeof(*resp) ||
	    le32_to_cpu(resp->base.hdr.type) !=
	    VIRTIO_VIDEO_RESP_OK_RESOURCE_QUEUE)
		resp = NULL;

	virtio_video_cam_complete(buf, resp);
}

int virtio_video_cam_cmd_queue(struct virtio_video_device *vvd, u32 stream_id,
			       struct virtio_video_cam_buffer *buf)
{
	struct virtio_video_resource_queue *req;
	struct virtio_video_vbuffer *vbuf;

	req = virtio_video_alloc_req_resp(vvd, cam_queue_cb, &vbuf,
					  sizeof(*req),
					  sizeof(struct virtio_video_camera_queue_resp),
					  NULL);
	if (IS_ERR(req))
		return PTR_ERR(req);

	req->cmd_type = cpu_to_le32(VIRTIO_VIDEO_CMD_RESOURCE_QUEUE);
	req->stream_id = cpu_to_le32(stream_id);
	req->queue_type = cpu_to_le32(VIRTIO_VIDEO_QUEUE_TYPE_OUTPUT);
	req->resource_id = cpu_to_le32(buf->resource_id);
	if (buf->group_more)
		req->flags = cpu_to_le32(VIRTIO_VIDEO_CAMERA_QUEUE_F_GROUP_MORE);
	req->timestamp = cpu_to_le64(buf->cookie);

	vbuf->priv = buf;
	vbuf->owner = &buf->cmd;

	return virtio_video_queue_cmd_buffer(vvd, vbuf);
}
