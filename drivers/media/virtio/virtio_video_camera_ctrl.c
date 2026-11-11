// SPDX-License-Identifier: GPL-2.0+
/*
 * The Virtio camera's V4L2 controls.
 *
 * The device lists the controls of each camera with their type, range, step,
 * default, menu skip mask and flags, and the driver registers that list as the
 * device describes it, for every file of the camera's two nodes: one control
 * handler per camera. A control this kernel has no name or menu for is left
 * out, so a newer device never makes an older driver refuse to probe. A menu's
 * skipped values fail with EINVAL and an integer is clamped to its range by the
 * framework, as the device would have it.
 *
 * The device takes a camera's controls through a stream of the camera, and
 * applies them asynchronously, not per request. A file need not have a stream
 * (a torch needs none), so the controls travel on a stream of their own, the
 * control carrier, which the driver creates on first use. Two controls come
 * from the driver and not from the device: the read-only privacy control, set
 * when the session starts blocked, and the camera's description.
 *
 * A device reset takes the values the device held. The driver remembers in
 * which order the guest wrote each control and writes them again, in that
 * order, after a reset; it does not write the controls the guest never did
 * (focus, for one, moves the lens only once it was written).
 */
#include "virtio_video_camera.h"

/* More controls than this are not a camera's. */
#define VIRTIO_VIDEO_CAM_MAX_CTRLS 256
/* The most a compound control carries, in bytes. */
#define VIRTIO_VIDEO_CAM_MAX_COMPOUND 64

static const char * const cam_still_flash_menu[] = {
	"Off", "Automatic", "On", NULL,
};

static const char * const cam_rotate_menu[] = {
	"None", "90 Degrees", "180 Degrees", "270 Degrees", "Automatic", NULL,
};

static const char * const cam_test_pattern_menu[] = {
	"Disabled", "Test Pattern", NULL,
};

struct cam_private_ctrl {
	u32 id;
	const char *name;
	const char * const *menu;
};

static const struct cam_private_ctrl cam_private_ctrls[] = {
	{ VIRTIO_VIDEO_CAMERA_CID_EXPOSURE_NS, "Exposure Time, Nanoseconds" },
	{ VIRTIO_VIDEO_CAMERA_CID_ISO, "ISO Sensitivity, Device" },
	{ VIRTIO_VIDEO_CAMERA_CID_WB_GAIN_RED, "White Balance Gain, Red" },
	{ VIRTIO_VIDEO_CAMERA_CID_WB_GAIN_GREEN, "White Balance Gain, Green" },
	{ VIRTIO_VIDEO_CAMERA_CID_WB_GAIN_BLUE, "White Balance Gain, Blue" },
	{ VIRTIO_VIDEO_CAMERA_CID_ZOOM_Q16, "Zoom Ratio, Q16" },
	{ VIRTIO_VIDEO_CAMERA_CID_AE_REGION, "Auto Exposure Region" },
	{ VIRTIO_VIDEO_CAMERA_CID_AF_REGION, "Auto Focus Region" },
	{ VIRTIO_VIDEO_CAMERA_CID_STILL_FLASH, "Still Flash",
	  cam_still_flash_menu },
	{ VIRTIO_VIDEO_CAMERA_CID_ROTATE_AND_CROP, "Rotate and Crop",
	  cam_rotate_menu },
	{ VIRTIO_VIDEO_CAMERA_CID_DESCRIPTION, "Camera Description" },
};

static const struct cam_private_ctrl *cam_private(u32 id)
{
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(cam_private_ctrls); i++)
		if (cam_private_ctrls[i].id == id)
			return &cam_private_ctrls[i];

	return NULL;
}

static const char *cam_ctrl_name(u32 id)
{
	const struct cam_private_ctrl *p = cam_private(id);

	return p ? p->name : v4l2_ctrl_get_name(id);
}

