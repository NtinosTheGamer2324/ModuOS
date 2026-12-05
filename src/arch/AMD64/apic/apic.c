#include <stddef.h>
#include "moduos/arch/AMD64/apic/apic.h"
#include "moduos/arch/AMD64/apic/madt.h"
#include "moduos/arch/AMD64/interrupts/irq.h"
#include "moduos/arch/AMD64/interrupts/pic.h"
#include "moduos/arch/AMD64/interrupts/timer.h"
#include "moduos/drivers/power/ACPI.h"
#include "moduos/kernel/COM/com.h"
#include "moduos/kernel/interrupts/irq_lock.h"
#include "moduos/kernel/io/io.h"

#define IMCR_INDEX_PORT     0x22
#define IMCR_DATA_PORT      0x23
#define IMCR_SELECT         0x70

#define BSP_UID_UNKNOWN     0xFFFFFFFEu

typedef struct {
    uint32_t gsi;
    uint32_t flags;
    uint8_t routed;
    uint8_t masked;
} apic_route_t;

static apic_route_t g_apic_routes[IRQ_MAX_LINES];
static int g_apic_enabled;
static int g_apic_user_disabled;
static uint32_t g_apic_bsp_id;
static uint32_t g_apic_timer_freq;
static uint32_t g_apic_timer_hz;

static int apic_cpu_has_lapic(void)
{
    uint32_t eax, ebx, ecx, edx;
    __asm__ volatile("cpuid"
                     : "=a"(eax), "=b"(ebx), "=c"(ecx), "=d"(edx)
                     : "a"(1), "c"(0));
    return (edx >> 9) & 1;
}

/*
 * Chipsets with an IMCR keep the 8259 wired straight to the CPU until it is
 * told to hand the interrupt pin over to the APIC; harmless where absent.
 */
static void apic_route_imcr(void)
{
    outb(IMCR_INDEX_PORT, IMCR_SELECT);
    outb(IMCR_DATA_PORT, inb(IMCR_DATA_PORT) | 1);
}

static uint32_t apic_lookup_bsp_uid(const madt_info_t *info, uint32_t apic_id)
{
    for (uint32_t i = 0; i < info->cpu_count; i++) {
        if (info->cpus[i].apic_id == apic_id)
            return info->cpus[i].uid;
    }
    return BSP_UID_UNKNOWN;
}

void apic_set_disabled(int disabled)
{
    g_apic_user_disabled = disabled ? 1 : 0;
}

int apic_init_system(void)
{
    if (g_apic_enabled)
        return 0;

    if (g_apic_user_disabled) {
        com_write_string(COM1_PORT, "[APIC] disabled by boot argument\n");
        return -1;
    }

    if (!apic_cpu_has_lapic()) {
        com_write_string(COM1_PORT, "[APIC] CPU reports no local APIC\n");
        return -1;
    }

    if (madt_parse() != 0) {
        com_write_string(COM1_PORT, "[APIC] no MADT; staying on the PIC\n");
        return -1;
    }

    const madt_info_t *info = madt_get_info();
    if (!info || info->ioapic_count == 0) {
        com_write_string(COM1_PORT, "[APIC] MADT lists no I/O APIC\n");
        return -1;
    }

    if (lapic_init() != 0)
        return -1;

    if (ioapic_init() <= 0) {
        com_write_string(COM1_PORT, "[APIC] no usable I/O APIC\n");
        lapic_disable();
        return -1;
    }

    g_apic_bsp_id = lapic_get_id();
    lapic_apply_nmi(apic_lookup_bsp_uid(info, g_apic_bsp_id));

    if (info->pcat_compat)
        apic_route_imcr();

    pic_disable();
    g_apic_enabled = 1;

    com_printf(COM1_PORT, "[APIC] enabled, BSP apic id %u\n", g_apic_bsp_id);
    return 0;
}

int apic_is_enabled(void)
{
    return g_apic_enabled;
}

uint32_t apic_get_id(void)
{
    return g_apic_enabled ? lapic_get_id() : 0;
}

uint32_t apic_get_bsp_id(void)
{
    return g_apic_bsp_id;
}

uint32_t apic_get_cpu_count(void)
{
    const madt_info_t *info = madt_get_info();
    uint32_t count = 0;

    if (!info)
        return 1;

    for (uint32_t i = 0; i < info->cpu_count; i++) {
        if (info->cpus[i].enabled)
            count++;
    }
    return count ? count : 1;
}

static uint32_t apic_flags_to_redirect(uint32_t flags)
{
    uint32_t red = 0;

    if (flags & IRQ_FLAG_TRIGGER_LEVEL)
        red |= IOAPIC_RED_TRIG_LEVEL;
    if (flags & IRQ_FLAG_POLARITY_LOW)
        red |= IOAPIC_RED_POLARITY_LOW;
    return red;
}

static void apic_resolve_line(int irq, uint32_t flags, uint32_t *gsi,
                              uint32_t *red_flags)
{
    uint16_t inti = 0;

    *gsi = (uint32_t)irq;
    if (irq < 16)
        madt_resolve_isa_irq((uint8_t)irq, gsi, &inti);

    if (flags) {
        *red_flags = apic_flags_to_redirect(flags);
        return;
    }

    *red_flags = 0;
    if ((inti & MADT_INTI_POLARITY_MASK) == MADT_INTI_POLARITY_LOW)
        *red_flags |= IOAPIC_RED_POLARITY_LOW;
    if (((inti >> MADT_INTI_TRIGGER_SHIFT) & MADT_INTI_TRIGGER_MASK) ==
        MADT_INTI_TRIGGER_LEVEL)
        *red_flags |= IOAPIC_RED_TRIG_LEVEL;
}

