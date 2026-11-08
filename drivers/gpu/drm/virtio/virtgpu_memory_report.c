// SPDX-License-Identifier: GPL-2.0
/*
 * The host's graphics memory report.
 *
 * A host GPU that gives the guest a fixed memory budget tells the guest how
 * near the budget is and which guest processes hold it
 * (VIRTIO_GPU_F_UML_MEMORY_REPORT, see virtgpu_uml.h). The driver keeps the
 * host's last answer in gpu_memory_report on the primary DRM minor, a root-only
 * file that a reclaimer in user space (Android's lmkd) reads:
 *
 *   seq=<n> age_ms=<n> state=<n> refused=<n> budget=<n> used=<n> held=<n> armed=<0|1> generation=<n>
 *   <pid> <bytes> <idle_ms> <contexts> <comm>
 *   ...
 *
 * Reading never waits for the host: it formats the stored answer. Writing
 * "arm <min_bytes> <min_idle_ms>", "refresh" or "disarm" queues a work item
 * that asks the host, and returns. The answer is stored when it arrives,
 * which notifies the file (poll() reports POLLPRI). While armed the host
 * raises an event when its pool goes under pressure or calm, or an allocation
 * is refused, and the driver asks again.
 */

#include <linux/device.h>
#include <linux/ktime.h>
#include <linux/math64.h>
#include <linux/string.h>
#include <linux/sysfs.h>

#include <drm/drm_file.h>

#include "virtgpu_drv.h"

#define MEMORY_REPORT_FILE "gpu_memory_report"

static void virtio_gpu_memory_report_work_func(struct work_struct *work)
{
	struct virtio_gpu_device *vgdev =
		container_of(work, struct virtio_gpu_device,
			     memory_report.work);
	struct virtio_gpu_memory_report *report = &vgdev->memory_report;
	u32 flags = 0, min_idle_ms;
	u64 min_bytes;

	spin_lock_irq(&report->lock);
	if (!report->wanted || report->in_flight || report->stopping) {
		/* The reply to the query in flight asks again. */
		spin_unlock_irq(&report->lock);
		return;
	}
	report->wanted = false;
	report->in_flight = true;
	if (report->armed)
		flags = VIRTIO_GPU_UML_MEMORY_SUBSCRIBE |
			VIRTIO_GPU_UML_MEMORY_GUEST_RECLAIMS;
	min_idle_ms = report->min_idle_ms;
	min_bytes = report->min_bytes;
	spin_unlock_irq(&report->lock);

	if (virtio_gpu_cmd_uml_get_memory(vgdev, flags, min_idle_ms,
					  min_bytes)) {
		spin_lock_irq(&report->lock);
		report->in_flight = false;
		spin_unlock_irq(&report->lock);
		return;
	}
	virtio_gpu_notify(vgdev);
}

void virtio_gpu_memory_report_init(struct virtio_gpu_device *vgdev)
{
	struct virtio_gpu_memory_report *report = &vgdev->memory_report;

	spin_lock_init(&report->lock);
	mutex_init(&report->notify_lock);
	INIT_WORK(&report->work, virtio_gpu_memory_report_work_func);
}

/* Asks the host for a report, with the filters and the subscription set. */
static void virtio_gpu_memory_report_want(struct virtio_gpu_device *vgdev)
{
	struct virtio_gpu_memory_report *report = &vgdev->memory_report;
	bool queue;

	spin_lock_irq(&report->lock);
	report->wanted = true;
	queue = !report->stopping && !report->in_flight;
	spin_unlock_irq(&report->lock);
	if (queue)
		schedule_work(&report->work);
}

/* The host raised the event: it has a new report. */
void virtio_gpu_memory_report_event(struct virtio_gpu_device *vgdev)
{
	virtio_gpu_memory_report_want(vgdev);
}

