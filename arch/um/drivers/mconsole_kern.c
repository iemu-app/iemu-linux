// SPDX-License-Identifier: GPL-2.0
/*
 * Copyright (C) 2001 Lennert Buytenhek (buytenh@gnu.org)
 * Copyright (C) 2001 - 2008 Jeff Dike (jdike@{addtoit,linux.intel}.com)
 */

#include <linux/console.h>
#include <linux/ctype.h>
#include <linux/delay.h>
#include <linux/string.h>
#include <linux/interrupt.h>
#include <linux/ktime.h>
#include <linux/list.h>
#include <linux/mm.h>
#include <linux/module.h>
#include <linux/notifier.h>
#include <linux/panic_notifier.h>
#include <linux/reboot.h>
#include <linux/sched/debug.h>
#include <linux/proc_fs.h>
#include <linux/slab.h>
#include <linux/suspend.h>
#include <linux/syscalls.h>
#include <linux/utsname.h>
#include <linux/socket.h>
#include <linux/un.h>
#include <linux/workqueue.h>
#include <linux/mutex.h>
#include <linux/fs.h>
#include <linux/mount.h>
#include <linux/file.h>
#include <linux/uaccess.h>
#include <asm/switch_to.h>

#include <init.h>
#include <irq_kern.h>
#include <irq_user.h>
#include <kern_util.h>
#include "mconsole.h"
#include "mconsole_kern.h"
#include <os.h>

static struct vfsmount *proc_mnt = NULL;

static int do_unlink_socket(struct notifier_block *notifier,
			    unsigned long what, void *data)
{
	return mconsole_unlink_socket();
}


static struct notifier_block reboot_notifier = {
	.notifier_call		= do_unlink_socket,
	.priority		= 0,
};

/*
 * The interrupt handler queues requests on whichever CPU takes it, and the
 * work runs them on any CPU, so the queue has a lock of its own.
 */
static DEFINE_SPINLOCK(mc_requests_lock);
static LIST_HEAD(mc_requests);

static void mc_work_proc(struct work_struct *unused)
{
	struct mconsole_entry *req;
	unsigned long flags;

	for (;;) {
		spin_lock_irqsave(&mc_requests_lock, flags);
		req = list_first_entry_or_null(&mc_requests,
					       struct mconsole_entry, list);
		if (req != NULL)
			list_del(&req->list);
		spin_unlock_irqrestore(&mc_requests_lock, flags);
		if (req == NULL)
			break;
		req->request.cmd->handler(&req->request);
		kfree(req);
	}
}

static DECLARE_WORK(mconsole_work, mc_work_proc);

static irqreturn_t mconsole_interrupt(int irq, void *dev_id)
{
	/* long to avoid size mismatch warnings from gcc */
	long fd;
	struct mconsole_entry *new;
	static struct mc_request req;	/* that's OK */
	bool queued = false;
	unsigned long flags;

	fd = (long) dev_id;
	while (mconsole_get_request(fd, &req)) {
		if (req.cmd->context == MCONSOLE_INTR)
			(*req.cmd->handler)(&req);
		else {
			new = kmalloc(sizeof(*new), GFP_NOWAIT);
			if (new == NULL)
				mconsole_reply(&req, "Out of memory", 1, 0);
			else {
				new->request = req;
				new->request.regs = get_irq_regs()->regs;
				mconsole_stamp_request(&new->request);
				spin_lock_irqsave(&mc_requests_lock, flags);
				list_add(&new->list, &mc_requests);
				spin_unlock_irqrestore(&mc_requests_lock,
						       flags);
				queued = true;
			}
		}
	}
	if (queued)
		schedule_work(&mconsole_work);
	return IRQ_HANDLED;
}

void mconsole_version(struct mc_request *req)
{
	char version[256];

	sprintf(version, "%s %s %s %s %s", utsname()->sysname,
		utsname()->nodename, utsname()->release, utsname()->version,
		utsname()->machine);
	mconsole_reply(req, version, 0, 0);
}

void mconsole_log(struct mc_request *req)
{
	int len;
	char *ptr = req->request.data;

	ptr += strlen("log ");

	len = req->len - (ptr - req->request.data);
	printk(KERN_WARNING "%.*s", len, ptr);
	mconsole_reply(req, "", 0, 0);
}

/*
 * The figures /proc/meminfo calls MemTotal, MemAvailable and MemFree, in
 * bytes.  They come straight from the page counters, so the reply needs
 * neither a file nor a process context, and a guest whose policy keeps
 * the console out of /proc/meminfo answers all the same.
 */
