/* SPDX-License-Identifier: GPL-2.0 */
#ifndef __UM_TOPOLOGY_H
#define __UM_TOPOLOGY_H

#include <linux/cpumask.h>

/*
 * UML vCPUs are independent host threads, not SMT siblings.  Keep them in one
 * physical package, but give every vCPU a distinct core ID so user space does
 * not collapse the whole guest into one core.
 */
#if defined(CONFIG_SMP) && defined(CONFIG_UML_ARM64)
#define topology_physical_package_id(cpu)	((void)(cpu), 0)
#define topology_core_id(cpu)			(cpu)
#define topology_sibling_cpumask(cpu)		cpumask_of(cpu)
#define topology_core_cpumask(cpu)		cpu_possible_mask
#endif

#include <asm-generic/topology.h>

#endif /* __UM_TOPOLOGY_H */
