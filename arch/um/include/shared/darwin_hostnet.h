/* SPDX-License-Identifier: GPL-2.0 */
#ifndef __UML_DARWIN_HOSTNET_H
#define __UML_DARWIN_HOSTNET_H

/*
 * The host-network entries of the Darwin bridge, as kernel code declares
 * them.  kernel/common/abi/darwin_uml_network.h is the canonical form; the
 * layouts below must match it, which darwin_hostnet_kern.c checks.
 */
#define DARWIN_UML_HNET_NAME_SIZE 16

#define DARWIN_UML_HNET_KIND_OTHER 0
#define DARWIN_UML_HNET_KIND_WIFI 1
#define DARWIN_UML_HNET_KIND_ETHERNET 2
#define DARWIN_UML_HNET_KIND_CELLULAR 3
#define DARWIN_UML_HNET_KIND_LOOPBACK 4
#define DARWIN_UML_HNET_KIND_TUNNEL 5

#define DARWIN_UML_HNET_UP 0x01u
#define DARWIN_UML_HNET_RUNNING 0x02u
#define DARWIN_UML_HNET_POINTOPOINT 0x04u
#define DARWIN_UML_HNET_MULTICAST 0x08u
#define DARWIN_UML_HNET_BROADCAST 0x10u

#define DARWIN_UML_HNET_PATH_SATISFIED 0x01u
#define DARWIN_UML_HNET_PATH_EXPENSIVE 0x02u
#define DARWIN_UML_HNET_PATH_CONSTRAINED 0x04u

#define DARWIN_UML_HNET_ADDRESS_TEMPORARY 0x01u
#define DARWIN_UML_HNET_ADDRESS_DEPRECATED 0x02u

#define DARWIN_UML_HNET_ROUTE_GATEWAY 0x01u

/* DARWIN_UML_HSOCK_INET and _INET6, which darwin_hostsock.h also names. */
#define DARWIN_UML_HNET_INET 4
#define DARWIN_UML_HNET_INET6 6

struct darwin_uml_hnet_interface {
	u32 index;
	u32 flags;
	u32 kind;
	u32 mtu;
	char name[DARWIN_UML_HNET_NAME_SIZE];
};

struct darwin_uml_hnet_address {
	u32 interface;
	u16 family;
	u8 prefix;
	u8 flags;
	u8 address[16];
};

struct darwin_uml_hnet_state {
	u32 generation;
	u32 primary;
	u32 path;
	u32 interfaces;
	u32 addresses;
	u8 gateway[4];
	u8 name_server[4];
	u8 name_server6[16];
	u32 routes;
};

struct darwin_uml_hnet_route {
	u32 interface;
	u16 family;
	u8 prefix;
	u8 flags;
	u8 destination[16];
	u8 gateway[16];
};

int darwin_uml_hnet_irq_fd(void);
int darwin_uml_hnet_read(struct darwin_uml_hnet_state *state,
			 struct darwin_uml_hnet_interface *interfaces,
			 unsigned int interface_capacity,
			 struct darwin_uml_hnet_address *addresses,
			 unsigned int address_capacity,
			 struct darwin_uml_hnet_route *routes,
			 unsigned int route_capacity);

#endif
