// SPDX-License-Identifier: GPL-2.0+
/*
 * The Virtio camera device.
 *
 * One device carries every camera of the host. The driver asks which there are
 * (VIRTIO_VIDEO_CMD_CAMERA_QUERY), what each offers, and which controls it has,
 * and registers a capture node and a metadata node for each, from /dev/video10
 * up (see virtio_video_camera.h). The camera is a device of its own kind, not a
 * video_device of the codecs': the nodes outlive its removal for as long as a
 * file is open, so what they use is freed by the last of them, through the
 * reference the driver and every registered node hold on the device.
 *
 * A system suspend stops the streams that hold buffers, so the device holds no
 * request while the rings are off. The transport keeps a request the device
 * holds across a ring disable all the same; a change of the guest's memory or
 * of a ring, or a teardown, is what resets the device. If it was reset, the
 * resume finds the streams gone and makes them again, with their controls and
 * buffers.
 */
#include "virtio_video_camera.h"

struct virtio_video_camera *
virtio_video_cam_find(struct virtio_video_device *vvd, u32 index)
{
	unsigned int i;

	for (i = 0; i < vvd->num_cameras; i++)
		if (vvd->cameras[i].index == index)
			return &vvd->cameras[i];

	return NULL;
}

/* Reads the formats a camera's video or still streams offer. */
static int cam_query_formats(struct virtio_video_camera *cam, u32 kind,
			     struct list_head *list)
{
	struct virtio_video_device *vvd = cam->vvd;
	struct virtio_video_query_capability_resp *resp;
	u32 count = 0;
	int ret;

	resp = kzalloc(vvd->max_caps_len, GFP_KERNEL);
	if (!resp)
		return -ENOMEM;

	ret = virtio_video_cam_cmd_query_formats(vvd, cam->index, kind, resp,
						 vvd->max_caps_len);
	/* A camera with no video, or no stills, has an empty list. */
	if (!ret && le32_to_cpu(resp->num_descs))
		ret = virtio_video_parse_virtio_capability(vvd, resp, list,
							   &count);
	if (ret)
		virtio_video_free_format_list(list);
	kfree(resp);

	return ret;
}

static int cam_setup(struct virtio_video_camera *cam)
{
	struct virtio_video_device *vvd = cam->vvd;
	int ret;

	cam->blocked = vvd->camera_session_flags &
		       VIRTIO_VIDEO_CAMERA_SESSION_F_BLOCKED;

	ret = cam_query_formats(cam, VIRTIO_VIDEO_CAMERA_STREAM_VIDEO,
				&cam->video_formats);
	if (ret)
		return ret;

	ret = cam_query_formats(cam, VIRTIO_VIDEO_CAMERA_STREAM_STILL,
				&cam->still_formats);
	if (ret)
		return ret;

	if (list_empty(&cam->video_formats) && list_empty(&cam->still_formats))
		return -ENODEV;

	ret = virtio_video_cam_ctrls_init(cam);
	if (ret)
		return ret;

	return virtio_video_cam_register_nodes(cam);
}