void mconsole_mem(struct mc_request *req)
{
	struct sysinfo info;
	char reply[96];

	si_meminfo(&info);
	snprintf(reply, sizeof(reply), "total=%llu available=%llu free=%llu",
		 (u64) info.totalram * info.mem_unit,
		 (u64) si_mem_available() << PAGE_SHIFT,
		 (u64) info.freeram * info.mem_unit);
	mconsole_reply(req, reply, 0, 0);
}

void mconsole_proc(struct mc_request *req)
{
	struct vfsmount *mnt = proc_mnt;
	char *buf;
	int len;
	struct file *file;
	int first_chunk = 1;
	char *ptr = req->request.data;
	loff_t pos = 0;

	ptr += strlen("proc");
	ptr = skip_spaces(ptr);

	if (!mnt) {
		mconsole_reply(req, "Proc not available", 1, 0);
		goto out;
	}
	file = file_open_root_mnt(mnt, ptr, O_RDONLY, 0);
	if (IS_ERR(file)) {
		mconsole_reply(req, "Failed to open file", 1, 0);
		printk(KERN_ERR "open /proc/%s: %ld\n", ptr, PTR_ERR(file));
		goto out;
	}

	buf = kmalloc(PAGE_SIZE, GFP_KERNEL);
	if (buf == NULL) {
		mconsole_reply(req, "Failed to allocate buffer", 1, 0);
		goto out_fput;
	}

	do {
		len = kernel_read(file, buf, PAGE_SIZE - 1, &pos);
		if (len < 0) {
			mconsole_reply(req, "Read of file failed", 1, 0);
			goto out_free;
		}
		/* Begin the file content on his own line. */
		if (first_chunk) {
			mconsole_reply(req, "\n", 0, 1);
			first_chunk = 0;
		}
		buf[len] = '\0';
		mconsole_reply(req, buf, 0, (len > 0));
	} while (len > 0);
 out_free:
	kfree(buf);
 out_fput:
	fput(file);
 out: ;
}

#define UML_MCONSOLE_HELPTEXT \
"Commands: \n\
    version - Get kernel version \n\
    help - Print this message \n\
    halt - Halt UML \n\
    reboot - Reboot UML \n\
    config <dev>=<config> - Add a new device to UML;  \n\
	same syntax as command line \n\
    config <dev> - Query the configuration of a device \n\
    remove <dev> - Remove a device from UML \n\
    sysrq <letter> - Performs the SysRq action controlled by the letter \n\
    cad - invoke the Ctrl-Alt-Del handler \n\
    stop - pause the UML; it will do nothing until it receives a 'go' \n\
    go - continue the UML after a 'stop' \n\
    suspend - enter system suspend until the host sends 'wake'; replies\n\
        'suspended, synced' or 'suspended, not synced', by whether the\n\
        suspend synced the file systems \n\
    wake - resume a system-suspended UML \n\
    log <string> - make UML enter <string> into the kernel log\n\
    proc <file> - returns the contents of the UML's /proc/<file>\n\
    stack <pid> - returns the stack of the specified pid\n\
    mem - returns the memory total=, available= and free=, in bytes\n\
    trim on|off|once - trim page cache the host already caches:\n\
	periodically, no longer, or all of the cold cache now\n\
    sync - write every file system back, as sync(2) does, and reply when\n\
	that has returned\n\
"

void mconsole_help(struct mc_request *req)
{
	mconsole_reply(req, UML_MCONSOLE_HELPTEXT, 0, 0);
}

void mconsole_halt(struct mc_request *req)
{
	mconsole_reply(req, "", 0, 0);
	machine_halt();
}

void mconsole_reboot(struct mc_request *req)
{
	mconsole_reply(req, "", 0, 0);
	machine_restart(NULL);
}

void mconsole_cad(struct mc_request *req)
{
	mconsole_reply(req, "", 0, 0);
	ctrl_alt_del();
}

void mconsole_go(struct mc_request *req)
{
	mconsole_reply(req, "Not stopped", 1, 0);
}

#ifdef CONFIG_SUSPEND
static struct mc_request *suspend_request;
/*
 * The task that runs pm_suspend() for suspend_request: set after the request
 * is claimed, and cleared before it is released.
 */
static struct task_struct *suspend_requester;
/* A wake arrived while the host's suspend request was in progress. */
static bool suspend_woken;
/* The wake requests answered so far; only a change between two reads counts. */
static atomic_t mconsole_wakes = ATOMIC_INIT(0);