int apic_register_irq(int irq, uint32_t flags)
{
    if (!g_apic_enabled || irq < 0 || irq >= IRQ_MAX_LINES)
        return -1;

    uint32_t gsi, red_flags;
    apic_resolve_line(irq, flags, &gsi, &red_flags);

    apic_route_t *route = &g_apic_routes[irq];

    uint64_t irq_flags = irq_save();
    int rc = ioapic_set_redirect(gsi, (uint8_t)(IRQ_VECTOR_BASE + irq),
                                 g_apic_bsp_id, red_flags, route->masked);
    if (rc == 0) {
        route->gsi = gsi;
        route->flags = flags;
        route->routed = 1;
    }
    irq_restore(irq_flags);

    if (rc != 0) {
        com_printf(COM1_PORT, "[APIC] no I/O APIC owns GSI %u (irq %d)\n", gsi,
                   irq);
        return -1;
    }

    com_printf(COM1_PORT, "[APIC] irq %d -> gsi %u vector 0x%x %s/%s\n", irq,
               gsi, IRQ_VECTOR_BASE + irq,
               (red_flags & IOAPIC_RED_TRIG_LEVEL) ? "level" : "edge",
               (red_flags & IOAPIC_RED_POLARITY_LOW) ? "low" : "high");
    return 0;
}

int apic_unregister_irq(int irq)
{
    if (!g_apic_enabled || irq < 0 || irq >= IRQ_MAX_LINES)
        return -1;

    apic_route_t *route = &g_apic_routes[irq];

    uint64_t irq_flags = irq_save();
    if (route->routed) {
        ioapic_set_mask(route->gsi, 1);
        route->routed = 0;
    }
    irq_restore(irq_flags);
    return 0;
}

static int apic_set_irq_masked(int irq, int masked)
{
    if (!g_apic_enabled || irq < 0 || irq >= IRQ_MAX_LINES)
        return -1;

    apic_route_t *route = &g_apic_routes[irq];

    uint64_t irq_flags = irq_save();
    route->masked = masked ? 1 : 0;
    if (route->routed)
        ioapic_set_mask(route->gsi, masked);
    irq_restore(irq_flags);
    return 0;
}

int apic_mask_irq(int irq)
{
    return apic_set_irq_masked(irq, 1);
}

int apic_unmask_irq(int irq)
{
    return apic_set_irq_masked(irq, 0);
}

int apic_route_gsi(uint32_t gsi, uint8_t vector, uint32_t dest_apic_id,
                   uint32_t flags, int masked)
{
    if (!g_apic_enabled)
        return -1;
    return ioapic_set_redirect(gsi, vector, dest_apic_id,
                               apic_flags_to_redirect(flags), masked);
}

void apic_eoi(void)
{
    lapic_eoi();
}

void apic_send_ipi(uint32_t dest_apic_id, uint8_t vector)
{
    if (g_apic_enabled)
        lapic_send_ipi(dest_apic_id, vector);
}

void apic_send_ipi_others(uint8_t vector)
{
    if (g_apic_enabled)
        lapic_send_ipi_others(vector);
}

int apic_init_ap(uint32_t uid)
{
    if (!g_apic_enabled)
        return -1;
    return lapic_init_ap(uid);
}

void apic_send_init_ipi(uint32_t dest_apic_id, int assert)
{
    if (g_apic_enabled)
        lapic_send_init_ipi(dest_apic_id, assert);
}

void apic_send_startup_ipi(uint32_t dest_apic_id, uint8_t vector)
{
    if (g_apic_enabled)
        lapic_send_startup_ipi(dest_apic_id, vector);
}

int apic_timer_start(uint32_t hz)
{
    if (!g_apic_enabled || hz == 0)
        return -1;

    if (!g_apic_timer_freq) {
        uint32_t freq;
        if (lapic_timer_calibrate(&freq) != 0) {
            com_write_string(COM1_PORT, "[APIC] LAPIC timer calibration failed\n");
            return -1;
        }
        g_apic_timer_freq = freq;
        com_printf(COM1_PORT, "[APIC] LAPIC timer: %u Hz (divide by 16)\n", freq);
    }

    uint32_t period = g_apic_timer_freq / hz;
    if (period == 0)
        return -1;

    lapic_timer_start_periodic(period, APIC_VECTOR_TIMER);
    g_apic_timer_hz = hz;
    return 0;
}

void apic_timer_stop(void)
{
    lapic_timer_stop();
    g_apic_timer_hz = 0;
}

uint32_t apic_timer_get_hz(void)
{
    return g_apic_timer_hz;
}

void apic_timer_dispatch(void)
{
    irq_depth++;
    timer_tick_from_apic();
    irq_depth--;

    lapic_eoi();
}

void apic_error_dispatch(void)
{
    com_printf(COM1_PORT, "[LAPIC] error, ESR=0x%x\n", lapic_read_esr());
    lapic_eoi();
}
