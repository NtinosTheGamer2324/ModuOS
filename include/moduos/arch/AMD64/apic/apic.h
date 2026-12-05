#ifndef MODUOS_ARCH_AMD64_APIC_H
#define MODUOS_ARCH_AMD64_APIC_H

#include <stdint.h>

#define APIC_REGION_SIZE        4096

/* Fixed vectors outside the IRQ line range (see IRQ_VECTOR_BASE). */
#define APIC_VECTOR_TIMER           0xF0
#define APIC_VECTOR_IPI_RESCHEDULE  0xF1
#define APIC_VECTOR_ERROR           0xFE
#define APIC_VECTOR_SPURIOUS        0xFF

/* --- Local APIC registers --- */
#define LAPIC_REG_ID            0x0020
#define LAPIC_REG_VERSION       0x0030
#define LAPIC_REG_TPR           0x0080
#define LAPIC_REG_EOI           0x00B0
#define LAPIC_REG_SPURIOUS      0x00F0
#define LAPIC_REG_ESR           0x0280
#define LAPIC_REG_ICR_LOW       0x0300
#define LAPIC_REG_ICR_HIGH      0x0310
#define LAPIC_REG_LVT_TIMER     0x0320
#define LAPIC_REG_LVT_THERMAL   0x0330
#define LAPIC_REG_LVT_PERF      0x0340
#define LAPIC_REG_LVT_LINT0     0x0350
#define LAPIC_REG_LVT_LINT1     0x0360
#define LAPIC_REG_LVT_ERROR     0x0370
#define LAPIC_REG_TIMER_INIT    0x0380
#define LAPIC_REG_TIMER_CUR     0x0390
#define LAPIC_REG_TIMER_DIV     0x03E0

#define LAPIC_SPURIOUS_ENABLE   0x0100
#define LAPIC_LVT_MASKED        (1u << 16)
#define LAPIC_LVT_TIMER_PERIODIC (1u << 17)
#define LAPIC_LVT_DELIVERY_NMI  (4u << 8)
#define LAPIC_LVT_POLARITY_LOW  (1u << 13)
#define LAPIC_LVT_TRIGGER_LEVEL (1u << 15)
#define LAPIC_TIMER_DIV_16      0x3

#define LAPIC_ICR_PENDING       (1u << 12)
#define LAPIC_ICR_LEVEL_ASSERT  (1u << 14)
#define LAPIC_ICR_LEVEL_TRIGGER (1u << 15)
#define LAPIC_ICR_ASSERT        LAPIC_ICR_LEVEL_ASSERT
#define LAPIC_ICR_DELIVERY_INIT (5u << 8)
#define LAPIC_ICR_DELIVERY_SIPI (6u << 8)
#define LAPIC_ICR_DEST_OTHERS   (3u << 18)

#define IA32_APIC_BASE_MSR      0x1B
#define IA32_APIC_BASE_MSR_EN   (1u << 11)
#define IA32_APIC_BASE_MSR_X2   (1u << 10)
#define IA32_APIC_BASE_ADDR_MASK 0x000FFFFFFFFFF000ULL

/* --- I/O APIC --- */
#define IOAPIC_REG_ID           0x00
#define IOAPIC_REG_VERSION      0x01
#define IOAPIC_RED_TABLE_BASE   0x10

#define IOAPIC_RED_POLARITY_LOW (1u << 13)
#define IOAPIC_RED_TRIG_LEVEL   (1u << 15)
#define IOAPIC_RED_MASK         (1u << 16)

/*
 * Brings up the Local APIC and I/O APICs from the MADT and takes the 8259
 * out of the picture. Returns 0 on success; on failure the PIC is left
 * untouched and the caller keeps using it.
 */
int apic_init_system(void);
int apic_is_enabled(void);

/* Boot-time opt-out (e.g. "noapic"); must be called before apic_init_system. */
void apic_set_disabled(int disabled);

uint32_t apic_get_id(void);
uint32_t apic_get_cpu_count(void);
uint32_t apic_get_bsp_id(void);

/*
 * Routes an IRQ line to the BSP. irq < 16 goes through the MADT overrides;
 * larger values are GSIs. flags use the IRQ_FLAG_* encoding (0 = ISA default).
 * Returns 0 on success, -1 if APIC mode is off or no I/O APIC owns the GSI.
 */
int apic_register_irq(int irq, uint32_t flags);
int apic_unregister_irq(int irq);
int apic_mask_irq(int irq);
int apic_unmask_irq(int irq);

/* Direct programming of a GSI, bypassing the IRQ line table. */
int apic_route_gsi(uint32_t gsi, uint8_t vector, uint32_t dest_apic_id,
                   uint32_t flags, int masked);

void apic_eoi(void);
void apic_send_ipi(uint32_t dest_apic_id, uint8_t vector);
void apic_send_ipi_others(uint8_t vector);

/*
 * AP bring-up. INIT is a level-triggered delivery: assert it, wait, then
 * deassert before sending the SIPI. The startup vector selects a 4 KiB page.
 */
void apic_send_init_ipi(uint32_t dest_apic_id, int assert);
void apic_send_startup_ipi(uint32_t dest_apic_id, uint8_t vector);

/* Initialize the calling CPU's LAPIC. The BSP must have run lapic_init(). */
int apic_init_ap(uint32_t uid);

/*
 * Calibrates the LAPIC timer against the ACPI PM timer (PIT channel 2 as
 * fallback) and starts it in periodic mode at hz. Returns 0 on success.
 */
int apic_timer_start(uint32_t hz);
void apic_timer_stop(void);
uint32_t apic_timer_get_hz(void);

/* Entered from the IDT stubs, not for general use. */
void apic_timer_dispatch(void);
void apic_error_dispatch(void);

/* --- Internal blocks --- */
int lapic_init(void);
int lapic_init_ap(uint32_t uid);
void lapic_disable(void);
uint32_t lapic_get_id(void);
void lapic_eoi(void);
void lapic_apply_nmi(uint32_t uid);
int lapic_timer_calibrate(uint32_t *ticks_per_sec);
void lapic_timer_start_periodic(uint32_t ticks_per_period, uint8_t vector);
void lapic_timer_stop(void);
void lapic_send_ipi(uint32_t dest_apic_id, uint8_t vector);
void lapic_send_ipi_others(uint8_t vector);
void lapic_send_init_ipi(uint32_t dest_apic_id, int assert);
void lapic_send_startup_ipi(uint32_t dest_apic_id, uint8_t vector);
uint32_t lapic_read_esr(void);

int ioapic_init(void);
int ioapic_owns_gsi(uint32_t gsi);
int ioapic_set_redirect(uint32_t gsi, uint8_t vector, uint32_t dest_apic_id,
                        uint32_t red_flags, int masked);
int ioapic_set_mask(uint32_t gsi, int masked);

#endif
