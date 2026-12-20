/* SPDX-License-Identifier: GPL-2.0 */
#ifndef __UML_DARWIN_GUESTSOCK_H
#define __UML_DARWIN_GUESTSOCK_H

/*
 * The guest-socket entries of the Darwin bridge, as kernel code declares
 * them.  kernel/common/abi/darwin_uml_network.h is the canonical form; the
 * layouts below must match it, which darwin_guestsock_kern.c checks.
 */
#include <darwin_hostsock.h>

#define DARWIN_UML_GSOCK_OPEN 0x01u
#define DARWIN_UML_GSOCK_READABLE 0x02u
#define DARWIN_UML_GSOCK_WRITABLE 0x04u
#define DARWIN_UML_GSOCK_HANGUP 0x08u

#define DARWIN_UML_GSOCK_INBOUND 0x1u

struct darwin_uml_gsock_request {
	u32 uid;
	u32 type;
	struct darwin_uml_hsock_address peer;
	u32 flags;
	struct darwin_uml_hsock_address source;
};

int darwin_uml_gsock_irq_fd(void);
int darwin_uml_gsock_events(struct darwin_uml_hsock_event *events,
			    unsigned int capacity);
int darwin_uml_gsock_request(int socket,
			     struct darwin_uml_gsock_request *request);
int darwin_uml_gsock_connected(int socket, int result);
long darwin_uml_gsock_read(int socket, void *buffer, unsigned long capacity);
long darwin_uml_gsock_write(int socket, const void *buffer,
			    unsigned long length);
int darwin_uml_gsock_shutdown(int socket);
int darwin_uml_gsock_end(int socket, int error);

#endif