/*
 * Called in the interrupt for each request that needs a process.  Such
 * requests run one after the other, so a suspend can wait behind another
 * (a sync that is stuck, a trim) while the host's wake arrives; the stamp is
 * how mconsole_suspend() tells that wake from one sent before the request.
 */
void mconsole_stamp_request(struct mc_request *req)
{
	req->wakes = atomic_read(&mconsole_wakes);
}

/*
 * Record a wake in the count and then in the suspend under way, if any.
 * mconsole_suspend() claims suspend_request and then reads the count, so a
 * wake that misses the claim is seen in the count, and one that misses the
 * count finds the claim.
 */
static void mconsole_note_wake(void)
{
	atomic_inc(&mconsole_wakes);
	smp_mb__after_atomic();
	if (READ_ONCE(suspend_request) != NULL)
		WRITE_ONCE(suspend_woken, true);
}

/* Whether the host woke the guest after it sent this request. */
static bool mconsole_overtaken(const struct mc_request *req)
{
	return atomic_read(&mconsole_wakes) != req->wakes;
}

/*
 * The host's suspend is answered once the guest has reached the sleep
 * boundary, after the PM core's own sync, which it does only while
 * sync_on_suspend is set (pm_suspend_synced()).  "suspended, synced" says
 * that sync returned for this suspend; "suspended, not synced" says there was
 * none.  Tasks are frozen after the sync, so a write between the two is not
 * covered.
 *
 * Only the task that runs the request's pm_suspend() states it.  The request
 * is claimed before that task has the PM transition mutex, so a suspend the
 * guest began earlier can enter first and find the request: its sync may
 * predate the host's request and say nothing of what the host asked, so it
 * answers "suspended", as does a kernel without this statement, which the
 * host takes as nothing confirmed.  The console runs its requests one after
 * the other and clears the requester before it releases the request, so a
 * stale requester never meets a later request.
 */
void um_suspend_notify_entered(void)
{
	struct mc_request *req = xchg(&suspend_request, NULL);

	if (req == NULL)
		return;
	if (READ_ONCE(suspend_requester) != current)
		mconsole_reply(req, "suspended", 0, 0);
	else
		mconsole_reply(req, pm_suspend_synced() ?
			       "suspended, synced" : "suspended, not synced",
			       0, 0);
}

int um_suspend_wake_requested(void)
{
	return READ_ONCE(suspend_woken);
}

/*
 * Whether the suspend under way, or about to begin, is the host's: from its
 * request until the guest has entered the suspend and replied.
 */
int um_suspend_host_requested(void)
{
	return READ_ONCE(suspend_request) != NULL;
}

/*
 * The PM core gives a suspend up with -EBUSY when something gets in its way,
 * typically a wake source of the guest's own, such as an RTC alarm, that
 * fired while the suspend was being entered.  The host still wants the guest
 * suspended, and a new suspend discards the wakeups signaled before it
 * began, so the request enters it again, a few times at most.  The host's
 * own wake ends the request instead, and so does any other failure.  A wake
 * the host sent after the request arrived ends it as well, even if it has not
 * begun: it fails as a woken suspend does, without suspending the guest.
 */
#define MCONSOLE_SUSPEND_RETRIES 3
#define MCONSOLE_SUSPEND_RETRY_MS 50

void mconsole_suspend(struct mc_request *req)
{
	struct mc_request *pending;
	char response[64];
	int retries = 0;
	int error = -EBUSY;

	if (cmpxchg(&suspend_request, NULL, req) != NULL) {
		mconsole_reply(req, "Suspend already in progress", 1, 0);
		return;
	}
	/*
	 * A suspend that waited behind another request is stale when the host
	 * has woken the guest since it asked: the wake could mark only the
	 * suspend under way, and the host has since given this one up, so it
	 * must not put the guest to sleep when its turn comes.  The wake and
	 * the claim of suspend_request above each come first for the other, so
	 * one of them sees it, in whichever order the requests run.
	 */
	if (!mconsole_overtaken(req)) {
		WRITE_ONCE(suspend_requester, current);
		error = pm_suspend(PM_SUSPEND_MEM);
		while (error == -EBUSY && retries++ < MCONSOLE_SUSPEND_RETRIES &&
		       !READ_ONCE(suspend_woken) &&
		       READ_ONCE(suspend_request) != NULL) {
			msleep(MCONSOLE_SUSPEND_RETRY_MS);
			/*
			 * A suspend of the guest's own may have taken the
			 * request at its entry meanwhile, and the host has its
			 * answer: another suspend would put the guest to sleep
			 * with nobody waiting to wake it.
			 */
			if (READ_ONCE(suspend_woken) ||
			    READ_ONCE(suspend_request) == NULL)
				break;
			error = pm_suspend(PM_SUSPEND_MEM);
		}
	}
	WRITE_ONCE(suspend_requester, NULL);
	pending = xchg(&suspend_request, NULL);
	WRITE_ONCE(suspend_woken, false);
	if (pending == NULL)
		return;
	snprintf(response, sizeof(response), "Suspend failed: %d", error);
	mconsole_reply(pending, response, 1, 0);
}

