/* SPDX-License-Identifier: GPL-2.0+ */
/* Common header for virtio video driver.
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

#ifndef _VIRTIO_VIDEO_H
#define _VIRTIO_VIDEO_H

#include <linux/virtio.h>
#include <linux/virtio_ids.h>
#include <linux/virtio_config.h>
#include <linux/virtio_video.h>
#include <linux/list.h>
#include <linux/completion.h>
#include <media/v4l2-device.h>
#include <media/v4l2-mem2mem.h>
#include <media/v4l2-ctrls.h>
#include <media/videobuf2-dma-sg.h>
#include <media/videobuf2-dma-contig.h>

#define DRIVER_NAME "virtio-video"

#define VIRTIO_ID_VIDEO_DECODER 31
/* An experimental ID of the Virtio specification's local range. */
#define VIRTIO_ID_VIDEO_CAMERA UML_VIRTIO_VIDEO_CAMERA_DEVICE_ID

#define MIN_BUFS_MIN 0
#define MIN_BUFS_MAX VIDEO_MAX_FRAME
#define MIN_BUFS_STEP 1
#define MIN_BUFS_DEF 1

struct video_format_frame {
	struct virtio_video_format_frame frame;
	struct virtio_video_format_range *frame_rates;
};

struct video_format {
	struct list_head formats_list_entry;
	/*
	 * desc.format is the V4L2 pixel format the wire format is listed as.
	 * An encoder's raw format that the device accepts both as one buffer
	 * per plane and as one buffer for all planes is also listed under
	 * alt_format, the other V4L2 name for the same samples; it is zero
	 * otherwise.
	 */
	u32 alt_format;
	struct virtio_video_format_desc desc;
	struct video_format_frame *frames;
};

struct video_control_fmt_data {
	uint32_t min;
	uint32_t max;
	uint32_t num;
	uint32_t skip_mask;
	uint32_t *entries;
};

struct video_control_format {
	struct list_head controls_list_entry;
	uint32_t format;
	struct video_control_fmt_data *profile;
	struct video_control_fmt_data *level;
};

struct video_plane_format {
	uint32_t plane_size;
	uint32_t stride;
};

struct video_format_info {
	uint32_t fourcc_format;
	uint32_t frame_rate;
	uint32_t frame_width;
	uint32_t frame_height;
	uint32_t min_buffers;
	uint32_t max_buffers;
	struct virtio_video_crop crop;
	uint32_t num_planes;
	struct video_plane_format plane_format[VIRTIO_VIDEO_MAX_PLANES];
};

struct video_control_info {
	uint32_t profile;
	uint32_t level;
	uint32_t bitrate;
};

/*
 * A control the encoder device published, in host byte order, as
 * VIRTIO_VIDEO_CMD_QUERY_V4L2_CONTROLS describes it.
 */
struct video_v4l2_control {
	struct list_head list_entry;
	uint32_t id;
	uint32_t type;
	int64_t minimum;
	int64_t maximum;
	uint64_t step;
	int64_t default_value;
	uint64_t menu_skip_mask;
	uint32_t flags;
	uint32_t elem_size;
	uint64_t coded_formats;
};

/* What VIRTIO_VIDEO_CMD_SET_STREAM_INFO carries, in V4L2 enum values. */
struct video_stream_info {
	uint32_t interval_numerator;
	uint32_t interval_denominator;
	uint32_t colorspace;
	uint32_t xfer_func;
	uint32_t ycbcr_enc;
	uint32_t quantization;
};

struct virtio_video_device;
struct virtio_video_vbuffer;

/*
 * The device-readable data that follows a command, kept as chunks of a page,
 * one descriptor each, which the device reads back to back. A resource's
 * scatter list takes 16 bytes for every run of pages its buffer has, so a
 * buffer of tens of megabytes in scattered pages needs a list of hundreds of
 * kilobytes, which memory that has fragmented cannot always supply in one
 * piece, and a page is what it can always supply. The payload itself, one
 * scatterlist entry for each chunk, stays within a page, which bounds the
 * list at about what the device accepts (32768 entries for a plane).
 */
#define VIRTIO_VIDEO_PAYLOAD_CHUNK	PAGE_SIZE

