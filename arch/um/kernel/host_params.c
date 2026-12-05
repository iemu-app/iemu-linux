// SPDX-License-Identifier: GPL-2.0
/*
 * Host-private boot parameters (asm/host_params.h): settings the host gives
 * its drivers that the guest must not see. They are taken off the arguments
 * before linux_main() assembles the kernel command line, so neither
 * /proc/cmdline, the boot log, bootconfig nor init's arguments and
 * environment carry them; only a driver that asks for one by name learns its
 * value.
 */

#include <linux/cache.h>
#include <linux/export.h>
#include <linux/init.h>
#include <linux/string.h>
#include <asm/host_params.h>
#include <init.h>
#include <os.h>

#define UM_HOST_PARAMS 16
#define UM_HOST_PARAM_NAME 32
#define UM_HOST_PARAM_VALUE 64

struct um_host_param {
	char name[UM_HOST_PARAM_NAME];
	char value[UM_HOST_PARAM_VALUE];
};

static struct um_host_param um_host_params[UM_HOST_PARAMS] __ro_after_init;
static unsigned int um_host_param_count __ro_after_init;

static struct um_host_param *um_host_param_find(const char *name)
{
	unsigned int i;

	for (i = 0; i < um_host_param_count; i++)
		if (!strcmp(um_host_params[i].name, name))
			return &um_host_params[i];
	return NULL;
}

const char *um_host_param(const char *name)
{
	const struct um_host_param *param = um_host_param_find(name);

	return param ? param->value : NULL;
}
EXPORT_SYMBOL_GPL(um_host_param);

static int __init um_host_param_setup(char *line, int *add)
{
	char name[UM_HOST_PARAM_NAME];
	struct um_host_param *param;
	const char *equals = strchr(line, '=');
	const char *value = equals ? equals + 1 : "1";
	size_t length = equals ? equals - line : strlen(line);

	/* Whatever happens to it, the parameter never reaches the guest. */
	*add = 0;
	if (!length || length >= sizeof(name) ||
	    strlen(value) >= UM_HOST_PARAM_VALUE) {
		/* The host's console only, never the guest's log. */
		os_warn("a host-private boot parameter is malformed and ignored\n");
		return 1;
	}
	memcpy(name, line, length);
	name[length] = '\0';

	param = um_host_param_find(name);
	if (!param) {
		if (um_host_param_count == UM_HOST_PARAMS) {
			os_warn("too many host-private boot parameters; one is ignored\n");
			return 1;
		}
		param = &um_host_params[um_host_param_count++];
		strscpy(param->name, name, sizeof(param->name));
	}
	strscpy(param->value, value, sizeof(param->value));
	return 1;
}

__uml_setup("hostpriv.", um_host_param_setup,
"hostpriv.NAME[=VALUE]\n"
"    A parameter for the host's drivers that the guest never sees: it is not\n"
"    part of the kernel command line. VALUE defaults to 1.\n\n"
);