void mconsole_wake(struct mc_request *req)
{
	/*
	 * Until the suspend has stopped interrupts, this request is answered
	 * here rather than left on the console to end the sleep.  It ends the
	 * suspend anyway, whether the host or the guest started it: as a
	 * wakeup, it aborts a suspend at the PM core's next check from the
	 * moment that suspend began, file system sync included.  A suspend the
	 * host asked for might not have begun yet, or wait behind a request
	 * that is stuck, so it also does not sleep after a wake that arrived
	 * since the request: the count of wakes tells mconsole_suspend().  A
	 * guest that is not suspending only answers: its next suspend discards
	 * the wakeup.
	 */
	mconsole_note_wake();
	pm_system_wakeup();
	mconsole_reply(req, "running", 0, 0);
}
#else
void mconsole_stamp_request(struct mc_request *req)
{
}

void um_suspend_notify_entered(void)
{
}

int um_suspend_wake_requested(void)
{
	return 0;
}

int um_suspend_host_requested(void)
{
	return 0;
}

void mconsole_suspend(struct mc_request *req)
{
	mconsole_reply(req, "System suspend is not configured", 1, 0);
}

void mconsole_wake(struct mc_request *req)
{
	mconsole_reply(req, "running", 0, 0);
}
#endif

void mconsole_stop(struct mc_request *req)
{
	block_signals();
	os_set_fd_block(req->originating_fd, 1);
	mconsole_reply(req, "stopped", 0, 0);
	for (;;) {
		if (!mconsole_get_request(req->originating_fd, req))
			continue;
		if (req->cmd->handler == mconsole_go)
			break;
		if (req->cmd->handler == mconsole_stop) {
			mconsole_reply(req, "Already stopped", 1, 0);
			continue;
		}
		if (req->cmd->handler == mconsole_sysrq) {
			struct pt_regs *old_regs;
			old_regs = set_irq_regs((struct pt_regs *)&req->regs);
			mconsole_sysrq(req);
			set_irq_regs(old_regs);
			continue;
		}
		(*req->cmd->handler)(req);
	}
	os_set_fd_block(req->originating_fd, 0);
	mconsole_reply(req, "", 0, 0);
	unblock_signals();
}

static DEFINE_SPINLOCK(mc_devices_lock);
static LIST_HEAD(mconsole_devices);

void mconsole_register_dev(struct mc_device *new)
{
	spin_lock(&mc_devices_lock);
	BUG_ON(!list_empty(&new->list));
	list_add(&new->list, &mconsole_devices);
	spin_unlock(&mc_devices_lock);
}

static struct mc_device *mconsole_find_dev(char *name)
{
	struct list_head *ele;
	struct mc_device *dev;

	list_for_each(ele, &mconsole_devices) {
		dev = list_entry(ele, struct mc_device, list);
		if (!strncmp(name, dev->name, strlen(dev->name)))
			return dev;
	}
	return NULL;
}

#define UNPLUGGED_PER_PAGE \
	((PAGE_SIZE - sizeof(struct list_head)) / sizeof(unsigned long))

struct unplugged_pages {
	struct list_head list;
	void *pages[UNPLUGGED_PER_PAGE];
};

static DEFINE_MUTEX(plug_mem_mutex);
static unsigned long long unplugged_pages_count;
static LIST_HEAD(unplugged_pages);
static int unplug_index = UNPLUGGED_PER_PAGE;