/* The menu's names, or NULL if this kernel has none for the control. */
static const char * const *cam_ctrl_menu(u32 id, unsigned int *items)
{
	const struct cam_private_ctrl *p = cam_private(id);
	const char * const *menu;

	if (p)
		menu = p->menu;
	else if (id == V4L2_CID_TEST_PATTERN)
		menu = cam_test_pattern_menu;
	else
		menu = v4l2_ctrl_get_menu(id);
	if (!menu)
		return NULL;

	for (*items = 0; menu[*items]; (*items)++)
		;

	return menu;
}

/* Whether the device's description of a control can be registered. */
static bool cam_ctrl_usable(const struct video_v4l2_control *c)
{
	unsigned int items;

	if (!cam_ctrl_name(c->id))
		return false;

	/* The driver reads a volatile control as a number, never a compound. */
	if (c->type == V4L2_CTRL_TYPE_U32 &&
	    (c->flags & VIRTIO_VIDEO_V4L2_CTRL_F_VOLATILE))
		return false;

	switch (c->type) {
	case V4L2_CTRL_TYPE_INTEGER:
		/* The framework keeps an integer control in 32 bits. */
		return c->minimum <= c->maximum && c->maximum >= S32_MIN &&
		       c->minimum <= S32_MAX &&
		       c->default_value >= c->minimum &&
		       c->default_value <= c->maximum;
	case V4L2_CTRL_TYPE_INTEGER64:
		return c->minimum <= c->maximum &&
		       c->default_value >= c->minimum &&
		       c->default_value <= c->maximum;
	case V4L2_CTRL_TYPE_BOOLEAN:
		return c->default_value == 0 || c->default_value == 1;
	case V4L2_CTRL_TYPE_BUTTON:
		return true;
	case V4L2_CTRL_TYPE_BITMASK:
		return !c->step && !c->minimum && c->maximum > 0 &&
		       c->maximum <= U32_MAX &&
		       !(c->default_value & ~c->maximum);
	case V4L2_CTRL_TYPE_MENU:
		if (!cam_ctrl_menu(c->id, &items) || c->minimum != 0 ||
		    c->maximum < 0 || c->maximum >= items ||
		    c->maximum >= BITS_PER_LONG_LONG ||
		    c->default_value < 0 || c->default_value > c->maximum ||
		    (c->menu_skip_mask & BIT_ULL(c->default_value)))
			return false;
		return true;
	case V4L2_CTRL_TYPE_U32:
		return c->elem_size && !(c->elem_size % 4) &&
		       c->elem_size <= VIRTIO_VIDEO_CAM_MAX_COMPOUND;
	default:
		return false;
	}
}

/* ------------------------------------------------------------------------ */
/* The control carrier                                                      */
/* ------------------------------------------------------------------------ */

static int cam_carrier_create(struct virtio_video_camera *cam, u32 id)
{
	return virtio_video_cam_cmd_stream_create(cam->vvd, id, cam->index,
						  VIRTIO_VIDEO_CAMERA_STREAM_META,
						  "controls");
}

/* The stream the camera's control commands travel on. */
int virtio_video_cam_carrier(struct virtio_video_camera *cam, u32 *stream_id)
{
	struct virtio_video_device *vvd = cam->vvd;
	uint32_t id;
	int ret = 0;

	mutex_lock(&cam->carrier_lock);
	if (!cam->carrier_id) {
		virtio_video_stream_id_get(vvd, cam, &id);
		if ((int)id <= 0) {
			ret = -ENOMEM;
		} else {
			ret = cam_carrier_create(cam, id);
			if (ret)
				virtio_video_stream_id_put(vvd, id);
			else
				cam->carrier_id = id;
		}
	}
	*stream_id = cam->carrier_id;
	mutex_unlock(&cam->carrier_lock);

	return ret;
}

/* The device was reset and forgot the carrier: make it again. */
static int cam_carrier_restore(struct virtio_video_camera *cam)
{
	int ret = 0;

	mutex_lock(&cam->carrier_lock);
	if (cam->carrier_id)
		ret = cam_carrier_create(cam, cam->carrier_id);
	mutex_unlock(&cam->carrier_lock);

	return ret;
}

/* ------------------------------------------------------------------------ */
/* Values                                                                   */
/* ------------------------------------------------------------------------ */

