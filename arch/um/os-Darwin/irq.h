/* SPDX-License-Identifier: GPL-2.0 */
#ifndef UML_DARWIN_IRQ_H
#define UML_DARWIN_IRQ_H

struct uml_pt_regs;

/*
 * How long no CPU may have begun a dispatch of host descriptor events before
 * a CPU other than CPU0 does (two clock ticks), and how long the notification
 * thread then waits to see whether the woken CPU did.
 */
#define DARWIN_IRQ_TAKEOVER_NS 20000000ULL
#define DARWIN_IRQ_TAKEOVER_CHECK_NS 2000000ULL

/* What darwin_irq_dispatch() returns when it ran the handlers of an edge. */
#define DARWIN_IRQ_HANDLED 2

int darwin_irq_idle_begin(void);
void darwin_irq_idle_end(void);
int darwin_irq_dispatch(int cpu, unsigned long long now,
			struct uml_pt_regs *registers);

#endif
