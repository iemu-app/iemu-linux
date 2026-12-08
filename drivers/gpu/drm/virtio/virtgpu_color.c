// SPDX-License-Identifier: GPL-2.0
/*
 * The colour of what the guest scans out.
 *
 * A Darwin UML host that offers VIRTIO_GPU_F_UML_COLOR (see virtgpu_uml.h)
 * can offer an EDID with wide-colour or HDR blocks, and takes a description
 * of the frames a scanout shows. Each connector then has the Colorspace and
 * HDR_OUTPUT_METADATA properties, the only ones a compositor sets for it,
 * and an atomic commit that changes either queues the description before its
 * own scanout update and flush. The host applies a description to every flush
 * that follows it on the control queue, so a commit that changes nothing
 * sends nothing.
 *
 * The host returns to the description of an sRGB SDR frame when its device is
 * reset, which is a new probe and starts with nothing sent. It keeps the
 * description through a suspend, as it keeps the requests it holds across
 * one, and the first commit after a resume sends one all the same, so that a
 * host that does not keep it is in step. A suspend is seen through the PM
 * notifier, which runs after the tasks thaw. It keeps the suspend and the
 * count of resumes in one word that a commit reads whole: a commit that
 * races the notifier sends a description without counting it as sent, and the
 * first commit after the notifier sends one again.
 */

#include <linux/atomic.h>
#include <linux/hdmi.h>
#include <linux/string.h>
#include <linux/suspend.h>

#include <drm/drm_atomic.h>
#include <drm/drm_connector.h>
#include <drm/drm_fourcc.h>
#include <drm/drm_print.h>

#include "virtgpu_drv.h"

/* DRM_MODE_COLORIMETRY_DEFAULT is always listed. */
#define VIRTIO_GPU_COLORSPACES \
	(BIT(DRM_MODE_COLORIMETRY_BT709_YCC) | \
	 BIT(DRM_MODE_COLORIMETRY_BT2020_RGB) | \
	 BIT(DRM_MODE_COLORIMETRY_DCI_P3_RGB_D65))

static const uint32_t virtio_gpu_10bit_formats[
	VIRTIO_GPU_COLOR_PLANE_FORMATS] = {
	DRM_FORMAT_XBGR2101010,
	DRM_FORMAT_ABGR2101010,
};

#define to_virtio_gpu_output_of_connector(x) \
	container_of(x, struct virtio_gpu_output, conn)

static int virtio_gpu_color_pm_event(struct notifier_block *nb,
				     unsigned long event, void *unused)
{
	struct virtio_gpu_device *vgdev =
		container_of(nb, struct virtio_gpu_device, color_pm_nb);
	int old, new;

	switch (event) {
	case PM_SUSPEND_PREPARE:
	case PM_HIBERNATION_PREPARE:
		atomic_or(VIRTIO_GPU_COLOR_PM_SUSPENDED, &vgdev->color_pm);
		break;
	case PM_POST_SUSPEND:
	case PM_POST_HIBERNATION:
		/*
		 * One store ends the suspend and counts the resume, so that a
		 * commit on another CPU reads either the state before the
		 * resume, which is suspended, or the whole state after it.
		 */
		old = atomic_read(&vgdev->color_pm);
		do {
			new = (old | VIRTIO_GPU_COLOR_PM_SUSPENDED) + 1;
		} while (!atomic_try_cmpxchg(&vgdev->color_pm, &old, new));
		break;
	}
	return NOTIFY_DONE;
}

static void
virtio_gpu_color_describe(const struct drm_connector_state *conn_state,
			  uint32_t scanout_id,
			  struct virtio_gpu_uml_set_scanout_description *body);

void virtio_gpu_color_init(struct virtio_gpu_device *vgdev)
{
	uint32_t i;

	if (!vgdev->has_uml_color)
		return;

	mutex_init(&vgdev->color_lock);
	for (i = 0; i < vgdev->num_scanouts; i++)
		virtio_gpu_color_describe(NULL, i,
					  &vgdev->outputs[i].color_wanted);
	atomic_set(&vgdev->color_pm, 0);
	vgdev->color_pm_nb.notifier_call = virtio_gpu_color_pm_event;
	register_pm_notifier(&vgdev->color_pm_nb);
}

void virtio_gpu_color_fini(struct virtio_gpu_device *vgdev)
{
	if (vgdev->has_uml_color)
		unregister_pm_notifier(&vgdev->color_pm_nb);
}