/* Asks the device which cameras it has. */
static int cam_query_cameras(struct virtio_video_device *vvd)
{
	struct virtio_video_camera_query_resp *resp;
	size_t size = vvd->max_resp_len;
	u32 start = 0, expected = 0;
	bool first = true;
	int ret;

	if (size < sizeof(*resp) + sizeof(struct virtio_video_camera_desc))
		return -EINVAL;

	resp = kzalloc(size, GFP_KERNEL);
	if (!resp)
		return -ENOMEM;

	for (;;) {
		const struct virtio_video_camera_desc *descs = (void *)(resp + 1);
		u32 num, next, i, total;
		size_t len;

		ret = virtio_video_cam_cmd_query(vvd, start, resp, size, &len);
		if (ret)
			break;

		if (le32_to_cpu(resp->desc_size) != sizeof(*descs)) {
			v4l2_err(&vvd->v4l2_dev,
				 "camera descriptions of %u bytes, not %zu\n",
				 le32_to_cpu(resp->desc_size), sizeof(*descs));
			ret = -EIO;
			break;
		}

		total = le32_to_cpu(resp->num_cameras);
		num = le32_to_cpu(resp->num_descs);
		if (total > VIRTIO_VIDEO_CAMERA_MAX_CAMERAS ||
		    num > (len - sizeof(*resp)) / sizeof(*descs)) {
			ret = -EIO;
			break;
		}
		/*
		 * The array is sized by the first page's total, and every page
		 * after it must say the same: the device could otherwise
		 * have the driver write past the array.
		 */
		if (first) {
			expected = total;
			first = false;
		} else if (total != expected) {
			ret = -EIO;
			break;
		}
		vvd->camera_session_flags = le32_to_cpu(resp->session_flags);

		if (!vvd->cameras && expected) {
			vvd->cameras = kcalloc(expected, sizeof(*vvd->cameras),
					       GFP_KERNEL);
			if (!vvd->cameras) {
				ret = -ENOMEM;
				break;
			}
		}
		if (vvd->num_cameras + num > expected) {
			ret = -EIO;
			break;
		}

		for (i = 0; i < num; i++) {
			struct virtio_video_camera *cam =
				&vvd->cameras[vvd->num_cameras];
			u32 index = le32_to_cpu(descs[i].index);

			/* Every other command names a camera by this. */
			if (index >= VIRTIO_VIDEO_CAMERA_MAX_CAMERAS ||
			    virtio_video_cam_find(vvd, index)) {
				ret = -EIO;
				goto out;
			}
			cam->vvd = vvd;
			cam->index = index;
			memcpy(cam->desc_raw, &descs[i], sizeof(cam->desc_raw));
			mutex_init(&cam->lock);
			mutex_init(&cam->carrier_lock);
			INIT_LIST_HEAD(&cam->files);
			INIT_LIST_HEAD(&cam->video_formats);
			INIT_LIST_HEAD(&cam->still_formats);
			vvd->num_cameras++;
		}

		next = le32_to_cpu(resp->next_index);
		if (!next)
			break;
		/* Every page moves forward, or the list never ends. */
		if (!num || next <= start) {
			ret = -EIO;
			break;
		}
		start = next;
	}
out:
	kfree(resp);

	return ret;
}

/*
 * The sizes of the wire structures the driver reads and writes in place: a
 * layout change of the shared header shows here, at build time, rather than as
 * a device the driver misreads.
 */
