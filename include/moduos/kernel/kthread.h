#pragma once
#include <stdint.h>

/* Kernel threads with an argument, usable by the kernel and SQRM modules.
 *
 * kthread_create() may be called before the scheduler exists (modules load
 * then): such threads are queued and started by kthread_start_pending().
 * A thread ends when its function returns. Threads run with interrupts on. */
int  kthread_create(const char *name, void (*fn)(void *arg), void *arg);
/* Sleeps on a kthread_create() thread; busy-waits anywhere else. */
void kthread_sleep_ms(uint64_t ms);
/* Called once by the kernel, after PID 1 has been created. */
void kthread_start_pending(void);
/* Non-zero once boot is over and threads are running. */
int  kthread_started(void);
