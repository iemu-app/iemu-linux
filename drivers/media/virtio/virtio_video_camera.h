/* SPDX-License-Identifier: GPL-2.0+ */
/*
 * The Virtio camera: a capture node and a metadata node for each camera of the
 * host, both on the stream and buffer machinery of the codecs.
 *
 * Locking, outermost first:
 *   file->lock       one open file's ioctls and its vb2 queue (q->lock).
 *   camera->lock     the camera's list of open files; suspend and resume.
 *   camera->hdl      the control handler's lock, shared by the camera's files.
 *   camera->carrier_lock   the control carrier stream.
 * The command queue's lock is innermost: a response callback runs under it
 * with interrupts off, so it only completes vb2 buffers and never sends a
 * command.
 */
#ifndef _VIRTIO_VIDEO_CAMERA_H
#define _VIRTIO_VIDEO_CAMERA_H

#include <linux/kref.h>
#include <linux/mutex.h>
#include <linux/spinlock.h>
#include <linux/wait.h>
#include <media/v4l2-ctrls.h>
#include <media/v4l2-fh.h>
#include <media/videobuf2-v4l2.h>

#include "virtio_video.h"

/*
 * The first V4L2 minor of a camera node. The codec nodes stay below it: the
 * Android codec2 V4L2 device scans only /dev/video0 to 9, and ten camera nodes
 * must not push the decoder and the encoder out of that window.
 */
#define VIRTIO_VIDEO_CAMERA_FIRST_NODE 10

/* The metadata format: the device's struct virtio_video_camera_meta. */
#define V4L2_META_FMT_VIRTIO_CAMERA v4l2_fourcc('V', 'C', 'A', 'M')

/* The bytes the device reserves in a JPEG still for the Exif segment. */
#define VIRTIO_VIDEO_CAMERA_EXIF_GAP 65000

/*
 * The most a plane may hold: the device refuses a resource larger than this
 * (darwin/device/video/guest_buffers.cpp), so a stream that reports more is
 * one it cannot serve.
 */
#define VIRTIO_VIDEO_CAMERA_MAX_PLANE_SIZE (128U << 20)

/*
 * The buffers of every kind (frames, stills and metadata) and of every camera
 * that the device may hold at once. Each takes two descriptors of the command
 * queue's 256, and a client that queues without end, as several metadata
 * files can, would leave no room for a command, whose wait for room has no
 * end: 64 descriptors stay for commands. The HAL queues at most 16 metadata
 * buffers and two for each of the five streams Android allows (a camera in use
 * holds 26), so three cameras at once hold 78.
 */
#define VIRTIO_VIDEO_CAMERA_MAX_QUEUED 96

enum virtio_video_cam_node_type {
	CAM_NODE_CAPTURE,
	CAM_NODE_META,
};

struct virtio_video_camera;

struct virtio_video_cam_node {
	struct video_device vdev;
	struct virtio_video_camera *cam;
	enum virtio_video_cam_node_type type;
	bool registered;
};

/* A control the device lists, and the order in which the guest wrote it. */
struct virtio_video_cam_ctrl {
	struct v4l2_ctrl *ctrl;
	struct video_v4l2_control desc;
	u64 written;
};

struct virtio_video_camera {
	struct virtio_video_device *vvd;
	u32 index;
	/* The device's struct virtio_video_camera_desc, as it came. */
	u8 desc_raw[sizeof(struct virtio_video_camera_desc)];
	bool blocked;

	struct virtio_video_cam_node capture;
	struct virtio_video_cam_node meta;

	struct mutex lock;
	struct list_head files;

	/* The formats of video streams and of still streams. */
	struct list_head video_formats;
	struct list_head still_formats;

	/*
	 * The sequence the next frame, still or record may carry at the least,
	 * and what a reset of the device adds to the sequences it counts again
	 * from zero, so that the sequences of a camera never go back.
	 */
	atomic_t seq_next;
	atomic_t seq_offset;

	struct v4l2_ctrl_handler hdl;
	struct virtio_video_cam_ctrl *ctrls;
	unsigned int num_ctrls;
	/* Under the handler's lock: how many writes the guest has made. */
	u64 writes;

	/*
	 * The control carrier: a metadata stream that carries the controls'
	 * commands, because the device takes them through a stream of the camera
	 * and a file may have none (a torch needs no stream). Created on first
	 * use and never given a buffer. 0 until then.
	 */
	struct mutex carrier_lock;
	u32 carrier_id;
};

/* One open file of a node. */
struct virtio_video_cam_file {
	struct v4l2_fh fh;
	struct virtio_video_camera *cam;
	struct virtio_video_cam_node *node;
	struct vb2_queue vq;
	struct mutex lock;
	/* In camera->files, under camera->lock. */
	struct list_head entry;