struct virtio_video_payload {
	size_t size;
	unsigned int nr_chunks;
	struct scatterlist sg[];
};

#define VIRTIO_VIDEO_PAYLOAD_MAX_CHUNKS \
	((PAGE_SIZE - sizeof(struct virtio_video_payload)) / \
	 sizeof(struct scatterlist))
#define VIRTIO_VIDEO_PAYLOAD_MAX \
	(VIRTIO_VIDEO_PAYLOAD_MAX_CHUNKS * VIRTIO_VIDEO_PAYLOAD_CHUNK)

typedef void (*virtio_video_resp_cb)(struct virtio_video_device *vvd,
				     struct virtio_video_vbuffer *vbuf);

struct virtio_video_vbuffer {
	char *buf;
	int size;
	uint32_t id;

	/* Owned by the command from the moment it is queued. */
	struct virtio_video_payload *payload;

	/*
	 * Memory the command owns, inline or allocated with it, so that an
	 * answer arriving after its waiter gave up reaches nothing freed.
	 */
	char *resp_buf;
	int resp_size;
	/* Bytes the device wrote into resp_buf, as the used ring reported. */
	unsigned int resp_len;
	/* A synchronous caller's buffer, which the waiter copies the answer to. */
	void *caller_resp;

	void *priv;
	virtio_video_resp_cb resp_cb;
	/*
	 * Optional: where the owner keeps a pointer to the command while it
	 * is pending (set when the ring takes it, cleared before its callback
	 * runs), for virtio_video_cmd_orphan().
	 */
	struct virtio_video_vbuffer **owner;

	bool is_sync;
	struct completion reclaimed;
	/*
	 * Under qlock: answered once the device or removal has answered a
	 * synchronous command, and its waiter frees it; abandoned once its
	 * waiter gave up, and whoever takes it back frees it.
	 */
	bool answered;
	bool abandoned;

	struct list_head pending_list_entry;
};

/*
 * A queue's vq may be used only while ready is set, and ready changes only
 * under the queue's lock: qlock for the command queue, lock for the event
 * queue. Removal clears ready before it deletes the queues.
 */
struct virtio_video_cmd_queue {
	struct virtqueue *vq;
	bool ready;
	spinlock_t qlock;
	wait_queue_head_t reclaim_queue;
};

struct virtio_video_event_queue {
	struct virtqueue *vq;
	bool ready;
	struct mutex lock;
	struct work_struct work;
};

enum video_stream_state {
	STREAM_STATE_IDLE = 0,
	STREAM_STATE_INIT,
	STREAM_STATE_DYNAMIC_RES_CHANGE,
	STREAM_STATE_RUNNING,
	STREAM_STATE_DRAIN,
	STREAM_STATE_STOPPED,
	STREAM_STATE_ERROR,
};

struct virtio_video_buffer;

struct virtio_video_ctrl_ref {
	struct v4l2_ctrl *ctrl;
	const struct video_v4l2_control *desc;
};

struct virtio_video_stream {
	uint32_t stream_id;
	atomic_t state;
	struct video_device *video_dev;
	struct v4l2_fh fh;
	struct mutex vq_mutex;
	struct v4l2_ctrl_handler ctrl_handler;
	struct video_format_info in_info;
	struct video_format_info out_info;
	struct video_control_info control;
	struct video_format_frame *current_frame;

	/*
	 * Encoder only. Raw frames reach the device only while the coded
	 * queue streams and no drain holds the stream, because the encoder
	 * starts when both queues stream and a stopped one takes no frame;
	 * until then they wait on held, in the order they were queued. The
	 * mutex orders the held frames against the commands that follow them.
	 */
	struct mutex hold_lock;
	struct list_head held;
	bool capture_started;
	bool paused;
	/* The controls registered for the stream, with the device's words. */
	struct virtio_video_ctrl_ref *ctrl_refs;
	unsigned int num_ctrl_refs;
	/* The coded queue's frame interval and colorimetry. */
	struct video_stream_info coded_info;
	/* The raw queue's, as the host last accepted them. */
	struct video_stream_info raw_info;
	/* The coded buffer size the host reports, and the one a client asked for. */
	u32 coded_size_dev;
	u32 coded_size_min;
};

