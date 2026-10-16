// SPDX-License-Identifier: GPL-2.0
/*
 * VNC keyboard and absolute-pointer input passed directly from the Darwin
 * host frontend over an inherited datagram socket.
 */

#include <linux/init.h>
#include <linux/input.h>
#include <linux/interrupt.h>
#include <linux/kernel.h>
#include <linux/suspend.h>
#include <linux/types.h>
#include <linux/byteorder/generic.h>

#include <init.h>
#include <irq_kern.h>
#include <os.h>

struct uml_vnc_input_event {
	__le16 type;
	__le16 code;
	__le32 value;
} __packed;

static int input_fd = -1;
static int input_irq = -1;
static struct input_dev *keyboard;
static struct input_dev *pointer;

static int __init vnc_input_setup(char *value)
{
	if (kstrtoint(value, 10, &input_fd) || input_fd < 0) {
		pr_err("uml_vnc_input: invalid descriptor '%s'\n", value);
		input_fd = -1;
	}
	return 1;
}
__setup("uml_vnc_input.fd=", vnc_input_setup);

static void deliver_event(const struct uml_vnc_input_event *wire)
{
	const unsigned int type = le16_to_cpu(wire->type);
	const unsigned int code = le16_to_cpu(wire->code);
	const int value = (s32)le32_to_cpu(wire->value);

	if (type == EV_SYN) {
		input_sync(keyboard);
		input_sync(pointer);
	} else if (IS_ENABLED(CONFIG_UML_VNC_INPUT_TOUCHSCREEN) &&
		   (type == EV_REL || (type == EV_KEY && code >= BTN_MISC))) {
		/*
		 * A touchscreen reports only contacts. Current frontends send
		 * BTN_TOUCH; a primary click from an older one becomes a
		 * contact, and other buttons and the wheel are discarded.
		 */
		if (type == EV_KEY && (code == BTN_TOUCH || code == BTN_LEFT))
			input_event(pointer, EV_KEY, BTN_TOUCH, value);
	} else if (type == EV_ABS || type == EV_REL ||
		   (type == EV_KEY && code >= BTN_MISC)) {
		input_event(pointer, type, code, value);
		if (type == EV_KEY && code == BTN_LEFT)
			input_event(pointer, EV_KEY, BTN_TOUCH, value);
	} else {
		input_event(keyboard, type, code, value);
	}
}

static irqreturn_t vnc_input_interrupt(int irq, void *data)
{
	struct uml_vnc_input_event events[16];
	bool handled = false;
	int bytes;
	int index;

	(void)irq;
	(void)data;
	for (;;) {
		bytes = os_read_file(input_fd, events, sizeof(events));
		if (bytes <= 0)
			break;
		handled = true;
		if (bytes % sizeof(events[0])) {
			pr_warn_ratelimited(
				"uml_vnc_input: malformed event datagram (%d bytes)\n",
				bytes);
			continue;
		}
		for (index = 0; index < bytes / sizeof(events[0]); ++index)
			deliver_event(&events[index]);
	}
	/* Input that arrives while a suspend is under way ends it. */
	if (handled)
		pm_system_wakeup();
	return handled ? IRQ_HANDLED : IRQ_NONE;
}

static void configure_keyboard(struct input_dev *device)
{
	unsigned int code;

	device->name = "Darwin UML VNC Keyboard";
	device->phys = "uml/vnc/input0";
	device->id.bustype = BUS_VIRTUAL;
	for (code = KEY_ESC; code < BTN_MISC; ++code)
		input_set_capability(device, EV_KEY, code);
}