	/* The host stream, 0 while the file has none. */
	u32 stream_id;
	u32 kind;
	u32 wire_format;

	/* The format, with the layout the device reported once it has one. */
	struct v4l2_pix_format_mplane pix;
	struct v4l2_meta_format meta_fmt;
	u32 plane_size;
	u32 interval_numerator;
	u32 interval_denominator;

	/* The sequence after the last buffer the device answered. */
	u32 sequence;

	/* Buffers handed to the device whose answer has not come. */
	atomic_t inflight;
	wait_queue_head_t idle;
	/* Set while a suspend stops the stream: failed buffers are kept. */
	bool parking;
	spinlock_t park_lock;
	struct list_head parked;
};

struct virtio_video_cam_buffer {
	struct vb2_v4l2_buffer vb;
	/* The pending RESOURCE_QUEUE, for virtio_video_cmd_orphan(). */
	struct virtio_video_vbuffer *cmd;
	struct list_head parked;
	u32 resource_id;
	bool attached;
	/* A still's group: the guest's cookie and whether more members follow. */
	u64 cookie;
	bool group_more;
};

static inline struct virtio_video_cam_file *to_cam_file(struct file *file)
{
	return container_of(file->private_data, struct virtio_video_cam_file,
			    fh);
}

static inline struct virtio_video_cam_buffer *
to_cam_buffer(struct vb2_buffer *vb)
{
	return container_of(to_vb2_v4l2_buffer(vb),
			    struct virtio_video_cam_buffer, vb);
}

/* virtio_video_camera_dev.c */
struct virtio_video_camera *
virtio_video_cam_find(struct virtio_video_device *vvd, u32 index);

/* virtio_video_camera.c */
int virtio_video_cam_register_nodes(struct virtio_video_camera *cam);
void virtio_video_cam_unregister_nodes(struct virtio_video_camera *cam);
void virtio_video_cam_restore_file(struct virtio_video_cam_file *file,
				   bool reset);
int virtio_video_cam_suspend_file(struct virtio_video_cam_file *file);
void virtio_video_cam_requeue_file(struct virtio_video_cam_file *file);
struct video_format *virtio_video_cam_find_format(struct virtio_video_camera *cam,
						  u32 pixelformat);

/* virtio_video_camera_ctrl.c */
int virtio_video_cam_ctrls_init(struct virtio_video_camera *cam);
void virtio_video_cam_ctrls_free(struct virtio_video_camera *cam);
int virtio_video_cam_carrier(struct virtio_video_camera *cam, u32 *stream_id);
int virtio_video_cam_ctrls_reapply(struct virtio_video_camera *cam);

/* virtio_video_camera_cmd.c: the camera's own commands. */
int virtio_video_cam_cmd_query(struct virtio_video_device *vvd, u32 start,
			       void *resp, size_t resp_size, size_t *len);
int virtio_video_cam_cmd_query_formats(struct virtio_video_device *vvd,
				       u32 camera, u32 kind, void *resp,
				       size_t resp_size);
int virtio_video_cam_cmd_query_controls(struct virtio_video_device *vvd,
					u32 camera, u32 start, void *resp,
					size_t resp_size, size_t *len);
int virtio_video_cam_cmd_stream_create(struct virtio_video_device *vvd,
				       u32 stream_id, u32 camera, u32 kind,
				       const char *tag);
int virtio_video_cam_cmd_set_params(struct virtio_video_device *vvd,
				    u32 stream_id,
				    const struct virtio_video_params *params);
int virtio_video_cam_cmd_get_params(struct virtio_video_device *vvd,
				    u32 stream_id,
				    struct virtio_video_params *params);
int virtio_video_cam_cmd_clear(struct virtio_video_device *vvd, u32 stream_id,
			       bool detach);
int virtio_video_cam_cmd_set_interval(struct virtio_video_device *vvd,
				      u32 stream_id, u32 numerator,
				      u32 denominator);
int virtio_video_cam_cmd_get_interval(struct virtio_video_device *vvd,
				      u32 stream_id, u32 *numerator,
				      u32 *denominator);
int virtio_video_cam_cmd_queue(struct virtio_video_device *vvd, u32 stream_id,
			       struct virtio_video_cam_buffer *buf);

/* The completion of a RESOURCE_QUEUE, run under the command queue's lock. */
void virtio_video_cam_complete(struct virtio_video_cam_buffer *buf,
			       const struct virtio_video_camera_queue_resp *resp);

#endif /* _VIRTIO_VIDEO_CAMERA_H */