struct virtio_video_device {
	struct virtio_device *vdev;
	struct virtio_video_cmd_queue commandq;
	struct virtio_video_event_queue eventq;
	wait_queue_head_t wq;

	struct kmem_cache *vbufs;
	char vbufs_name[48];	/* SLUB may read it until the end of the boot */
	struct virtio_video_event *evts;

	struct idr resource_idr;
	spinlock_t resource_idr_lock;
	struct idr stream_idr;
	spinlock_t stream_idr_lock;

	uint32_t max_caps_len;
	uint32_t max_resp_len;

	/* Device ID 30, the encoder; the decoder otherwise. */
	bool encoder;

	/*
	 * Device ID 65533, the camera. Its nodes are registered per camera, not
	 * through video_dev, and its last user frees it: the driver and every
	 * registered node hold a reference.
	 */
	bool camera;
	struct kref ref;
	struct virtio_video_camera *cameras;
	unsigned int num_cameras;
	u32 camera_session_flags;
	/* The camera buffers the device holds: VIRTIO_VIDEO_CAMERA_MAX_QUEUED. */
	atomic_t cam_queued;

	bool has_iommu;
	bool supp_non_contig;

	/* Imported host-visible buffers may name a shared-memory region. */
	bool supp_shm_region;

	int debug;
	int use_dma_mem;

	struct v4l2_device v4l2_dev;
	struct video_device video_dev;
	struct mutex video_dev_mutex;

	struct v4l2_m2m_dev *m2m_dev;

	uint32_t vbufs_sent;
	struct list_head pending_vbuf_list;

	/* vid_dev_nr - try register starting at video device number */
	int vid_dev_nr;

	uint32_t num_input_fmts;
	struct list_head input_fmt_list;

	uint32_t num_output_fmts;
	struct list_head output_fmt_list;

	struct list_head controls_fmt_list;

	/* The encoder's controls, as its device published them. */
	struct list_head v4l2_ctrl_list;
	uint32_t num_v4l2_ctrls;

	struct virtio_video_device_ops *ops;
};

struct virtio_video_device_ops {
	int (*init_ctrls)(struct virtio_video_stream *stream);
	int (*init_queues)(void *priv, struct vb2_queue *src_vq,
			   struct vb2_queue *dst_vq);
	/* The coded formats, whose first one a new stream is created with. */
	void* (*get_fmt_list)(struct virtio_video_device *vvd);
	/* Runs once a stream exists, before its queues do. Optional. */
	int (*init_stream)(struct virtio_video_stream *stream);
};

struct virtio_video_buffer {
	struct v4l2_m2m_buffer v4l2_m2m_vb;
	uint32_t resource_id;
	bool queued;
	/* On the stream's held list while an encoder keeps the frame back. */
	struct list_head held_entry;
};

static inline gfp_t
virtio_video_gfp_flags(struct virtio_video_device *vvd)
{
	if (vvd->use_dma_mem)
		return GFP_DMA;
	else
		return 0;
}

/* virtio_video_blob.c */
extern struct vb2_mem_ops virtio_video_blob_memops;
void virtio_video_blob_init_memops(void);
bool virtio_video_blob_capture(struct virtio_video_device *vvd);
int virtio_video_blob_region(struct vb2_buffer *vb, unsigned int plane,
			     u8 *region_id, u64 *offset, u64 *size);

static inline const struct vb2_mem_ops *
virtio_video_mem_ops(struct virtio_video_device *vvd)
{
	if (vvd->supp_non_contig)
		return &vb2_dma_sg_memops;
	else
		return &vb2_dma_contig_memops;
}

static inline struct virtio_video_device *
to_virtio_vd(struct video_device *video_dev)
{
	return container_of(video_dev, struct virtio_video_device,
			 video_dev);
}

static inline struct virtio_video_stream *file2stream(struct file *file)
{
	return container_of(file->private_data, struct virtio_video_stream, fh);
}

static inline struct virtio_video_stream *ctrl2stream(struct v4l2_ctrl *ctrl)
{
	return container_of(ctrl->handler, struct virtio_video_stream,
			    ctrl_handler);
}