/* The answer to a query (control queue worker). */
void virtio_gpu_memory_report_reply(struct virtio_gpu_device *vgdev,
				    struct virtio_gpu_vbuffer *vbuf)
{
	struct virtio_gpu_memory_report *report = &vgdev->memory_report;
	struct virtio_gpu_uml_memory *resp =
		(struct virtio_gpu_uml_memory *)vbuf->resp_buf;
	bool again;
	u32 count, i, c;

	if (le32_to_cpu(resp->hdr.type) == VIRTIO_GPU_RESP_OK_UML_MEMORY) {
		count = min_t(u32, le32_to_cpu(resp->holder_count),
			      VIRTIO_GPU_UML_MAX_HOLDERS);
		spin_lock_irq(&report->lock);
		report->seq++;
		report->stored_ns = ktime_get_boottime_ns();
		report->budget_bytes = le64_to_cpu(resp->budget_bytes);
		report->used_bytes = le64_to_cpu(resp->used_bytes);
		report->context_bytes = le64_to_cpu(resp->context_bytes);
		report->refusals = le64_to_cpu(resp->refusals);
		report->state = le32_to_cpu(resp->state);
		report->generation = le32_to_cpu(resp->generation);
		report->holder_count = 0;
		for (i = 0; i < count; i++) {
			const struct virtio_gpu_uml_memory_holder *src =
				&resp->holders[i];
			struct virtio_gpu_memory_holder *dst =
				&report->holders[report->holder_count];

			/* The host never lists a process without an ID or a name. */
			if (!src->pid || !src->comm[0])
				continue;
			dst->bytes = le64_to_cpu(src->bytes);
			dst->pid = le32_to_cpu(src->pid);
			dst->contexts = le32_to_cpu(src->contexts);
			dst->idle_ms = le32_to_cpu(src->idle_ms);
			memcpy(dst->comm, src->comm, sizeof(dst->comm));
			dst->comm[sizeof(dst->comm) - 1] = '\0';
			/* One holder per line: nothing the host sent may end it. */
			for (c = 0; dst->comm[c]; c++)
				if ((unsigned char)dst->comm[c] < 0x20 ||
				    dst->comm[c] == 0x7f)
					dst->comm[c] = '?';
			report->holder_count++;
		}
		spin_unlock_irq(&report->lock);
		/*
		 * The file goes with the minor's directory when the DRM device is
		 * unplugged. Stopping returns before that and waits for a
		 * notification under way, so none is made once the file may go.
		 */
		mutex_lock(&report->notify_lock);
		if (report->kdev)
			sysfs_notify(&report->kdev->kobj, NULL,
				     MEMORY_REPORT_FILE);
		mutex_unlock(&report->notify_lock);
	}

	spin_lock_irq(&report->lock);
	report->in_flight = false;
	again = report->wanted && !report->stopping;
	spin_unlock_irq(&report->lock);
	if (again)
		schedule_work(&report->work);
}

static struct virtio_gpu_device *memory_report_device(struct device *kdev)
{
	struct drm_minor *minor = dev_get_drvdata(kdev);

	return minor->dev->dev_private;
}

static ssize_t gpu_memory_report_show(struct device *kdev,
				      struct device_attribute *attr, char *buf)
{
	struct virtio_gpu_memory_report *report =
		&memory_report_device(kdev)->memory_report;
	struct virtio_gpu_memory_holder holders[VIRTIO_GPU_UML_MAX_HOLDERS];
	u64 seq, stored_ns, budget, used, held, refusals;
	u32 state, generation, count, i;
	bool armed;
	ssize_t len;

	spin_lock_irq(&report->lock);
	seq = report->seq;
	stored_ns = report->stored_ns;
	budget = report->budget_bytes;
	used = report->used_bytes;
	held = report->context_bytes;
	refusals = report->refusals;
	state = report->state;
	generation = report->generation;
	armed = report->armed;
	count = report->holder_count;
	memcpy(holders, report->holders, count * sizeof(holders[0]));
	spin_unlock_irq(&report->lock);

