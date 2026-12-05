#ifndef MODUOS_AMD64_GDT_H
#define MODUOS_AMD64_GDT_H

#include <stdint.h>
#include "moduos/kernel/percpu.h"

/* Segment selectors (must match GDT layout in gdt.c) */
#define KERNEL_CS 0x08
#define KERNEL_DS 0x10
#define USER_DS   0x23 /* index=4, RPL=3 */
#define USER_CS   0x2B /* index=5, RPL=3 */

/*
 * Each CPU owns a 16-byte TSS descriptor starting at index 6. Keeping the
 * descriptor slots contiguous lets every CPU derive its selector from its
 * logical CPU number; the descriptors and TSS bodies themselves are shared
 * kernel memory populated by the BSP.
 */
#define TSS_SEL_CPU(cpu) ((uint16_t)(0x30 + (cpu) * 0x10))
#define TSS_SEL          TSS_SEL_CPU(0)

void amd64_gdt_init(void);

/*
 * Load the shared GDT on the calling CPU and point the task register at the
 * TSS owned by cpu. The BSP must have run amd64_gdt_init() first.
 */
void amd64_gdt_load_for_cpu(uint32_t cpu);

/* Set the kernel stack (RSP0) for the current CPU's TSS. */
void amd64_tss_set_rsp0(uint64_t rsp0);

/* Set RSP0 for a specific CPU's TSS; used before an AP starts executing. */
void amd64_tss_set_rsp0_for_cpu(uint32_t cpu, uint64_t rsp0);

#endif