static inline struct virtio_video_buffer *to_virtio_vb(struct vb2_buffer *vb)
{
	struct vb2_v4l2_buffer *v4l2_vb = to_vb2_v4l2_buffer(vb);

	return container_of(v4l2_vb, struct virtio_video_buffer,
			    v4l2_m2m_vb.vb);
}

static inline enum virtio_video_queue_type
to_virtio_queue_type(enum v4l2_buf_type type)
{
	if (V4L2_TYPE_IS_OUTPUT(type))
		return VIRTIO_VIDEO_QUEUE_TYPE_INPUT;
	else
		return VIRTIO_VIDEO_QUEUE_TYPE_OUTPUT;
}

static inline bool within_range(uint32_t min, uint32_t val, uint32_t max)
{
	return ((min <= val) && (val <= max));
}

static inline bool needs_alignment(uint32_t val, uint32_t a)
{
	if (a == 0 || IS_ALIGNED(val, a))
		return false;

	return true;
}

enum video_stream_state virtio_video_state(struct virtio_video_stream *stream);
void virtio_video_state_reset(struct virtio_video_stream *stream);
void virtio_video_state_update(struct virtio_video_stream *stream,
			       enum video_stream_state new_state);

int virtio_video_alloc_vbufs(struct virtio_video_device *vvd);
void virtio_video_free_vbufs(struct virtio_video_device *vvd);
int virtio_video_alloc_events(struct virtio_video_device *vvd);
void virtio_video_stop_queues(struct virtio_video_device *vvd);
void virtio_video_cancel_cmds(struct virtio_video_device *vvd);

int virtio_video_device_init(struct virtio_video_device *vvd);
void virtio_video_device_deinit(struct virtio_video_device *vvd);
void virtio_video_device_free(struct virtio_video_device *vvd);

int virtio_video_dec_init(struct virtio_video_device *vvd);
int virtio_video_enc_init(struct virtio_video_device *vvd);

void virtio_video_stream_id_get(struct virtio_video_device *vvd,
				void *stream, uint32_t *id);
void virtio_video_stream_id_put(struct virtio_video_device *vvd, uint32_t id);
void virtio_video_resource_id_get(struct virtio_video_device *vvd,
				  uint32_t *id);
void virtio_video_resource_id_put(struct virtio_video_device *vvd, uint32_t id);

int virtio_video_cmd_stream_create(struct virtio_video_device *vvd,
				   uint32_t stream_id,
				   enum virtio_video_format format,
				   const char *tag);
int virtio_video_cmd_stream_destroy(struct virtio_video_device *vvd,
				    uint32_t stream_id);
int virtio_video_cmd_stream_drain(struct virtio_video_device *vvd,
				  uint32_t stream_id);
struct virtio_video_payload *virtio_video_payload_alloc(size_t size);
void virtio_video_payload_free(struct virtio_video_payload *payload);
void virtio_video_payload_write(struct virtio_video_payload *payload,
				size_t offset, const void *data, size_t len);
void virtio_video_payload_trim(struct virtio_video_payload *payload,
			       size_t size);
int virtio_video_cmd_resource_attach(struct virtio_video_device *vvd,
				     uint32_t stream_id, uint32_t resource_id,
				     enum virtio_video_queue_type queue_type,
				     struct virtio_video_payload *payload);
int virtio_video_cmd_resource_queue(struct virtio_video_device *vvd,
				    uint32_t stream_id,
				    struct virtio_video_buffer *virtio_vb,
				    uint32_t data_size[], uint8_t num_data_size,
				    enum virtio_video_queue_type queue_type);
int virtio_video_cmd_queue_detach_resources(struct virtio_video_device *vvd,
				struct virtio_video_stream *stream,
				enum virtio_video_queue_type queue_type);
int virtio_video_cmd_queue_clear(struct virtio_video_device *vvd,
				 struct virtio_video_stream *stream,
				 enum virtio_video_queue_type queue_type);
int virtio_video_cmd_query_capability(struct virtio_video_device *vvd,
				      void *resp_buf, size_t resp_size,
				      enum virtio_video_queue_type queue_type);
int virtio_video_query_control_profile(struct virtio_video_device *vvd,
				       void *resp_buf, size_t resp_size,
				       enum virtio_video_format format);
