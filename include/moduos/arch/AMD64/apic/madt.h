#ifndef MODUOS_ARCH_AMD64_APIC_MADT_H
#define MODUOS_ARCH_AMD64_APIC_MADT_H

#include <stdint.h>

#define MADT_MAX_CPUS       256
#define MADT_MAX_IOAPICS    8
#define MADT_MAX_OVERRIDES  32
#define MADT_MAX_NMIS       8

#define MADT_UID_ALL        0xFFFFFFFFu

typedef struct {
    uint32_t uid;
    uint32_t apic_id;
    uint8_t enabled;
} madt_cpu_t;

typedef struct {
    uint8_t id;
    uint32_t phys_addr;
    uint32_t gsi_base;
} madt_ioapic_info_t;

typedef struct {
    uint8_t source_irq;
    uint32_t gsi;
    uint16_t flags;
} madt_override_t;

typedef struct {
    uint32_t uid;
    uint8_t lint;
    uint16_t flags;
} madt_nmi_t;

typedef struct {
    uint64_t lapic_phys;
    int pcat_compat;
    uint32_t cpu_count;
    uint32_t ioapic_count;
    uint32_t override_count;
    uint32_t nmi_count;
    madt_cpu_t cpus[MADT_MAX_CPUS];
    madt_ioapic_info_t ioapics[MADT_MAX_IOAPICS];
    madt_override_t overrides[MADT_MAX_OVERRIDES];
    madt_nmi_t nmis[MADT_MAX_NMIS];
} madt_info_t;

/* Returns 0 on success, -1 if there is no usable MADT. */
int madt_parse(void);

/* NULL until madt_parse() has succeeded. */
const madt_info_t *madt_get_info(void);

/*
 * Resolves an ISA IRQ through the interrupt source overrides.
 * Without an override the IRQ maps 1:1 to its GSI with ISA defaults
 * (edge, active high). *inti_flags uses the MADT_INTI_* encoding and is
 * 0 when no override exists.
 */
void madt_resolve_isa_irq(uint8_t irq, uint32_t *gsi, uint16_t *inti_flags);

#endif
