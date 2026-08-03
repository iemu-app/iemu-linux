/* SPDX-License-Identifier: GPL-2.0 */
#ifndef __UML_DARWIN_NET_H
#define __UML_DARWIN_NET_H

int darwin_uml_net_open(unsigned char mac[6], unsigned int *mtu);
int darwin_uml_net_irq_fd(void);
int darwin_uml_net_read(void *buffer, unsigned long capacity);
int darwin_uml_net_write(const void *buffer, unsigned long length);

#endif
