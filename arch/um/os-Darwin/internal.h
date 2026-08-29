/* SPDX-License-Identifier: GPL-2.0 */
#ifndef __UM_OS_DARWIN_INTERNAL_H
#define __UM_OS_DARWIN_INTERNAL_H

#include <pthread.h>
#include <signal.h>
#include <sysdep/archsetjmp.h>

#define DARWIN_IPI_SIGNAL SIGUSR1

int darwin_task_shutdown_requested(void);
int darwin_reserve_embedded_thread(void);
void darwin_release_embedded_thread(void);
int darwin_wait_for_embedded_threads(unsigned int timeout_ms);
void darwin_host_stop_checkpoint(void);
void __attribute__((noreturn)) darwin_host_stop(void);

#if IS_ENABLED(CONFIG_SMP)
int darwin_carrier_cpu(void);
void darwin_adopt_boot_thread(void);
void darwin_release_boot_thread(void);
void darwin_set_current_cpu(int cpu);
void darwin_publish_cpu_thread(int cpu, pthread_t thread);
void darwin_retire_cpu_thread(pthread_t thread);
int darwin_start_primary_cpu_carrier(void *stack, jmp_buf *switch_buffer);
void __attribute__((noreturn)) darwin_exit_cpu_carrier(void);
void darwin_ipi_poll(void);
int darwin_ipi_idle_fd(void);
void darwin_ipi_idle_begin(void);
int darwin_ipi_idle_pending(void);
void darwin_ipi_idle_end(void);
void darwin_ipi_idle_drain(void);
unsigned int darwin_ipi_guest_snapshot(const unsigned int **sequence);
void darwin_ipi_guest_begin(void);
void darwin_ipi_guest_end(void);
void darwin_wake_cpu_threads_for_shutdown(void);
int darwin_join_cpu_carriers(void);
#else
static inline int darwin_carrier_cpu(void) { return 0; }
static inline void darwin_adopt_boot_thread(void) { }
static inline void darwin_release_boot_thread(void) { }
static inline void darwin_set_current_cpu(int cpu) { (void)cpu; }
static inline void darwin_publish_cpu_thread(int cpu, pthread_t thread)
{
	(void)cpu;
	(void)thread;
}
static inline void darwin_retire_cpu_thread(pthread_t thread)
{
	(void)thread;
}
static inline int darwin_start_primary_cpu_carrier(
	void *stack, jmp_buf *switch_buffer)
{
	(void)stack;
	(void)switch_buffer;
	return -1;
}
static inline void __attribute__((noreturn)) darwin_exit_cpu_carrier(void)
{
	pthread_exit(NULL);
	__builtin_unreachable();
}
static inline void darwin_ipi_poll(void) { }
static inline int darwin_ipi_idle_fd(void) { return -1; }
static inline void darwin_ipi_idle_begin(void) { }
static inline int darwin_ipi_idle_pending(void) { return 0; }
static inline void darwin_ipi_idle_end(void) { }
static inline void darwin_ipi_idle_drain(void) { }
static inline unsigned int darwin_ipi_guest_snapshot(
	const unsigned int **sequence)
{
	*sequence = (const unsigned int *)0;
	return 0;
}
static inline void darwin_ipi_guest_begin(void) { }
static inline void darwin_ipi_guest_end(void) { }
static inline void darwin_wake_cpu_threads_for_shutdown(void) { }
static inline int darwin_join_cpu_carriers(void) { return 0; }
#endif

#endif /* __UM_OS_DARWIN_INTERNAL_H */