int virtio_video_query_control_level(struct virtio_video_device *vvd,
				     void *resp_buf, size_t resp_size,
				     enum virtio_video_format format);
int virtio_video_cmd_set_params(struct virtio_video_device *vvd,
				struct virtio_video_stream *stream,
				struct video_format_info *format_info,
				enum virtio_video_queue_type queue_type);
int virtio_video_cmd_get_params(struct virtio_video_device *vvd,
				struct virtio_video_stream *stream,
				enum virtio_video_queue_type queue_type);
int virtio_video_cmd_get_control(struct virtio_video_device *vvd,
				 struct virtio_video_stream *stream,
				 enum virtio_video_control_type control);

/* The encoder's V4L2 controls and stream information (virtio_video_vq.c). */
int virtio_video_cmd_query_v4l2_controls(struct virtio_video_device *vvd,
					 uint32_t start_index, void *resp_buf,
					 size_t resp_size, size_t *resp_len);
int virtio_video_cmd_set_v4l2_control(struct virtio_video_device *vvd,
				      uint32_t stream_id,
				      uint32_t id, int64_t value,
				      const void *payload, uint32_t size);
int virtio_video_cmd_get_v4l2_control(struct virtio_video_device *vvd,
				      uint32_t stream_id,
				      uint32_t id, int64_t *value,
				      void *payload, uint32_t size);
int virtio_video_cmd_set_stream_info(struct virtio_video_device *vvd,
				     struct virtio_video_stream *stream,
				     enum virtio_video_queue_type queue_type,
				     const struct video_stream_info *info);
int virtio_video_cmd_get_stream_info(struct virtio_video_device *vvd,
				     struct virtio_video_stream *stream,
				     enum virtio_video_queue_type queue_type,
				     struct video_stream_info *info);

/* Commands the camera shares with the codecs (virtio_video_vq.c). */
void *virtio_video_alloc_req_resp(struct virtio_video_device *vvd,
				  virtio_video_resp_cb cb,
				  struct virtio_video_vbuffer **vbuffer_p,
				  int req_size, int resp_size, void *resp_buf);
int virtio_video_queue_cmd_buffer(struct virtio_video_device *vvd,
				  struct virtio_video_vbuffer *vbuf);
int virtio_video_cmd_sync(struct virtio_video_device *vvd, const void *req,
			  size_t req_size, void *resp, size_t resp_size,
			  size_t *resp_len);
bool virtio_video_cmd_orphan(struct virtio_video_device *vvd,
			     struct virtio_video_vbuffer **owner);
int virtio_video_resp_errno(uint32_t type);

/* virtio_video_device.c: attach a buffer's pages to a stream of the device. */
int virtio_video_attach_buffer(struct virtio_video_device *vvd,
			       uint32_t stream_id, struct vb2_buffer *vb,
			       uint32_t *resource_id);

/* virtio_video_camera_dev.c: the camera device. */
int virtio_video_camera_init(struct virtio_video_device *vvd);
void virtio_video_camera_deinit(struct virtio_video_device *vvd);
void virtio_video_camera_put(struct virtio_video_device *vvd);
void virtio_video_camera_event(struct virtio_video_device *vvd, u32 type,
			       u32 camera);
int virtio_video_camera_suspend(struct virtio_video_device *vvd);
int virtio_video_camera_resume(struct virtio_video_device *vvd);
u32 virtio_video_camera_wire_to_v4l2(u32 wire_format);

void virtio_video_queue_res_chg_event(struct virtio_video_stream *stream);
void virtio_video_queue_eos_event(struct virtio_video_stream *stream);
void virtio_video_handle_error(struct virtio_video_stream *stream);
int virtio_video_queue_release_buffers(struct virtio_video_stream *stream,
				       enum virtio_video_queue_type queue_type);

void virtio_video_cmd_cb(struct virtqueue *vq);
void virtio_video_event_cb(struct virtqueue *vq);
void virtio_video_process_events(struct work_struct *work);

void virtio_video_buf_done(struct virtio_video_buffer *virtio_vb,
			   uint32_t flags, uint64_t timestamp,
			   const uint32_t *data_sizes);
