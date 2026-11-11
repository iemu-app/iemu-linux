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
#include <linux/module.h>
#include <linux/dma-map-ops.h>

#include "virtio_video.h"
#include "virtio_video_camera.h"

static unsigned int debug;
module_param(debug, uint, 0644);

static unsigned int use_dma_mem;
module_param(use_dma_mem, uint, 0644);
MODULE_PARM_DESC(use_dma_mem, "Try to allocate buffers from the DMA zone");

static int vid_nr_dec = -1;
module_param(vid_nr_dec, int, 0644);
MODULE_PARM_DESC(vid_nr_dec, "videoN start number of a decoder, -1 is autodetect");

static int vid_nr_enc = -1;
module_param(vid_nr_enc, int, 0644);
MODULE_PARM_DESC(vid_nr_enc, "videoN start number of an encoder, -1 is autodetect");

/*
 * Stop the queues, answer every pending command as failed, and flush the
 * event work, which may itself have been waiting for one of them.
 */
static void virtio_video_stop(struct virtio_video_device *vvd)
{
	virtio_video_stop_queues(vvd);
	virtio_video_cancel_cmds(vvd);
	cancel_work_sync(&vvd->eventq.work);
}

static void virtio_video_release(struct video_device *video_dev)
{
	struct virtio_video_device *vvd = to_virtio_vd(video_dev);

	virtio_video_device_free(vvd);
	virtio_video_free_vbufs(vvd);
	v4l2_device_unregister(&vvd->v4l2_dev);
	idr_destroy(&vvd->resource_idr);
	idr_destroy(&vvd->stream_idr);
	mutex_destroy(&vvd->eventq.lock);
	mutex_destroy(&vvd->video_dev_mutex);
	kfree(vvd);
}

