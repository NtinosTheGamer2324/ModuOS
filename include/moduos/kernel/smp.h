#pragma once
#include <stdint.h>
#include "moduos/kernel/percpu.h"

/* CPU states for AP bring-up */
typedef enum {
    CPU_STATE_OFFLINE = 0,      /* Not yet online */
    CPU_STATE_INIT,             /* Initialization in progress */
    CPU_STATE_RUNNING,          /* Actively running */
    CPU_STATE_HALTED,           /* Halted but available */
} cpu_state_t;

/*
 * SMP initialization phase 1 (BSP early).
 * Sets up GS base to point at cpu_local_t for the BSP.
 * Safe to call before any APs are brought up.
 */
void smp_init_bsp_early(void);

/*
 * Bring every enabled AP listed in the MADT online. APs enter an idle loop
 * and schedule work from their own per-CPU runqueues once they are online.
 * Must be called after the APIC, paging, GDT and per-CPU BSP setup are done.
 */
void smp_init_aps(void);

/*
 * Returns the number of online CPUs (BSP plus successfully started APs).
 */
uint32_t smp_cpu_count(void);

/*
 * Get current CPU local structure.
 * Uses GS base (already set up for each CPU).
 */
cpu_local_t *smp_current_cpu(void);

/*
 * Get CPU local structure for a specific CPU ID (0..n-1).
 * Returns NULL if CPU ID is invalid or offline.
 */
cpu_local_t *smp_get_cpu(uint32_t cpu_id);

/*
 * Register a per-CPU data block during early initialization.
 * Not called directly by drivers; used internally by SMP infrastructure.
 */
void smp_register_percpu(uint32_t cpu_id, cpu_local_t *pcpu);

/*
 * Query CPU state (offline, init, running, halted).
 */
cpu_state_t smp_get_cpu_state(uint32_t cpu_id);

/*
 * Set CPU state. Used by AP bring-up code once APIC is initialized.
 */
void smp_set_cpu_state(uint32_t cpu_id, cpu_state_t state);

/*
 * Request a reschedule on another CPU. The target acknowledges by clearing
 * its per-CPU resched flag; it does not take over scheduling yet.
 */
void smp_reschedule_ipi(uint32_t cpu_id);

/* Interrupt handler for APIC_VECTOR_IPI_RESCHEDULE. Called from isr.asm. */
void smp_resched_dispatch(void);

/*
 * Scheduler hooks used by AP bring-up.
 *
 * scheduler_ap_idle_init(): create the per-AP idle context that schedule()
 * switches back to when the AP's runqueue drains.  Called by the AP itself
 * during bring-up.
 *
 * scheduler_mark_resched(): flag the CPU's current process as needing a
 * reschedule.  Called from the reschedule IPI handler.
 */
struct process *scheduler_ap_idle_init(uint32_t cpu_id, void *kernel_stack,
                                       uint64_t stack_size, uint64_t cr3);
void scheduler_mark_resched(void);

