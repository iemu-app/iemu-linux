/* SPDX-License-Identifier: GPL-2.0 */
#ifndef UML_DARWIN_IRQ_H
#define UML_DARWIN_IRQ_H

#include <signal.h>

void darwin_irq_idle_begin(sigset_t *previous_mask);
void darwin_irq_idle_end(const sigset_t *previous_mask);

#endif
