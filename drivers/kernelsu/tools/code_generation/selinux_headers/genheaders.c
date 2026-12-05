// SPDX-License-Identifier: GPL-2.0
/*
 * SELinux's own header generator, built in the driver's directory so that
 * the driver's flask.h and av_permissions.h do not wait on security/selinux.
 */
#include "../../../../../security/selinux/genheaders.c"