	len = sysfs_emit(buf,
		"seq=%llu age_ms=%llu state=%u refused=%llu budget=%llu used=%llu held=%llu armed=%u generation=%u\n",
		seq,
		seq ? div_u64(ktime_get_boottime_ns() - stored_ns, NSEC_PER_MSEC) : 0,
		state, refusals, budget, used, held, armed, generation);
	for (i = 0; i < count; i++)
		len += sysfs_emit_at(buf, len, "%u %llu %u %u %s\n",
				     holders[i].pid, holders[i].bytes,
				     holders[i].idle_ms, holders[i].contexts,
				     holders[i].comm);
	return len;
}

/* "arm <min_bytes> <min_idle_ms>", "refresh" or "disarm". */
static ssize_t gpu_memory_report_store(struct device *kdev,
				       struct device_attribute *attr,
				       const char *buf, size_t count)
{
	struct virtio_gpu_device *vgdev = memory_report_device(kdev);
	struct virtio_gpu_memory_report *report = &vgdev->memory_report;
	char line[64], *cursor, *word;
	u64 min_bytes = 0;
	u32 min_idle_ms = 0;

	if (count >= sizeof(line))
		return -EINVAL;
	memcpy(line, buf, count);
	line[count] = '\0';
	cursor = strim(line);
	word = strsep(&cursor, " \t");
	if (!word)
		return -EINVAL;

	if (!strcmp(word, "arm")) {
		char *bytes = strsep(&cursor, " \t");
		char *idle = strsep(&cursor, " \t");

		if (!bytes || !idle || cursor || kstrtou64(bytes, 10, &min_bytes) ||
		    kstrtou32(idle, 10, &min_idle_ms))
			return -EINVAL;
		spin_lock_irq(&report->lock);
		report->armed = true;
		report->min_bytes = min_bytes;
		report->min_idle_ms = min_idle_ms;
		spin_unlock_irq(&report->lock);
	} else if (!strcmp(word, "disarm") && !cursor) {
		spin_lock_irq(&report->lock);
		report->armed = false;
		spin_unlock_irq(&report->lock);
	} else if (strcmp(word, "refresh") || cursor) {
		return -EINVAL;
	}
	virtio_gpu_memory_report_want(vgdev);
	return count;
}

/* Root only: it names other processes' graphics memory. */
static DEVICE_ATTR(gpu_memory_report, 0600, gpu_memory_report_show,
		   gpu_memory_report_store);

int virtio_gpu_memory_report_register(struct virtio_gpu_device *vgdev)
{
	struct virtio_gpu_memory_report *report = &vgdev->memory_report;
	struct device *kdev;
	int ret;

	if (!vgdev->has_uml_memory_report || !vgdev->ddev->primary)
		return 0;
	kdev = vgdev->ddev->primary->kdev;
	ret = device_create_file(kdev, &dev_attr_gpu_memory_report);
	if (ret) {
		DRM_ERROR("cannot create %s: %d\n", MEMORY_REPORT_FILE, ret);
		return ret;
	}
	mutex_lock(&report->notify_lock);
	report->kdev = kdev;
	mutex_unlock(&report->notify_lock);
	return 0;
}

/*
 * Stops the report before the DRM device is unplugged, which removes the file
 * with the minor's directory: no query is queued and no notification is made
 * from here on. The file is never removed by name, since by the time a driver
 * removal runs after a shutdown the directory is already gone.
 */
void virtio_gpu_memory_report_stop(struct virtio_gpu_device *vgdev)
{
	struct virtio_gpu_memory_report *report = &vgdev->memory_report;

	if (!vgdev->has_uml_memory_report)
		return;
	spin_lock_irq(&report->lock);
	report->stopping = true;
	spin_unlock_irq(&report->lock);
	mutex_lock(&report->notify_lock);
	report->kdev = NULL;
	mutex_unlock(&report->notify_lock);
}

/* Waits for the work item; the reply callback queues no more. */
void virtio_gpu_memory_report_flush(struct virtio_gpu_device *vgdev)
{
	if (vgdev->has_uml_memory_report)
		cancel_work_sync(&vgdev->memory_report.work);
}
