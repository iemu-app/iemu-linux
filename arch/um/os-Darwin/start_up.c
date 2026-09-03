// SPDX-License-Identifier: GPL-2.0

#include <init.h>
#include <kern_util.h>
#include <os.h>
#include <string.h>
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
	static const struct {
		unsigned int bit;
		const char *name;
	} advertised[] = {
		{ 0, "fp" },
		{ 1, "asimd" },
		{ 3, "aes" },
		{ 4, "pmull" },
		{ 5, "sha1" },
		{ 6, "sha2" },
		{ 7, "crc32" },
		{ 8, "atomics" },
		{ 17, "sha3" },
		{ 21, "sha512" },
	};
	const unsigned long hwcap = darwin_uml_guest_hwcap();
	char features[128] = "Features\t:";
	char cache[] = "cache_alignment\t: 64";
	unsigned int i;

	for (i = 0; i < sizeof(advertised) / sizeof(advertised[0]); ++i) {
		if (!(hwcap & (1UL << advertised[i].bit)))
			continue;
		strcat(features, " ");
		strcat(features, advertised[i].name);
	}

	flags_helper(features);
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