void virtio_gpu_color_connector_init(struct virtio_gpu_device *vgdev,
				     struct drm_connector *connector)
{
	if (!vgdev->has_uml_color)
		return;

	if (drm_mode_create_hdmi_colorspace_property(connector,
						     VIRTIO_GPU_COLORSPACES)) {
		DRM_ERROR("failed to create the Colorspace property\n");
		return;
	}
	drm_connector_attach_colorspace_property(connector);
	drm_connector_attach_hdr_output_metadata_property(connector);
	drm_info(connector->dev,
		 "[CONNECTOR:%d:%s] Colorspace and HDR_OUTPUT_METADATA attached, 10-bit scanout formats %s\n",
		 connector->base.id, connector->name,
		 vgdev->has_uml_scanout_10bit ? "offered" : "not offered");
}

/*
 * The description carries the static metadata of CTA-861-G type 1 only, with
 * the four EOTFs it names.
 */
int virtio_gpu_color_connector_check(struct drm_connector *connector,
				     struct drm_atomic_state *state)
{
	struct drm_connector_state *new_state =
		drm_atomic_get_new_connector_state(state, connector);
	const struct hdr_output_metadata *metadata;

	if (!new_state->hdr_output_metadata)
		return 0;

	metadata = new_state->hdr_output_metadata->data;
	if (metadata->metadata_type != HDMI_STATIC_METADATA_TYPE1 ||
	    metadata->hdmi_metadata_type1.metadata_type !=
		    HDMI_STATIC_METADATA_TYPE1 ||
	    metadata->hdmi_metadata_type1.eotf > HDMI_EOTF_BT_2100_HLG) {
		drm_dbg_atomic(connector->dev,
			       "[CONNECTOR:%d:%s] unsupported HDR metadata\n",
			       connector->base.id, connector->name);
		return -EINVAL;
	}
	return 0;
}

/* A connector state of NULL describes an sRGB SDR frame. */
static void
virtio_gpu_color_describe(const struct drm_connector_state *conn_state,
			  uint32_t scanout_id,
			  struct virtio_gpu_uml_set_scanout_description *body)
{
	memset(body, 0, sizeof(*body));
	body->hdr.type = cpu_to_le32(VIRTIO_GPU_CMD_UML_SET_SCANOUT_DESCRIPTION);
	body->version = cpu_to_le32(VIRTIO_GPU_UML_DESCRIPTION_VERSION);
	body->scanout_id = cpu_to_le32(scanout_id);
	if (!conn_state)
		return;
	body->colorimetry = cpu_to_le32(conn_state->colorspace);

	if (conn_state->hdr_output_metadata) {
		const struct hdr_output_metadata *in =
			conn_state->hdr_output_metadata->data;
		const struct hdr_metadata_infoframe *frame =
			&in->hdmi_metadata_type1;
		struct virtio_gpu_uml_hdr_metadata *out = &body->metadata;
		int i;

		body->flags = cpu_to_le32(VIRTIO_GPU_UML_DESCRIPTION_METADATA_PRESENT);
		out->metadata_type = cpu_to_le32(in->metadata_type);
		out->eotf = frame->eotf;
		out->static_metadata_type = frame->metadata_type;
		for (i = 0; i < 3; i++) {
			out->display_primaries[i][0] =
				cpu_to_le16(frame->display_primaries[i].x);
			out->display_primaries[i][1] =
				cpu_to_le16(frame->display_primaries[i].y);
		}
		out->white_point[0] = cpu_to_le16(frame->white_point.x);
		out->white_point[1] = cpu_to_le16(frame->white_point.y);
		out->max_display_mastering_luminance =
			cpu_to_le16(frame->max_display_mastering_luminance);
		out->min_display_mastering_luminance =
			cpu_to_le16(frame->min_display_mastering_luminance);
		out->max_cll = cpu_to_le16(frame->max_cll);
		out->max_fall = cpu_to_le16(frame->max_fall);
	}
}

/*
 * Called with color_lock held. The description is recorded as sent before the
 * command is queued: the host can answer it, and refuse it, as soon as the
 * queue shows it, and the reply that clears color_sent_valid must not be
 * overwritten by a store that comes after it.
 */
static void virtio_gpu_color_send(struct virtio_gpu_device *vgdev,
				  struct virtio_gpu_output *output)
{
	int pm = atomic_read(&vgdev->color_pm);
	bool suspended = pm & VIRTIO_GPU_COLOR_PM_SUSPENDED;

