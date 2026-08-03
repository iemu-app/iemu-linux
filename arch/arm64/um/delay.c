// SPDX-License-Identifier: GPL-2.0

#include <linux/delay.h>
#include <linux/export.h>
#include <linux/kernel.h>

void __delay(unsigned long loops)
{
	while (loops--)
		asm volatile("yield" : : : "memory");
}
EXPORT_SYMBOL(__delay);

void __const_udelay(unsigned long xloops)
{
	u64 loops = (u64)xloops * loops_per_jiffy * HZ;

	__delay((loops >> 32) + 1);
}
EXPORT_SYMBOL(__const_udelay);

void __udelay(unsigned long usecs)
{
	__const_udelay(usecs * 0x10c7UL);
}
EXPORT_SYMBOL(__udelay);

void __ndelay(unsigned long nsecs)
{
	__const_udelay(nsecs * 5UL);
}
EXPORT_SYMBOL(__ndelay);