static int mem_config(char *str, char **error_out)
{
	unsigned long long diff;
	int err = -EINVAL, i, add;
	char *ret;

	if (str[0] != '=') {
		*error_out = "Expected '=' after 'mem'";
		goto out;
	}

	str++;
	if (str[0] == '-')
		add = 0;
	else if (str[0] == '+') {
		add = 1;
	}
	else {
		*error_out = "Expected increment to start with '-' or '+'";
		goto out;
	}

	str++;
	diff = memparse(str, &ret);
	if (*ret != '\0') {
		*error_out = "Failed to parse memory increment";
		goto out;
	}

	diff /= PAGE_SIZE;

	mutex_lock(&plug_mem_mutex);
	for (i = 0; i < diff; i++) {
		struct unplugged_pages *unplugged;
		void *addr;

		if (add) {
			if (list_empty(&unplugged_pages))
				break;

			unplugged = list_entry(unplugged_pages.next,
					       struct unplugged_pages, list);
			if (unplug_index > 0)
				addr = unplugged->pages[--unplug_index];
			else {
				list_del(&unplugged->list);
				addr = unplugged;
				unplug_index = UNPLUGGED_PER_PAGE;
			}

			free_page((unsigned long) addr);
			unplugged_pages_count--;
		}
		else {
			struct page *page;

			page = alloc_page(GFP_ATOMIC);
			if (page == NULL)
				break;

			unplugged = page_address(page);
			if (unplug_index == UNPLUGGED_PER_PAGE) {
				list_add(&unplugged->list, &unplugged_pages);
				unplug_index = 0;
			}
			else {
				struct list_head *entry = unplugged_pages.next;
				addr = unplugged;

				unplugged = list_entry(entry,
						       struct unplugged_pages,
						       list);
				err = os_drop_memory(addr, PAGE_SIZE);
				if (err) {
					printk(KERN_ERR "Failed to release "
					       "memory - errno = %d\n", err);
					*error_out = "Failed to release memory";
					goto out_unlock;
				}
				unplugged->pages[unplug_index++] = addr;
			}

			unplugged_pages_count++;
		}
	}

	err = 0;
out_unlock:
	mutex_unlock(&plug_mem_mutex);
out:
	return err;
}

static int mem_get_config(char *name, char *str, int size, char **error_out)
{
	char buf[sizeof("18446744073709551615")];
	int len = 0;

	sprintf(buf, "%ld", uml_physmem);
	CONFIG_CHUNK(str, size, len, buf, 1);

	return len;
}

static int mem_id(char **str, int *start_out, int *end_out)
{
	*start_out = 0;
	*end_out = 0;

	return 0;
}

static int mem_remove(int n, char **error_out)
{
	*error_out = "Memory doesn't support the remove operation";
	return -EBUSY;
}

static struct mc_device mem_mc = {
	.list		= LIST_HEAD_INIT(mem_mc.list),
	.name		= "mem",
	.config		= mem_config,
	.get_config	= mem_get_config,
	.id		= mem_id,
	.remove		= mem_remove,
};

static int __init mem_mc_init(void)
{
	if (can_drop_memory())
		mconsole_register_dev(&mem_mc);
	else printk(KERN_ERR "Can't release memory to the host - memory "
		    "hotplug won't be supported\n");
	return 0;
}

__initcall(mem_mc_init);

#define CONFIG_BUF_SIZE 64

static void mconsole_get_config(int (*get_config)(char *, char *, int,
						  char **),
				struct mc_request *req, char *name)
{
	char default_buf[CONFIG_BUF_SIZE], *error, *buf;
	int n, size;

	if (get_config == NULL) {
		mconsole_reply(req, "No get_config routine defined", 1, 0);
		return;
	}

	error = NULL;
	size = ARRAY_SIZE(default_buf);
	buf = default_buf;

	while (1) {
		n = (*get_config)(name, buf, size, &error);
		if (error != NULL) {
			mconsole_reply(req, error, 1, 0);
			goto out;
		}

		if (n <= size) {
			mconsole_reply(req, buf, 0, 0);
			goto out;
		}

		if (buf != default_buf)
			kfree(buf);

		size = n;
		buf = kmalloc(size, GFP_KERNEL);
		if (buf == NULL) {
			mconsole_reply(req, "Failed to allocate buffer", 1, 0);
			return;
		}
	}
 out:
	if (buf != default_buf)
		kfree(buf);
}

void mconsole_config(struct mc_request *req)
{
	struct mc_device *dev;
	char *ptr = req->request.data, *name, *error_string = "";
	int err;

	ptr += strlen("config");
	ptr = skip_spaces(ptr);
	dev = mconsole_find_dev(ptr);
	if (dev == NULL) {
		mconsole_reply(req, "Bad configuration option", 1, 0);
		return;
	}

	name = &ptr[strlen(dev->name)];
	ptr = name;
	while ((*ptr != '=') && (*ptr != '\0'))
		ptr++;

	if (*ptr == '=') {
		err = (*dev->config)(name, &error_string);
		mconsole_reply(req, error_string, err, 0);
	}
	else mconsole_get_config(dev->get_config, req, name);
}