	if (!suspended && READ_ONCE(output->color_sent_valid) &&
	    output->color_sent_pm == pm &&
	    !memcmp(&output->color_wanted, &output->color_sent,
		    sizeof(output->color_sent)))
		return;

	output->color_sent = output->color_wanted;
	output->color_sent_pm = pm;
	WRITE_ONCE(output->color_sent_valid, !suspended);
	if (virtio_gpu_cmd_uml_set_scanout_description(vgdev, output,
						       &output->color_wanted)) {
		WRITE_ONCE(output->color_sent_valid, false);
		return;
	}
	virtio_gpu_notify(vgdev);
}

/*
 * Queues the description of every scanout this commit touches whose
 * description the host does not hold. Runs before the commit's plane updates.
 * A commit that has the scanout's connector sets the description from its
 * state; one that has only the CRTC finds the last one. Connectors serialize
 * their commits, so the last one is in step with the host.
 */
void virtio_gpu_color_commit(struct virtio_gpu_device *vgdev,
			     struct drm_atomic_state *state)
{
	struct drm_connector_state *conn_state;
	struct drm_crtc_state *crtc_state;
	struct drm_connector *connector;
	struct drm_crtc *crtc;
	unsigned long touched = 0;
	int i;

	if (!vgdev->has_uml_color)
		return;

	mutex_lock(&vgdev->color_lock);
	for_each_new_crtc_in_state(state, crtc, crtc_state, i)
		__set_bit(drm_crtc_to_virtio_gpu_output(crtc)->index, &touched);
	for_each_new_connector_in_state(state, connector, conn_state, i) {
		struct virtio_gpu_output *output =
			to_virtio_gpu_output_of_connector(connector);

		virtio_gpu_color_describe(conn_state, output->index,
					  &output->color_wanted);
		__set_bit(output->index, &touched);
	}

	for_each_set_bit(i, &touched, vgdev->num_scanouts)
		virtio_gpu_color_send(vgdev, &vgdev->outputs[i]);
	mutex_unlock(&vgdev->color_lock);
}

/* A refused description leaves the host with the one before it. */
void virtio_gpu_color_description_reply(struct virtio_gpu_device *vgdev,
					struct virtio_gpu_vbuffer *vbuf)
{
	struct virtio_gpu_output *output = vbuf->resp_cb_data;
	struct virtio_gpu_ctrl_hdr *resp =
		(struct virtio_gpu_ctrl_hdr *)vbuf->resp_buf;

	if (le32_to_cpu(resp->type) >= VIRTIO_GPU_RESP_ERR_UNSPEC)
		WRITE_ONCE(output->color_sent_valid, false);
}

bool virtio_gpu_color_is_scanout_format(struct virtio_gpu_device *vgdev,
					uint32_t drm_fourcc)
{
	unsigned int i;

	if (!vgdev->has_uml_scanout_10bit)
		return false;
	for (i = 0; i < ARRAY_SIZE(virtio_gpu_10bit_formats); i++)
		if (virtio_gpu_10bit_formats[i] == drm_fourcc)
			return true;
	return false;
}

/* Gives the code of a 10-bit format, or returns false for any other. */
bool virtio_gpu_color_translate_format(uint32_t drm_fourcc, uint32_t *format)
{
	switch (drm_fourcc) {
	case DRM_FORMAT_XBGR2101010:
		*format = VIRTIO_GPU_UML_FORMAT_R10G10B10X2_UNORM;
		return true;
	case DRM_FORMAT_ABGR2101010:
		*format = VIRTIO_GPU_UML_FORMAT_R10G10B10A2_UNORM;
		return true;
	default:
		return false;
	}
}

/*
 * Appends the 10-bit formats the host takes to a primary plane's list, which
 * has room for VIRTIO_GPU_COLOR_PLANE_FORMATS more. Returns the new count.
 */
unsigned int virtio_gpu_color_add_plane_formats(struct virtio_gpu_device *vgdev,
						uint32_t *formats,
						unsigned int count)
{
	if (!vgdev->has_uml_scanout_10bit)
		return count;

	memcpy(formats + count, virtio_gpu_10bit_formats,
	       sizeof(virtio_gpu_10bit_formats));
	return count + ARRAY_SIZE(virtio_gpu_10bit_formats);
}