static int virtio_video_probe(struct virtio_device *vdev)
{
	int ret;
	struct virtio_video_device *vvd;
	struct virtqueue *vqs[2];
	struct device *dev = &vdev->dev;
	struct device *pdev = dev->parent;

	static const char * const names[] = { "commandq", "eventq" };
	static vq_callback_t *callbacks[] = {
		virtio_video_cmd_cb,
		virtio_video_event_cb
	};

	if (!virtio_has_feature(vdev, VIRTIO_VIDEO_F_RESOURCE_GUEST_PAGES)) {
		dev_err(dev, "device must support guest allocated buffers\n");
		return -ENODEV;
	}

	/*
	 * An encoder is described by its V4L2 controls and stream information,
	 * which only a device that offers them can answer.
	 */
	if ((vdev->id.device == VIRTIO_ID_VIDEO_ENCODER ||
	     vdev->id.device == VIRTIO_ID_VIDEO_CAMERA) &&
	    !virtio_has_feature(vdev, VIRTIO_VIDEO_F_V4L2_CONTROLS)) {
		dev_err(dev, "an encoder and a camera must support V4L2 controls\n");
		return -ENODEV;
	}

	/* A camera's buffers are pages the device reads and writes in place. */
	if (vdev->id.device == VIRTIO_ID_VIDEO_CAMERA &&
	    !virtio_has_feature(vdev, VIRTIO_VIDEO_F_RESOURCE_NON_CONTIG)) {
		dev_err(dev, "a camera must support non-contiguous buffers\n");
		return -ENODEV;
	}

	/*
	 * Open files outlive a removal, so the video device's last reference
	 * frees this, not the driver core's devres.
	 */
	vvd = kzalloc(sizeof(*vvd), GFP_KERNEL);
	if (!vvd)
		return -ENOMEM;

	vvd->encoder = vdev->id.device == VIRTIO_ID_VIDEO_ENCODER;
	vvd->camera = vdev->id.device == VIRTIO_ID_VIDEO_CAMERA;
	vvd->vid_dev_nr = vvd->encoder ? vid_nr_enc : vid_nr_dec;
	kref_init(&vvd->ref);
	vvd->vdev = vdev;
	vvd->debug = debug;
	vvd->use_dma_mem = use_dma_mem;
	vdev->priv = vvd;
	mutex_init(&vvd->video_dev_mutex);
	vvd->video_dev.lock = &vvd->video_dev_mutex;

	spin_lock_init(&vvd->resource_idr_lock);
	idr_init(&vvd->resource_idr);
	spin_lock_init(&vvd->stream_idr_lock);
	idr_init(&vvd->stream_idr);

	init_waitqueue_head(&vvd->wq);

	if (virtio_has_feature(vdev, VIRTIO_VIDEO_F_RESOURCE_NON_CONTIG))
		vvd->supp_non_contig = true;

	virtio_video_blob_init_memops();

	if (virtio_has_feature(vdev, VIRTIO_VIDEO_F_RESOURCE_SHM_REGION))
		vvd->supp_shm_region = true;

	vvd->has_iommu = !virtio_has_dma_quirk(vdev);

	if (!get_dma_ops(dev))
		set_dma_ops(dev, get_dma_ops(pdev));

	/*
	 * Set it to coherent_dma_mask by default if the architecture
	 * code has not set it.
	 */
	if (!dev->dma_mask)
		dev->dma_mask = &dev->coherent_dma_mask;

	ret = dma_set_mask_and_coherent(dev, DMA_BIT_MASK(64));
	if (ret)
		goto err_v4l2_reg;

	ret = v4l2_device_register(dev, &vvd->v4l2_dev);
	if (ret)
		goto err_v4l2_reg;

	spin_lock_init(&vvd->commandq.qlock);
	init_waitqueue_head(&vvd->commandq.reclaim_queue);

	mutex_init(&vvd->eventq.lock);
	INIT_WORK(&vvd->eventq.work, virtio_video_process_events);

	INIT_LIST_HEAD(&vvd->pending_vbuf_list);

	struct virtqueue_info vq_info[] = {
		{ .name = names[0], .callback = callbacks[0] },
		{ .name = names[1], .callback = callbacks[1] },
	};
	ret = virtio_find_vqs(vdev, 2, vqs, vq_info, NULL);
	if (ret) {
		v4l2_err(&vvd->v4l2_dev, "failed to find virt queues\n");
		goto err_vqs;
	}

	vvd->commandq.vq = vqs[0];
	vvd->eventq.vq = vqs[1];

	ret = virtio_video_alloc_vbufs(vvd);
	if (ret) {
		v4l2_err(&vvd->v4l2_dev, "failed to alloc vbufs\n");
		goto err_vbufs;
	}

	virtio_cread(vdev, struct virtio_video_config, max_caps_length,
		     &vvd->max_caps_len);
	if (!vvd->max_caps_len) {
		v4l2_err(&vvd->v4l2_dev, "max_caps_len is zero\n");
		ret = -EINVAL;
		goto err_config;
	}

	virtio_cread(vdev, struct virtio_video_config, max_resp_length,
		     &vvd->max_resp_len);
	if (!vvd->max_resp_len) {
		v4l2_err(&vvd->v4l2_dev, "max_resp_len is zero\n");
		ret = -EINVAL;
		goto err_config;
	}

	ret = virtio_video_alloc_events(vvd);
	if (ret)
		goto err_events;

	virtio_device_ready(vdev);
	vvd->commandq.ready = true;
	vvd->eventq.ready = true;

	if (vvd->camera) {
		ret = virtio_video_camera_init(vvd);
		if (ret) {
			v4l2_err(&vvd->v4l2_dev,
				 "failed to init the virtio camera\n");
			goto err_camera;
		}

		return 0;
	}

	ret = virtio_video_device_init(vvd);
	if (ret) {
		v4l2_err(&vvd->v4l2_dev,
			 "failed to init virtio video\n");
		goto err_init;
	}

	/* Registered: from now on its last reference frees the device. */
	vvd->video_dev.release = virtio_video_release;

	return 0;

err_camera:
	/* The nodes it registered, if any, hold the device until they close. */
	virtio_video_camera_deinit(vvd);
	virtio_video_stop(vvd);
	virtio_video_camera_put(vvd);
	return ret;

err_init:
err_events:
err_config:
	virtio_video_stop(vvd);
	virtio_video_free_vbufs(vvd);
	goto err_vqs;
err_vbufs:
	virtio_reset_device(vdev);
	vdev->config->del_vqs(vdev);
err_vqs:
	v4l2_device_unregister(&vvd->v4l2_dev);
err_v4l2_reg:
	mutex_destroy(&vvd->video_dev_mutex);
	kfree(vvd);

	return ret;
}