void mconsole_remove(struct mc_request *req)
{
	struct mc_device *dev;
	char *ptr = req->request.data, *err_msg = "";
	char error[256];
	int err, start, end, n;

	ptr += strlen("remove");
	ptr = skip_spaces(ptr);
	dev = mconsole_find_dev(ptr);
	if (dev == NULL) {
		mconsole_reply(req, "Bad remove option", 1, 0);
		return;
	}

	ptr = &ptr[strlen(dev->name)];

	err = 1;
	n = (*dev->id)(&ptr, &start, &end);
	if (n < 0) {
		err_msg = "Couldn't parse device number";
		goto out;
	}
	else if ((n < start) || (n > end)) {
		sprintf(error, "Invalid device number - must be between "
			"%d and %d", start, end);
		err_msg = error;
		goto out;
	}

	err_msg = NULL;
	err = (*dev->remove)(n, &err_msg);
	switch(err) {
	case 0:
		err_msg = "";
		break;
	case -ENODEV:
		if (err_msg == NULL)
			err_msg = "Device doesn't exist";
		break;
	case -EBUSY:
		if (err_msg == NULL)
			err_msg = "Device is currently open";
		break;
	default:
		break;
	}
out:
	mconsole_reply(req, err_msg, err, 0);
}

struct mconsole_output {
	struct list_head list;
	struct mc_request *req;
};

static DEFINE_SPINLOCK(client_lock);
static LIST_HEAD(clients);
static char console_buf[MCONSOLE_MAX_DATA] __nonstring;

static void console_write(struct console *console, const char *string,
			  unsigned int len)
{
	struct list_head *ele;
	unsigned long flags;
	int n;

	if (list_empty(&clients))
		return;

	/*
	 * An entry lives on the stack of a with_console() that may run on
	 * another CPU, so only client_lock keeps it there while the walk
	 * replies to it. A CPU that an oops or a panic stopped may hold the
	 * lock; the console then writes nothing rather than wait for it.
	 */
	if (oops_in_progress) {
		if (!spin_trylock_irqsave(&client_lock, flags))
			return;
	} else {
		spin_lock_irqsave(&client_lock, flags);
	}

	while (len > 0) {
		n = min((size_t) len, ARRAY_SIZE(console_buf));
		memcpy(console_buf, string, n);
		string += n;
		len -= n;

		list_for_each(ele, &clients) {
			struct mconsole_output *entry;

			entry = list_entry(ele, struct mconsole_output, list);
			mconsole_reply_len(entry->req, console_buf, n, 0, 1);
		}
	}

	spin_unlock_irqrestore(&client_lock, flags);
}

static struct console mc_console = { .name	= "mc",
				     .write	= console_write,
				     .flags	= CON_ENABLED,
				     .index	= -1 };

static int mc_add_console(void)
{
	register_console(&mc_console);
	return 0;
}

late_initcall(mc_add_console);

/*
 * Run @proc, sending the client what the kernel prints meanwhile, then end
 * with a final reply that names the command and what @proc returned: "<name>
 * ok", or "<name> disabled" or "<name> failed" as an error. The client keys
 * on that reply, not on the printed text: a console may print the text after
 * the final reply, from another CPU, or not at all.
 */
static void with_console(struct mc_request *req, int (*proc)(void *),
			 void *arg, const char *name)
{
	struct mconsole_output entry;
	char status[64];
	unsigned long flags;
	int result;

	entry.req = req;
	spin_lock_irqsave(&client_lock, flags);
	list_add(&entry.list, &clients);
	spin_unlock_irqrestore(&client_lock, flags);

	result = (*proc)(arg);

	/* No console text follows the final reply. */
	spin_lock_irqsave(&client_lock, flags);
	list_del(&entry.list);
	spin_unlock_irqrestore(&client_lock, flags);

	snprintf(status, sizeof(status), "%s %s", name,
		 !result ? "ok" : result == -EPERM ? "disabled" : "failed");
	mconsole_reply(req, status, result != 0, 0);
}

#ifdef CONFIG_MAGIC_SYSRQ

#include <linux/sysrq.h>

static int sysrq_proc(void *arg)
{
	char *op = arg;

	return handle_sysrq_result(*op);
}

void mconsole_sysrq(struct mc_request *req)
{
	char *ptr = req->request.data;
	char name[sizeof("sysrq ?")];

	ptr += strlen("sysrq");
	ptr = skip_spaces(ptr);

	/*
	 * With 'b', the system will shut down without a chance to reply,
	 * so in this case, we reply first.
	 */
	if (*ptr == 'b')
		mconsole_reply(req, "", 0, 0);

	snprintf(name, sizeof(name), "sysrq %c", *ptr ? *ptr : '?');
	with_console(req, sysrq_proc, ptr, name);
}
#else
void mconsole_sysrq(struct mc_request *req)
{
	mconsole_reply(req, "Sysrq not compiled in", 1, 0);
}
#endif

