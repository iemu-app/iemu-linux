/* SPDX-License-Identifier: GPL-2.0 */
#ifndef __UM_HOST_PARAMS_H
#define __UM_HOST_PARAMS_H

/*
 * Host-private boot parameters. The host passes "hostpriv.NAME=VALUE", or
 * "hostpriv.NAME" for the value "1", on the UML command line; the kernel takes
 * them off before it assembles its command line, so the guest never sees them.
 * um_host_param() returns the last value given for NAME, or NULL when the host
 * gave none.
 */
const char *um_host_param(const char *name);

#endif