/* Writes one control to the device, from the handler's new value. */
static int cam_write_ctrl(struct virtio_video_camera *cam,
			  struct v4l2_ctrl *ctrl, bool current_value)
{
	union v4l2_ctrl_ptr ptr = current_value ? ctrl->p_cur : ctrl->p_new;
	__le32 words[VIRTIO_VIDEO_CAM_MAX_COMPOUND / 4];
	u32 stream_id;
	int64_t value;
	int ret;

	ret = virtio_video_cam_carrier(cam, &stream_id);
	if (ret)
		return ret;

	if (ctrl->type == V4L2_CTRL_TYPE_U32) {
		unsigned int i, n = ctrl->elems;

		if (n > ARRAY_SIZE(words))
			return -EINVAL;
		for (i = 0; i < n; i++)
			words[i] = cpu_to_le32(ptr.p_u32[i]);
		return virtio_video_cmd_set_v4l2_control(cam->vvd, stream_id,
							 ctrl->id, 0, words,
							 n * sizeof(__le32));
	}

	if (ctrl->type == V4L2_CTRL_TYPE_BUTTON)
		value = 1;
	else if (ctrl->type == V4L2_CTRL_TYPE_INTEGER64)
		value = *ptr.p_s64;
	else
		value = *ptr.p_s32;

	return virtio_video_cmd_set_v4l2_control(cam->vvd, stream_id, ctrl->id,
						 value, NULL, 0);
}

static int cam_s_ctrl(struct v4l2_ctrl *ctrl)
{
	struct virtio_video_camera *cam =
		container_of(ctrl->handler, struct virtio_video_camera, hdl);
	struct virtio_video_cam_ctrl *cc = ctrl->priv;
	int ret;

	ret = cam_write_ctrl(cam, ctrl, false);
	if (ret)
		return ret;

	/* A button has no value to put back after a reset. */
	if (ctrl->type != V4L2_CTRL_TYPE_BUTTON)
		cc->written = ++cam->writes;

	return 0;
}

static int cam_g_volatile_ctrl(struct v4l2_ctrl *ctrl)
{
	struct virtio_video_camera *cam =
		container_of(ctrl->handler, struct virtio_video_camera, hdl);
	u32 stream_id;
	int64_t value = 0;
	int ret;

	ret = virtio_video_cam_carrier(cam, &stream_id);
	if (ret)
		return ret;

	ret = virtio_video_cmd_get_v4l2_control(cam->vvd, stream_id, ctrl->id,
						&value, NULL, 0);
	if (ret)
		return ret;

	value = clamp_t(s64, value, ctrl->minimum, ctrl->maximum);
	/* A 64-bit control keeps its value in the data area, not in val. */
	if (ctrl->type == V4L2_CTRL_TYPE_INTEGER64)
		*ctrl->p_new.p_s64 = value;
	else
		*ctrl->p_new.p_s32 = value;

	return 0;
}

static const struct v4l2_ctrl_ops cam_ctrl_ops = {
	.s_ctrl = cam_s_ctrl,
	.g_volatile_ctrl = cam_g_volatile_ctrl,
};

/*
 * Writes the controls the guest wrote to a device that was reset, in the order
 * it wrote them. Under the handler's lock, so no write passes it.
 */
int virtio_video_cam_ctrls_reapply(struct virtio_video_camera *cam)
{
	u64 done = 0;
	int ret = 0;

	ret = cam_carrier_restore(cam);
	if (ret)
		return ret;

	mutex_lock(cam->hdl.lock);
	for (;;) {
		struct virtio_video_cam_ctrl *next = NULL;
		unsigned int i;

		for (i = 0; i < cam->num_ctrls; i++) {
			struct virtio_video_cam_ctrl *cc = &cam->ctrls[i];

			if (cc->written > done &&
			    (!next || cc->written < next->written))
				next = cc;
		}
		if (!next)
			break;
		done = next->written;
		ret = cam_write_ctrl(cam, next->ctrl, true);
		if (ret)
			break;
	}
	mutex_unlock(cam->hdl.lock);

	return ret;
}