static int stack_proc(void *arg)
{
	struct task_struct *task = arg;

	show_stack(task, NULL, KERN_INFO);
	return 0;
}

/*
 * Mconsole stack trace
 *  Added by Allan Graves, Jeff Dike
 *  Dumps a stacks registers to the linux console.
 *  Usage stack <pid>.
 */
void mconsole_stack(struct mc_request *req)
{
	char *ptr = req->request.data;
	int pid_requested= -1;
	struct task_struct *to = NULL;

	/*
	 * Would be nice:
	 * 1) Send showregs output to mconsole.
	 * 2) Add a way to stack dump all pids.
	 */

	ptr += strlen("stack");
	ptr = skip_spaces(ptr);

	/*
	 * Should really check for multiple pids or reject bad args here
	 */
	/* What do the arguments in mconsole_reply mean? */
	if (sscanf(ptr, "%d", &pid_requested) == 0) {
		mconsole_reply(req, "Please specify a pid", 1, 0);
		return;
	}

	to = find_task_by_pid_ns(pid_requested, &init_pid_ns);
	if ((to == NULL) || (pid_requested == 0)) {
		mconsole_reply(req, "Couldn't find that pid", 1, 0);
		return;
	}
	with_console(req, stack_proc, to, "stack");
}

void mconsole_trim(struct mc_request *req)
{
	char *ptr = skip_spaces(req->request.data + strlen("trim"));
	struct page_cache_trim_pass pass;
	char reply[128];

	if (sysfs_streq(ptr, "on") || sysfs_streq(ptr, "off")) {
		page_cache_trim_enable(sysfs_streq(ptr, "on"));
		mconsole_reply(req, ptr, 0, 0);
	} else if (sysfs_streq(ptr, "once")) {
		page_cache_trim_now(&pass);
		snprintf(reply, sizeof(reply),
			 "trimmed %lu KiB in %u ms, compacted in %u ms, released %lu KiB in %u ms",
			 pass.trimmed_kib, pass.reclaim_ms, pass.compact_ms,
			 pass.released_kib, pass.release_ms);
		mconsole_reply(req, reply, 0, 0);
	} else {
		mconsole_reply(req, "Usage: trim on|off|once", 1, 0);
	}
}

struct mconsole_sync {
	struct work_struct work;
	struct mc_request req;
};

static void mconsole_sync_work(struct work_struct *work)
{
	struct mconsole_sync *sync =
		container_of(work, struct mconsole_sync, work);
	ktime_t start = ktime_get();
	char reply[32];

	ksys_sync();
	snprintf(reply, sizeof(reply), "synced in %lld ms",
		 ktime_ms_delta(ktime_get(), start));
	mconsole_reply(&sync->req, reply, 0, 0);
	kfree(sync);
}

/*
 * Write every file system and block device back, as sync(2) does, and reply
 * once that has returned.  The host asks before it stops running the guest, to
 * have the guest's dirty pages in its hands.  SysRq 's' only starts the
 * writeback and is refused while the SysRq mask is off; this does neither.
 *
 * The sync runs on a work item of its own, so one that has to wait, for a
 * block device the host holds while its disk is full or for a FUSE daemon
 * that does not answer, delays no other console request.  It sends no reply
 * until it has returned, and the host bounds its own wait.  The reply says
 * the pass returned.  sync(2) reports no I/O error, so one that a file
 * system lost is not reported either.
 */
void mconsole_sync(struct mc_request *req)
{
	struct mconsole_sync *sync = kmalloc(sizeof(*sync), GFP_KERNEL);

	if (sync == NULL) {
		mconsole_reply(req, "Out of memory", 1, 0);
		return;
	}
	sync->req = *req;
	INIT_WORK(&sync->work, mconsole_sync_work);
	queue_work(system_unbound_wq, &sync->work);
}

static int __init mount_proc(void)
{
	struct file_system_type *proc_fs_type;
	struct vfsmount *mnt;

	proc_fs_type = get_fs_type("proc");
	if (!proc_fs_type)
		return -ENODEV;

	mnt = kern_mount(proc_fs_type);
	put_filesystem(proc_fs_type);
	if (IS_ERR(mnt))
		return PTR_ERR(mnt);

	proc_mnt = mnt;
	return 0;
}

/*
 * Changed by mconsole_setup, which is __setup, and called before SMP is
 * active.
 */
static char *notify_socket = NULL;