static void configure_pointer(struct input_dev *device)
{
	device->name = IS_ENABLED(CONFIG_UML_VNC_INPUT_TOUCHSCREEN) ?
		"Darwin UML Touchscreen" : "Darwin UML VNC Tablet";
	device->phys = "uml/vnc/input1";
	device->id.bustype = BUS_VIRTUAL;
	/*
	 * Android's EventHub only recognises an absolute device when it reports
	 * BTN_TOUCH together with ABS_X and ABS_Y. A bare INPUT_PROP_POINTER
	 * tablet matches none of its classification rules, so it is dropped
	 * before InputReader ever opens it and the guest sees no pointer at all.
	 * INPUT_PROP_DIRECT then selects TouchInputMapper's direct mode, which
	 * maps the absolute range straight onto the display - exactly what a
	 * host window pointer already is. The mouse buttons stay so a click is
	 * still reported as the primary button.
	 */
	__set_bit(INPUT_PROP_DIRECT, device->propbit);
	input_set_capability(device, EV_KEY, BTN_TOUCH);
	/*
	 * Android and its recovery enter pointer mode for a device that also
	 * reports mouse buttons, so a touchscreen-only kernel offers none.
	 */
	if (!IS_ENABLED(CONFIG_UML_VNC_INPUT_TOUCHSCREEN)) {
		input_set_capability(device, EV_KEY, BTN_LEFT);
		input_set_capability(device, EV_KEY, BTN_MIDDLE);
		input_set_capability(device, EV_KEY, BTN_RIGHT);
		input_set_capability(device, EV_REL, REL_WHEEL);
		input_set_capability(device, EV_REL, REL_HWHEEL);
	}
	input_set_abs_params(device, ABS_X, 0, 32767, 0, 0);
	input_set_abs_params(device, ABS_Y, 0, 32767, 0, 0);
}

static int __init vnc_input_init(void)
{
	int error;

	if (input_fd < 0)
		return 0;
	error = os_set_fd_block(input_fd, 0);
	if (error)
		return error;

	keyboard = input_allocate_device();
	pointer = input_allocate_device();
	if (!keyboard || !pointer) {
		error = -ENOMEM;
		goto free_devices;
	}
	configure_keyboard(keyboard);
	configure_pointer(pointer);

	error = input_register_device(keyboard);
	if (error)
		goto free_devices;
	error = input_register_device(pointer);
	if (error) {
		input_free_device(pointer);
		pointer = NULL;
		goto unregister_keyboard;
	}

	input_irq = um_request_irq(UM_IRQ_ALLOC, input_fd, IRQ_READ,
				   vnc_input_interrupt, 0,
				   "uml-vnc-input", keyboard);
	if (input_irq < 0) {
		error = input_irq;
		goto unregister_pointer;
	}
	/*
	 * The host's keyboard and screen are the guest's own, so their input
	 * wakes a suspended guest as a laptop's keyboard does.
	 */
	error = irq_set_irq_wake(input_irq, 1);
	if (error)
		pr_warn("uml_vnc_input: input cannot wake the guest: %d\n",
			error);
	pr_info("uml_vnc_input: registered keyboard and %s at fd=%d\n",
		IS_ENABLED(CONFIG_UML_VNC_INPUT_TOUCHSCREEN) ?
		"touchscreen" : "tablet", input_fd);
	return 0;

unregister_pointer:
	input_unregister_device(pointer);
	pointer = NULL;
unregister_keyboard:
	input_unregister_device(keyboard);
	keyboard = NULL;
	return error;
free_devices:
	input_free_device(pointer);
	input_free_device(keyboard);
	pointer = NULL;
	keyboard = NULL;
	return error;
}
device_initcall(vnc_input_init);

static void vnc_input_cleanup(void)
{
	if (input_irq >= 0) {
		um_free_irq(input_irq, keyboard);
		input_irq = -1;
	}
	if (pointer) {
		input_unregister_device(pointer);
		pointer = NULL;
	}
	if (keyboard) {
		input_unregister_device(keyboard);
		keyboard = NULL;
	}
	if (input_fd >= 0) {
		os_close_file(input_fd);
		input_fd = -1;
	}
}
__uml_exitcall(vnc_input_cleanup);