/* ------------------------------------------------------------------------ */
/* Registration                                                             */
/* ------------------------------------------------------------------------ */

static void cam_register_ctrl(struct virtio_video_camera *cam,
			      struct virtio_video_cam_ctrl *cc)
{
	const struct video_v4l2_control *c = &cc->desc;
	struct v4l2_ctrl_config cfg = {
		.ops = &cam_ctrl_ops,
		.id = c->id,
		.name = cam_ctrl_name(c->id),
		.type = c->type,
		.min = c->minimum,
		.max = c->maximum,
		.step = c->step ? c->step : 1,
		.def = c->default_value,
	};
	enum v4l2_ctrl_type fill_type;
	unsigned int items;
	const char *name;
	s64 min, max, def;
	u64 step;
	u32 flags;

	v4l2_ctrl_fill(c->id, &name, &fill_type, &min, &max, &step, &def,
		       &flags);
	cfg.flags = flags;
	if (c->flags & VIRTIO_VIDEO_V4L2_CTRL_F_READ_ONLY)
		cfg.flags |= V4L2_CTRL_FLAG_READ_ONLY;
	if (c->flags & VIRTIO_VIDEO_V4L2_CTRL_F_VOLATILE)
		cfg.flags |= V4L2_CTRL_FLAG_VOLATILE;

	switch (c->type) {
	case V4L2_CTRL_TYPE_INTEGER:
		cfg.min = max_t(s64, c->minimum, S32_MIN);
		cfg.max = min_t(s64, c->maximum, S32_MAX);
		cfg.def = clamp_t(s64, c->default_value, cfg.min, cfg.max);
		break;
	case V4L2_CTRL_TYPE_BOOLEAN:
		cfg.min = 0;
		cfg.max = 1;
		cfg.step = 1;
		break;
	case V4L2_CTRL_TYPE_BUTTON:
		cfg.min = cfg.max = cfg.def = 0;
		cfg.step = 0;
		break;
	case V4L2_CTRL_TYPE_BITMASK:
		cfg.min = 0;
		cfg.step = 0;
		break;
	case V4L2_CTRL_TYPE_MENU:
		cfg.qmenu = cam_ctrl_menu(c->id, &items);
		cfg.step = 0;
		cfg.menu_skip_mask = c->menu_skip_mask;
		break;
	case V4L2_CTRL_TYPE_U32:
		cfg.dims[0] = c->elem_size / 4;
		cfg.min = 0;
		cfg.max = U32_MAX;
		cfg.step = 1;
		cfg.def = 0;
		break;
	default:
		break;
	}

	cc->ctrl = v4l2_ctrl_new_custom(&cam->hdl, &cfg, cc);
}

/* The two controls the driver answers itself. */
static void cam_register_own_ctrls(struct virtio_video_camera *cam)
{
	struct v4l2_ctrl_config privacy = {
		.id = V4L2_CID_PRIVACY,
		.name = "Privacy",
		.type = V4L2_CTRL_TYPE_BOOLEAN,
		.min = 0,
		.max = 1,
		.step = 1,
		.def = cam->blocked,
		.flags = V4L2_CTRL_FLAG_READ_ONLY,
	};
	struct v4l2_ctrl_config description = {
		.id = VIRTIO_VIDEO_CAMERA_CID_DESCRIPTION,
		.name = cam_ctrl_name(VIRTIO_VIDEO_CAMERA_CID_DESCRIPTION),
		.type = V4L2_CTRL_TYPE_U8,
		.min = 0,
		.max = 255,
		.step = 1,
		.dims = { sizeof(cam->desc_raw) },
		.flags = V4L2_CTRL_FLAG_READ_ONLY,
	};
	struct v4l2_ctrl *ctrl;

	v4l2_ctrl_new_custom(&cam->hdl, &privacy, NULL);

	ctrl = v4l2_ctrl_new_custom(&cam->hdl, &description, NULL);
	if (ctrl) {
		memcpy(ctrl->p_cur.p_u8, cam->desc_raw, sizeof(cam->desc_raw));
		memcpy(ctrl->p_new.p_u8, cam->desc_raw, sizeof(cam->desc_raw));
	}
}