static int __init mconsole_init(void)
{
	/* long to avoid size mismatch warnings from gcc */
	long sock;
	int err;
	char file[UNIX_PATH_MAX];

	mount_proc();

	if (umid_file_name("mconsole", file, sizeof(file)))
		return -1;
	snprintf(mconsole_socket_name, sizeof(file), "%s", file);

	sock = os_create_unix_socket(file, sizeof(file), 1);
	if (sock < 0) {
		printk(KERN_ERR "Failed to initialize management console\n");
		return 1;
	}
	if (os_set_fd_block(sock, 0))
		goto out;

	register_reboot_notifier(&reboot_notifier);

	err = um_request_irq(MCONSOLE_IRQ, sock, IRQ_READ, mconsole_interrupt,
			     IRQF_SHARED, "mconsole", (void *)sock);
	if (err < 0) {
		printk(KERN_ERR "Failed to get IRQ for management console\n");
		goto out;
	}
#ifdef CONFIG_SUSPEND
	err = irq_set_irq_wake(MCONSOLE_IRQ, 1);
	if (err < 0) {
		printk(KERN_ERR "Failed to make management console a wake source\n");
		um_free_irq(MCONSOLE_IRQ, (void *)sock);
		goto out;
	}
#endif

	if (notify_socket != NULL) {
		notify_socket = kstrdup(notify_socket, GFP_KERNEL);
		if (notify_socket != NULL)
			mconsole_notify(notify_socket, MCONSOLE_SOCKET,
					mconsole_socket_name,
					strlen(mconsole_socket_name) + 1);
		else printk(KERN_ERR "mconsole_setup failed to strdup "
			    "string\n");
	}

	printk(KERN_INFO "mconsole (version %d) initialized on %s\n",
	       MCONSOLE_VERSION, mconsole_socket_name);
	return 0;

 out:
	os_close_file(sock);
	return 1;
}

__initcall(mconsole_init);

static ssize_t mconsole_proc_write(struct file *file,
		const char __user *buffer, size_t count, loff_t *pos)
{
	char *buf;

	buf = memdup_user_nul(buffer, count);
	if (IS_ERR(buf))
		return PTR_ERR(buf);

	mconsole_notify(notify_socket, MCONSOLE_USER_NOTIFY, buf, count);
	kfree(buf);
	return count;
}

static const struct proc_ops mconsole_proc_ops = {
	.proc_write	= mconsole_proc_write,
	.proc_lseek	= noop_llseek,
};

static int create_proc_mconsole(void)
{
	struct proc_dir_entry *ent;

	if (notify_socket == NULL)
		return 0;

	ent = proc_create("mconsole", 0200, NULL, &mconsole_proc_ops);
	if (ent == NULL) {
		printk(KERN_INFO "create_proc_mconsole : proc_create failed\n");
		return 0;
	}
	return 0;
}

static DEFINE_SPINLOCK(notify_spinlock);

void lock_notify(void)
{
	spin_lock(&notify_spinlock);
}

void unlock_notify(void)
{
	spin_unlock(&notify_spinlock);
}

__initcall(create_proc_mconsole);

#define NOTIFY "notify:"

static int mconsole_setup(char *str)
{
	if (!strncmp(str, NOTIFY, strlen(NOTIFY))) {
		str += strlen(NOTIFY);
		notify_socket = str;
	}
	else printk(KERN_ERR "mconsole_setup : Unknown option - '%s'\n", str);
	return 1;
}

__setup("mconsole=", mconsole_setup);

__uml_help(mconsole_setup,
"mconsole=notify:<socket>\n"
"    Requests that the mconsole driver send a message to the named Unix\n"
"    socket containing the name of the mconsole socket.  This also serves\n"
"    to notify outside processes when UML has booted far enough to respond\n"
"    to mconsole requests.\n\n"
);

static int notify_panic(struct notifier_block *self, unsigned long unused1,
			void *ptr)
{
	char *message = ptr;

	if (notify_socket == NULL)
		return 0;

	mconsole_notify(notify_socket, MCONSOLE_PANIC, message,
			strlen(message) + 1);
	return NOTIFY_DONE;
}

static struct notifier_block panic_exit_notifier = {
	.notifier_call	= notify_panic,
	.priority	= INT_MAX, /* run as soon as possible */
};

static int add_notifier(void)
{
	atomic_notifier_chain_register(&panic_notifier_list,
			&panic_exit_notifier);
	return 0;
}

__initcall(add_notifier);

char *mconsole_notify_socket(void)
{
	return notify_socket;
}

EXPORT_SYMBOL(mconsole_notify_socket);