int virtio_video_queue_setup(struct vb2_queue *vq, unsigned int *num_buffers,
			     unsigned int *num_planes, unsigned int sizes[],
			     struct device *alloc_devs[]);
int virtio_video_buf_init(struct vb2_buffer *vb);
void virtio_video_buf_cleanup(struct vb2_buffer *vb);
void virtio_video_buf_queue(struct vb2_buffer *vb);
int virtio_video_qbuf(struct file *file, void *priv,
		      struct v4l2_buffer *buf);
int virtio_video_dqbuf(struct file *file, void *priv,
		       struct v4l2_buffer *buf);
int virtio_video_querycap(struct file *file, void *fh,
			  struct v4l2_capability *cap);
int virtio_video_enum_framesizes(struct file *file, void *fh,
				 struct v4l2_frmsizeenum *f);
int virtio_video_enum_framemintervals(struct file *file, void *fh,
				      struct v4l2_frmivalenum *f);
int virtio_video_g_fmt(struct file *file, void *fh, struct v4l2_format *f);
int virtio_video_s_fmt(struct file *file, void *fh, struct v4l2_format *f);
int virtio_video_try_fmt(struct virtio_video_stream *stream,
			 struct v4l2_format *f);
int virtio_video_reqbufs(struct file *file, void *priv,
                        struct v4l2_requestbuffers *rb);
int virtio_video_subscribe_event(struct v4l2_fh *fh,
				 const struct v4l2_event_subscription *sub);

void virtio_video_free_caps_list(struct list_head *caps_list);
int virtio_video_parse_virtio_capability(struct virtio_video_device *vvd,
					 void *resp_buf,
					 struct list_head *ret_fmt_list,
					 uint32_t *ret_num_fmts);
void virtio_video_free_format_list(struct list_head *fmts_list);
int virtio_video_parse_virtio_capabilities(struct virtio_video_device *vvd,
					   void *input_buf, void *output_buf);
void virtio_video_clean_capability(struct virtio_video_device *vvd);
int virtio_video_parse_virtio_control(struct virtio_video_device *vvd);
void virtio_video_clean_control(struct virtio_video_device *vvd);

uint32_t virtio_video_format_to_v4l2(uint32_t format);
uint32_t virtio_video_profile_to_v4l2(uint32_t profile);
uint32_t virtio_video_level_to_v4l2(uint32_t level);
uint32_t virtio_video_v4l2_format_to_virtio(uint32_t v4l2_format);

struct video_format *virtio_video_find_video_format(struct list_head *fmts_list,
						    uint32_t fourcc);
void virtio_video_format_from_info(struct video_format_info *info,
				   struct v4l2_pix_format_mplane *pix_mp);
int virtio_video_fill_raw_layout(struct v4l2_pix_format_mplane *pix_mp,
				 u32 fourcc, u32 width, u32 height);
void virtio_video_format_fill_default_info(struct video_format_info *dst_info,
                                          struct video_format_info *src_info);

int virtio_video_g_selection(struct file *file, void *fh,
			     struct v4l2_selection *sel);

int virtio_video_stream_get_params(struct virtio_video_device *vvd,
				   struct virtio_video_stream *stream);
int virtio_video_stream_get_controls(struct virtio_video_device *vvd,
				     struct virtio_video_stream *stream);

/* virtio_video_ctrls.c: the encoder's controls. */
int virtio_video_query_v4l2_controls(struct virtio_video_device *vvd);
void virtio_video_clean_v4l2_controls(struct virtio_video_device *vvd);
int virtio_video_ctrls_init(struct virtio_video_stream *stream);
void virtio_video_ctrls_grab(struct virtio_video_stream *stream, bool grab);
void virtio_video_ctrls_set_coded_format(struct virtio_video_stream *stream,
					 uint32_t wire_format);

/* virtio_video_enc.c: the encoder's formats. */
u32 virtio_video_enc_coded_to_v4l2(u32 wire_format);
void virtio_video_enc_raw_names(u32 wire_format, u32 planes_layout,
				u32 *primary, u32 *alternative);
u32 virtio_video_enc_raw_to_v4l2(u32 wire_format, u32 num_planes);
void virtio_video_enc_return_held(struct virtio_video_stream *stream);

#endif /* _VIRTIO_VIDEO_H */
