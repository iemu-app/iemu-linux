// SPDX-License-Identifier: GPL-2.0

#include <init.h>
#include <kern_util.h>
#include <os.h>
#include <unistd.h>

#include "bridge.h"

int os_num_processors(void)
{
	long count = sysconf(_SC_NPROCESSORS_ONLN);

	return count > 0 ? (int)count : 1;
}

void os_early_checks(void)
{
}

void os_check_bugs(void)
{
}

void check_host_supports_tls(int *supports_tls, int *tls_min)
{
	*supports_tls = 1;
	*tls_min = 0;
}

void get_host_cpu_features(void (*flags_helper)(char *),
			   void (*cache_helper)(char *))
{
	/* arm64 /proc/cpuinfo names the AT_HWCAP and AT_HWCAP2 bits itself, so
	 * this host reports no feature line, only its cache line. */
	char cache[] = "cache_alignment\t: 64";

	(void)flags_helper;
	cache_helper(cache);
}

const char *os_guest_cpu_model_name(void)
{
	return darwin_uml_guest_cpu_model_name();
}

int parse_iomem(char *string, int *add)
{
	(void)string;
	*add = 0;
	os_warn("iomem= is not supported by the Darwin backend\n");
	return 1;
}
