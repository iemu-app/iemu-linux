/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Context attachment of handles opened before their file's context existed.
 *
 * A file on a device that supports context initialization creates its context
 * only when it asks for one or first needs one, so it can open a handle, most
 * often by importing a buffer, while it has no context to attach the handle
 * to. Such a handle waits until the context is created and is attached then.
 */
#ifndef VIRTGPU_CONTEXT_ATTACH_H
#define VIRTGPU_CONTEXT_ATTACH_H

struct virtio_gpu_device;
struct virtio_gpu_fpriv;

/*
 * Attach every handle the file opened while it had no context. Called with
 * the file's context_lock held, once the context has been created.
 */
void virtio_gpu_attach_pending_handles(struct virtio_gpu_device *vgdev,
				       struct virtio_gpu_fpriv *vfpriv);

#endif