/*
 * UML removes its devices from an exitcall while other CPUs still run tasks,
 * and a mconsole halt or reboot, an unbind or a lost vhost-user backend does
 * so without device_shutdown() first. Files may be open and commands in
 * flight. Unregistering stops new opens and ioctls; the device is reset and
 * its queues deleted before any buffer it held is returned, every pending
 * command is then answered as failed, and the event work is flushed. The
 * video device's last reference, perhaps a later close, frees the rest.
 */
static void virtio_video_remove(struct virtio_device *vdev)
{
	struct virtio_video_device *vvd = vdev->priv;
	struct device *video = &vvd->video_dev.dev;

	if (vvd->camera) {
		/* The driver's reference outlives the stop, the nodes' the files. */
		virtio_video_camera_deinit(vvd);
		virtio_video_stop(vvd);
		virtio_video_camera_put(vvd);
		return;
	}

	get_device(video);
	virtio_video_device_deinit(vvd);
	virtio_video_stop(vvd);
	put_device(video);
}

/*
 * A system suspend stops the camera's streams that hold buffers, so the device
 * is not reset for holding a request; the resume makes good what a reset took
 * all the same. The codecs keep their requests across a suspend at the
 * transport and need nothing here.
 */
static int virtio_video_suspend(struct device *dev)
{
	struct virtio_device *vdev = dev_to_virtio(dev);
	struct virtio_video_device *vvd = vdev->priv;

	return vvd->camera ? virtio_video_camera_suspend(vvd) : 0;
}

static int virtio_video_resume(struct device *dev)
{
	struct virtio_device *vdev = dev_to_virtio(dev);
	struct virtio_video_device *vvd = vdev->priv;

	return vvd->camera ? virtio_video_camera_resume(vvd) : 0;
}

static DEFINE_SIMPLE_DEV_PM_OPS(virtio_video_pm_ops, virtio_video_suspend,
				virtio_video_resume);

static struct virtio_device_id id_table[] = {
	{ VIRTIO_ID_VIDEO_ENCODER, VIRTIO_DEV_ANY_ID },
	{ VIRTIO_ID_VIDEO_DECODER, VIRTIO_DEV_ANY_ID },
	{ VIRTIO_ID_VIDEO_CAMERA, VIRTIO_DEV_ANY_ID },
	{ 0 },
};

static unsigned int features[] = {
	VIRTIO_VIDEO_F_RESOURCE_GUEST_PAGES,
	VIRTIO_VIDEO_F_RESOURCE_NON_CONTIG,
	VIRTIO_VIDEO_F_RESOURCE_SHM_REGION,
	VIRTIO_VIDEO_F_V4L2_CONTROLS,
};

static struct virtio_driver virtio_video_driver = {
	.feature_table = features,
	.feature_table_size = ARRAY_SIZE(features),
	.driver.name = DRIVER_NAME,
	.driver.owner = THIS_MODULE,
	.driver.pm = pm_sleep_ptr(&virtio_video_pm_ops),
	.id_table = id_table,
	.probe = virtio_video_probe,
	.remove = virtio_video_remove,
};

module_virtio_driver(virtio_video_driver);

MODULE_DEVICE_TABLE(virtio, id_table);
MODULE_DESCRIPTION("virtio video driver");
MODULE_AUTHOR("Dmitry Sepp <dmitry.sepp@opensynergy.com>");
MODULE_AUTHOR("Kiran Pawar <kiran.pawar@opensynergy.com>");
MODULE_AUTHOR("Nikolay Martyanov <nikolay.martyanov@opensynergy.com>");
MODULE_AUTHOR("Samiullah Khawaja <samiullah.khawaja@opensynergy.com>");

MODULE_LICENSE("GPL");