static void cam_check_wire_sizes(void)
{
	BUILD_BUG_ON(sizeof(struct virtio_video_cmd_hdr) != 8);
	BUILD_BUG_ON(sizeof(struct virtio_video_params) != 112);
	BUILD_BUG_ON(sizeof(struct virtio_video_get_params) != 16);
	BUILD_BUG_ON(sizeof(struct virtio_video_get_params_resp) != 120);
	BUILD_BUG_ON(sizeof(struct virtio_video_set_params) != 120);
	BUILD_BUG_ON(sizeof(struct virtio_video_stream_create) != 88);
	BUILD_BUG_ON(sizeof(struct virtio_video_resource_queue) != 64);
	BUILD_BUG_ON(sizeof(struct virtio_video_resource_queue_resp) != 56);
	BUILD_BUG_ON(sizeof(struct virtio_video_queue_clear) != 16);
	BUILD_BUG_ON(sizeof(struct virtio_video_query_capability) != 16);
	BUILD_BUG_ON(sizeof(struct virtio_video_query_capability_resp) != 16);
	BUILD_BUG_ON(sizeof(struct virtio_video_v4l2_control_desc) != 64);
	BUILD_BUG_ON(sizeof(struct virtio_video_v4l2_control_value) != 16);
	BUILD_BUG_ON(sizeof(struct virtio_video_v4l2_controls) != 16);
	BUILD_BUG_ON(sizeof(struct virtio_video_v4l2_controls_resp) != 16);
	BUILD_BUG_ON(sizeof(struct virtio_video_camera_query) != 16);
	BUILD_BUG_ON(sizeof(struct virtio_video_camera_desc) != 328);
	BUILD_BUG_ON(sizeof(struct virtio_video_camera_query_resp) != 32);
	BUILD_BUG_ON(sizeof(struct virtio_video_camera_query_formats) != 16);
	BUILD_BUG_ON(sizeof(struct virtio_video_camera_query_controls) != 16);
	BUILD_BUG_ON(sizeof(struct virtio_video_camera_stream_create) != 88);
	BUILD_BUG_ON(sizeof(struct virtio_video_camera_queue_resp) != 64);
	BUILD_BUG_ON(sizeof(struct virtio_video_camera_meta) != 168);
	/* The rest the camera's commands and answers carry or parse. */
	BUILD_BUG_ON(sizeof(struct virtio_video_stream_destroy) != 8);
	BUILD_BUG_ON(sizeof(struct virtio_video_resource_attach) != 16);
	BUILD_BUG_ON(sizeof(struct virtio_video_resource_sg_list) != 8);
	BUILD_BUG_ON(sizeof(struct virtio_video_resource_sg_entry) != 16);
	BUILD_BUG_ON(sizeof(struct virtio_video_queue_detach_resources) != 16);
	BUILD_BUG_ON(sizeof(struct virtio_video_get_stream_info) != 16);
	BUILD_BUG_ON(sizeof(struct virtio_video_get_stream_info_resp) != 40);
	BUILD_BUG_ON(sizeof(struct virtio_video_set_stream_info) != 40);
	BUILD_BUG_ON(sizeof(struct virtio_video_stream_info) != 32);
	BUILD_BUG_ON(sizeof(struct virtio_video_query_v4l2_controls) != 16);
	BUILD_BUG_ON(sizeof(struct virtio_video_query_v4l2_controls_resp) != 16);
	BUILD_BUG_ON(sizeof(struct virtio_video_format_desc) != 24);
	BUILD_BUG_ON(sizeof(struct virtio_video_format_frame) != 40);
	BUILD_BUG_ON(sizeof(struct virtio_video_format_range) != 16);
	BUILD_BUG_ON(sizeof(struct virtio_video_event) != 8);
}

int virtio_video_camera_init(struct virtio_video_device *vvd)
{
	unsigned int i, registered = 0;
	int ret;

	cam_check_wire_sizes();

	/*
	 * The format parser frees what it parsed from these on a failure, and a
	 * camera never fills them: only the codecs' init makes them empty.
	 */
	INIT_LIST_HEAD(&vvd->input_fmt_list);
	INIT_LIST_HEAD(&vvd->output_fmt_list);

	ret = cam_query_cameras(vvd);
	if (ret)
		return ret;

	/* A device with no camera is a device with nothing to register. */
	if (!vvd->num_cameras)
		return 0;

	for (i = 0; i < vvd->num_cameras; i++) {
		struct virtio_video_camera *cam = &vvd->cameras[i];

		ret = cam_setup(cam);
		if (ret) {
			/* The others stay: one camera failing is not the device. */
			v4l2_err(&vvd->v4l2_dev,
				 "camera %u cannot be registered (%d)\n",
				 cam->index, ret);
			continue;
		}
		registered++;
	}

	return registered ? 0 : -ENODEV;
}

/* The device is going away: no node opens or answers an ioctl any more. */
void virtio_video_camera_deinit(struct virtio_video_device *vvd)
{
	unsigned int i;

	for (i = 0; i < vvd->num_cameras; i++)
		virtio_video_cam_unregister_nodes(&vvd->cameras[i]);
}

static void virtio_video_camera_free(struct kref *ref)
{
	struct virtio_video_device *vvd =
		container_of(ref, struct virtio_video_device, ref);
	unsigned int i;

	for (i = 0; i < vvd->num_cameras; i++) {
		struct virtio_video_camera *cam = &vvd->cameras[i];

		virtio_video_free_format_list(&cam->video_formats);
		virtio_video_free_format_list(&cam->still_formats);
		virtio_video_cam_ctrls_free(cam);
		mutex_destroy(&cam->lock);
		mutex_destroy(&cam->carrier_lock);
	}
	kfree(vvd->cameras);

	virtio_video_free_vbufs(vvd);
	v4l2_device_unregister(&vvd->v4l2_dev);
	idr_destroy(&vvd->resource_idr);
	idr_destroy(&vvd->stream_idr);
	mutex_destroy(&vvd->eventq.lock);
	mutex_destroy(&vvd->video_dev_mutex);
	kfree(vvd);
}

