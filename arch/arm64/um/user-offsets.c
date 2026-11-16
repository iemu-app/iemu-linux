// SPDX-License-Identifier: GPL-2.0
#include <stddef.h>
#include <poll.h>
#include <sys/mman.h>
#include <mach/arm/thread_status.h>

#include <linux/kbuild.h>

#define DEFINE_LONGS(symbol, value) \
	COMMENT(#value " / sizeof(unsigned long)"); \
	DEFINE(symbol, (value) / sizeof(unsigned long))

/* Work around -Wmissing-prototypes for this assembly-offset generator. */
void foo(void);

void foo(void)
{
	DEFINE_LONGS(HOST_X0, offsetof(arm_thread_state64_t, __x[0]));
	DEFINE_LONGS(HOST_X1, offsetof(arm_thread_state64_t, __x[1]));
	DEFINE_LONGS(HOST_X2, offsetof(arm_thread_state64_t, __x[2]));
	DEFINE_LONGS(HOST_X3, offsetof(arm_thread_state64_t, __x[3]));
	DEFINE_LONGS(HOST_X4, offsetof(arm_thread_state64_t, __x[4]));
	DEFINE_LONGS(HOST_X5, offsetof(arm_thread_state64_t, __x[5]));
	DEFINE_LONGS(HOST_X6, offsetof(arm_thread_state64_t, __x[6]));
	DEFINE_LONGS(HOST_X7, offsetof(arm_thread_state64_t, __x[7]));
	DEFINE_LONGS(HOST_X8, offsetof(arm_thread_state64_t, __x[8]));
	DEFINE_LONGS(HOST_X9, offsetof(arm_thread_state64_t, __x[9]));
	DEFINE_LONGS(HOST_X10, offsetof(arm_thread_state64_t, __x[10]));
	DEFINE_LONGS(HOST_X11, offsetof(arm_thread_state64_t, __x[11]));
	DEFINE_LONGS(HOST_X12, offsetof(arm_thread_state64_t, __x[12]));
	DEFINE_LONGS(HOST_X13, offsetof(arm_thread_state64_t, __x[13]));
	DEFINE_LONGS(HOST_X14, offsetof(arm_thread_state64_t, __x[14]));
	DEFINE_LONGS(HOST_X15, offsetof(arm_thread_state64_t, __x[15]));
	DEFINE_LONGS(HOST_X16, offsetof(arm_thread_state64_t, __x[16]));
	DEFINE_LONGS(HOST_X17, offsetof(arm_thread_state64_t, __x[17]));
	DEFINE_LONGS(HOST_X18, offsetof(arm_thread_state64_t, __x[18]));
	DEFINE_LONGS(HOST_X19, offsetof(arm_thread_state64_t, __x[19]));
	DEFINE_LONGS(HOST_X20, offsetof(arm_thread_state64_t, __x[20]));
	DEFINE_LONGS(HOST_X21, offsetof(arm_thread_state64_t, __x[21]));
	DEFINE_LONGS(HOST_X22, offsetof(arm_thread_state64_t, __x[22]));
	DEFINE_LONGS(HOST_X23, offsetof(arm_thread_state64_t, __x[23]));
	DEFINE_LONGS(HOST_X24, offsetof(arm_thread_state64_t, __x[24]));
	DEFINE_LONGS(HOST_X25, offsetof(arm_thread_state64_t, __x[25]));
	DEFINE_LONGS(HOST_X26, offsetof(arm_thread_state64_t, __x[26]));
	DEFINE_LONGS(HOST_X27, offsetof(arm_thread_state64_t, __x[27]));
	DEFINE_LONGS(HOST_X28, offsetof(arm_thread_state64_t, __x[28]));
	DEFINE_LONGS(HOST_FP, offsetof(arm_thread_state64_t, __fp));
	DEFINE_LONGS(HOST_LR, offsetof(arm_thread_state64_t, __lr));
	DEFINE_LONGS(HOST_SP, offsetof(arm_thread_state64_t, __sp));
	DEFINE_LONGS(HOST_IP, offsetof(arm_thread_state64_t, __pc));
	DEFINE_LONGS(HOST_PSTATE, offsetof(arm_thread_state64_t, __cpsr));

	DEFINE(UM_FRAME_SIZE, sizeof(arm_thread_state64_t));
	DEFINE(UM_POLLIN, POLLIN);
	DEFINE(UM_POLLPRI, POLLPRI);
	DEFINE(UM_POLLOUT, POLLOUT);
	DEFINE(UM_PROT_READ, PROT_READ);
	DEFINE(UM_PROT_WRITE, PROT_WRITE);
	DEFINE(UM_PROT_EXEC, PROT_EXEC);
	/* Semantic Darwin translation flag; never passed to mmap(2). */
	DEFINE(UM_PROT_GUEST_CODE, 8);
	DEFINE(UM_PROT_GUEST_WRITABLE, 16);
	/* The page cannot change while mapped; see darwin_pte_immutable(). */
	DEFINE(UM_PROT_GUEST_IMMUTABLE, 32);
}
