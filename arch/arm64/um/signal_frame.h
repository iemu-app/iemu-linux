/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _UM_ARM64_SIGNAL_FRAME_H
#define _UM_ARM64_SIGNAL_FRAME_H

#include <linux/signal.h>
#include <linux/types.h>
#include <asm/ucontext.h>

/* Native arm64's struct rt_sigframe. */
struct uml_arm64_rt_sigframe {
	struct siginfo info;
	struct ucontext uc;
};

/* As on native arm64, a frame record above the signal frame links the
 * handler's frame chain to the interrupted context.
 */
struct uml_arm64_frame_record {
	u64 fp;
	u64 lr;
};

#endif