/*
 * Fetches the camera's control list, a page of descriptors at a time, and
 * keeps the ones this kernel can register.
 */
static int cam_query_ctrls(struct virtio_video_camera *cam)
{
	struct virtio_video_device *vvd = cam->vvd;
	struct virtio_video_query_v4l2_controls_resp *resp;
	size_t size = vvd->max_resp_len;
	u32 start = 0, total = 0;
	int ret = 0;

	if (size < sizeof(*resp) + sizeof(struct virtio_video_v4l2_control_desc))
		return -EINVAL;

	resp = kzalloc(size, GFP_KERNEL);
	if (!resp)
		return -ENOMEM;

	for (;;) {
		const struct virtio_video_v4l2_control_desc *descs = (void *)(resp + 1);
		u32 num, next, i;
		size_t len;

		ret = virtio_video_cam_cmd_query_controls(vvd, cam->index,
							  start, resp, size,
							  &len);
		if (ret)
			break;

		num = le32_to_cpu(resp->num_descs);
		if (num > (len - sizeof(*resp)) / sizeof(*descs)) {
			ret = -EIO;
			break;
		}
		total += num;
		if (total > VIRTIO_VIDEO_CAM_MAX_CTRLS) {
			ret = -EIO;
			break;
		}

		for (i = 0; i < num; i++) {
			struct virtio_video_cam_ctrl *ctrls, *cc;
			struct video_v4l2_control c = {};

			c.id = le32_to_cpu(descs[i].id);
			c.type = le32_to_cpu(descs[i].type);
			c.minimum = le64_to_cpu(descs[i].minimum);
			c.maximum = le64_to_cpu(descs[i].maximum);
			c.step = le64_to_cpu(descs[i].step);
			c.default_value = le64_to_cpu(descs[i].default_value);
			c.menu_skip_mask = le64_to_cpu(descs[i].menu_skip_mask);
			c.flags = le32_to_cpu(descs[i].flags);
			c.elem_size = le32_to_cpu(descs[i].elem_size);

			/* The driver answers these two, whatever the device says. */
			if (c.id == V4L2_CID_PRIVACY ||
			    c.id == VIRTIO_VIDEO_CAMERA_CID_DESCRIPTION)
				continue;
			if (!cam_ctrl_usable(&c)) {
				v4l2_dbg(1, vvd->debug, &vvd->v4l2_dev,
					 "camera %u: control %#x (type %u) is not one this kernel can register\n",
					 cam->index, c.id, c.type);
				continue;
			}

			ctrls = krealloc_array(cam->ctrls, cam->num_ctrls + 1,
					       sizeof(*ctrls), GFP_KERNEL);
			if (!ctrls) {
				ret = -ENOMEM;
				goto out;
			}
			cam->ctrls = ctrls;
			cc = &ctrls[cam->num_ctrls++];
			memset(cc, 0, sizeof(*cc));
			cc->desc = c;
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

int virtio_video_cam_ctrls_init(struct virtio_video_camera *cam)
{
	unsigned int i;
	int ret;

	ret = cam_query_ctrls(cam);
	if (ret)
		goto err;

	ret = v4l2_ctrl_handler_init(&cam->hdl, cam->num_ctrls + 2);
	if (ret)
		goto err;

	cam_register_own_ctrls(cam);
	for (i = 0; i < cam->num_ctrls && !cam->hdl.error; i++)
		cam_register_ctrl(cam, &cam->ctrls[i]);

	ret = cam->hdl.error;
	if (ret) {
		v4l2_ctrl_handler_free(&cam->hdl);
		goto err;
	}

	return 0;
err:
	kfree(cam->ctrls);
	cam->ctrls = NULL;
	cam->num_ctrls = 0;

	return ret;
}

void virtio_video_cam_ctrls_free(struct virtio_video_camera *cam)
{
	v4l2_ctrl_handler_free(&cam->hdl);
	kfree(cam->ctrls);
	cam->ctrls = NULL;
	cam->num_ctrls = 0;
}