void virtio_video_camera_put(struct virtio_video_device *vvd)
{
	kref_put(&vvd->ref, virtio_video_camera_free);
}

/*
 * The camera events say what the host did to a camera: it became unavailable or
 * available, or its capture was interrupted or resumed. Nothing in the guest
 * depends on them: the frames carry the same news in their flags and metadata,
 * and the buffers keep arriving.
 */
void virtio_video_camera_event(struct virtio_video_device *vvd, u32 type,
			       u32 camera)
{
	switch (type) {
	case VIRTIO_VIDEO_EVENT_CAMERA_AVAILABLE:
	case VIRTIO_VIDEO_EVENT_CAMERA_UNAVAILABLE:
	case VIRTIO_VIDEO_EVENT_CAMERA_INTERRUPTED:
	case VIRTIO_VIDEO_EVENT_CAMERA_RESUMED:
		v4l2_dbg(1, vvd->debug, &vvd->v4l2_dev,
			 "camera %u: event %#x\n", camera, type);
		break;
	default:
		v4l2_warn(&vvd->v4l2_dev, "camera %u: unknown event %#x\n",
			  camera, type);
		break;
	}
}

/*
 * The userspace is frozen here, so no ioctl runs and the files' locks are not
 * needed; the camera's lock keeps its list of files still.
 */
int virtio_video_camera_suspend(struct virtio_video_device *vvd)
{
	unsigned int i;

	for (i = 0; i < vvd->num_cameras; i++) {
		struct virtio_video_camera *cam = &vvd->cameras[i];
		struct virtio_video_cam_file *file;

		mutex_lock(&cam->lock);
		list_for_each_entry(file, &cam->files, entry)
			virtio_video_cam_suspend_file(file);
		mutex_unlock(&cam->lock);
	}

	return 0;
}

/* The stream the resume asks the device about, to learn whether it was reset. */
static u32 cam_probe_stream(struct virtio_video_camera *cam)
{
	struct virtio_video_cam_file *file;
	u32 id = 0;

	mutex_lock(&cam->lock);
	if (cam->carrier_id)
		id = cam->carrier_id;
	else
		list_for_each_entry(file, &cam->files, entry)
			if (file->stream_id) {
				id = file->stream_id;
				break;
			}
	mutex_unlock(&cam->lock);

	return id;
}

int virtio_video_camera_resume(struct virtio_video_device *vvd)
{
	bool probed = false, reset = false;
	unsigned int i;

	for (i = 0; i < vvd->num_cameras; i++) {
		struct virtio_video_camera *cam = &vvd->cameras[i];
		struct virtio_video_cam_file *file;

		/*
		 * A reset takes every stream at once, so asking about one says
		 * it for all.
		 */
		if (!probed) {
			u32 id = cam_probe_stream(cam);

			if (id) {
				struct virtio_video_params params;

				probed = true;
				reset = virtio_video_cam_cmd_get_params(vvd, id,
									&params) ==
					-ENOENT;
				if (reset)
					v4l2_info(&vvd->v4l2_dev,
						  "the device was reset: restoring the streams\n");
			}
		}

		mutex_lock(&cam->lock);
		if (reset) {
			/*
			 * The device counts from zero again; the camera's
			 * sequences go on from the highest delivered.
			 */
			atomic_set(&cam->seq_offset, atomic_read(&cam->seq_next));
			list_for_each_entry(file, &cam->files, entry)
				virtio_video_cam_restore_file(file, true);
			if (virtio_video_cam_ctrls_reapply(cam))
				v4l2_err(&vvd->v4l2_dev,
					 "camera %u: cannot write the controls again\n",
					 cam->index);
		}
		list_for_each_entry(file, &cam->files, entry)
			virtio_video_cam_requeue_file(file);
		mutex_unlock(&cam->lock);
	}

	return 0;
}
