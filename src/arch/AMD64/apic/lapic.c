#include <stddef.h>
#include "moduos/arch/AMD64/apic/apic.h"
#include "moduos/arch/AMD64/apic/madt.h"
#include "moduos/arch/AMD64/msr.h"
#include "moduos/drivers/power/ACPI.h"
#include "moduos/drivers/power/acpi_pm_timer.h"
#include "moduos/kernel/COM/com.h"
#include "moduos/kernel/interrupts/irq_lock.h"
#include "moduos/kernel/io/io.h"
#include "moduos/kernel/memory/paging.h"

#define LAPIC_CAL_RUNS          3
#define LAPIC_CAL_SPIN_LIMIT    1000000u
#define LAPIC_ICR_SPIN_LIMIT    1000000u

/* 10 ms worth of ticks on each reference clock. */
#define PM_TIMER_TICKS_10MS     35795u
#define PIT_TICKS_10MS          11932u

#define PIT_CMD_PORT            0x43
#define PIT_CH2_PORT            0x42
#define PIT_GATE_PORT           0x61
#define PIT_CH2_ONESHOT_CMD     0xB0

static volatile uint32_t *g_lapic;
static uint64_t g_lapic_phys;

static inline uint32_t lapic_read(uint32_t reg)
{
    return g_lapic[reg / 4];
}

static inline void lapic_write(uint32_t reg, uint32_t val)
{
    g_lapic[reg / 4] = val;
}

/*
 * Per-CPU LAPIC state. The MMIO window is shared (each CPU sees its own
 * LAPIC at the same physical address), so only the BSP maps it; APs reuse
 * g_lapic after verifying their MSR points at the same region.
 */
static void lapic_configure_local(void)
{
    uint32_t max_lvt = (lapic_read(LAPIC_REG_VERSION) >> 16) & 0xFF;

    lapic_write(LAPIC_REG_TPR, 0);

    /* Firmware may leave LVT entries live with vectors that collide with
     * CPU exceptions. */
    lapic_write(LAPIC_REG_LVT_TIMER, LAPIC_LVT_MASKED | APIC_VECTOR_TIMER);
    lapic_write(LAPIC_REG_LVT_LINT0, LAPIC_LVT_MASKED);
    lapic_write(LAPIC_REG_LVT_LINT1, LAPIC_LVT_MASKED);
    if (max_lvt >= 4)
        lapic_write(LAPIC_REG_LVT_PERF, LAPIC_LVT_MASKED);
    if (max_lvt >= 5)
        lapic_write(LAPIC_REG_LVT_THERMAL, LAPIC_LVT_MASKED);

    lapic_write(LAPIC_REG_SPURIOUS, APIC_VECTOR_SPURIOUS | LAPIC_SPURIOUS_ENABLE);

    if (max_lvt >= 3) {
        lapic_write(LAPIC_REG_ESR, 0);
        lapic_write(LAPIC_REG_ESR, 0);
    }
    lapic_write(LAPIC_REG_LVT_ERROR, APIC_VECTOR_ERROR);

    /* Drop any in-service state inherited from the bootloader. */
    lapic_write(LAPIC_REG_EOI, 0);
}

int lapic_init(void)
{
    uint64_t base_msr = rdmsr(IA32_APIC_BASE_MSR);

    /* x2APIC registers are MSR-only; the MMIO window below would not work. */
    if (base_msr & IA32_APIC_BASE_MSR_X2) {
        com_write_string(COM1_PORT,
                         "[LAPIC] firmware left x2APIC mode on; unsupported\n");
        return -1;
    }

    /* The MSR is authoritative for where this CPU's LAPIC answers; the MADT
     * address is only a hint and may be stale after a firmware relocation. */
    uint64_t phys = base_msr & IA32_APIC_BASE_ADDR_MASK;
    const madt_info_t *info = madt_get_info();
    if (info && info->lapic_phys && info->lapic_phys != phys) {
        com_printf(COM1_PORT,
                   "[LAPIC] MADT base 0x%x differs from MSR base 0x%x\n",
                   (uint32_t)info->lapic_phys, (uint32_t)phys);
    }

    g_lapic = (volatile uint32_t *)ioremap(phys, APIC_REGION_SIZE);
    if (!g_lapic)
        return -1;
    g_lapic_phys = phys & IA32_APIC_BASE_ADDR_MASK;

    wrmsr(IA32_APIC_BASE_MSR, base_msr | IA32_APIC_BASE_MSR_EN);

    lapic_configure_local();

    com_printf(COM1_PORT, "[LAPIC] base=0x%x id=%u maxlvt=%u\n", (uint32_t)phys,
               lapic_get_id(),
               (lapic_read(LAPIC_REG_VERSION) >> 16) & 0xFF);
    return 0;
}

int lapic_init_ap(uint32_t uid)
{
    if (!g_lapic)
        return -1;

    uint64_t base_msr = rdmsr(IA32_APIC_BASE_MSR);

    if (base_msr & IA32_APIC_BASE_MSR_X2)
        return -1;

    /* The AP must expose its LAPIC at the address the BSP mapped. */
    uint64_t phys = base_msr & IA32_APIC_BASE_ADDR_MASK;
    if (g_lapic_phys && phys != g_lapic_phys)
        return -1;

    wrmsr(IA32_APIC_BASE_MSR, base_msr | IA32_APIC_BASE_MSR_EN);

    lapic_configure_local();
    lapic_apply_nmi(uid);
    return 0;
}

void lapic_disable(void)
{
    if (!g_lapic)
        return;
    lapic_write(LAPIC_REG_SPURIOUS,
                lapic_read(LAPIC_REG_SPURIOUS) & ~LAPIC_SPURIOUS_ENABLE);
}

uint32_t lapic_get_id(void)
{
    return g_lapic ? (lapic_read(LAPIC_REG_ID) >> 24) : 0;
}

void lapic_eoi(void)
{
    if (g_lapic)
        lapic_write(LAPIC_REG_EOI, 0);
}

uint32_t lapic_read_esr(void)
{
    lapic_write(LAPIC_REG_ESR, 0);
    return lapic_read(LAPIC_REG_ESR);
}

void lapic_apply_nmi(uint32_t uid)
{
    const madt_info_t *info = madt_get_info();
    if (!g_lapic || !info)
        return;

    for (uint32_t i = 0; i < info->nmi_count; i++) {
        const madt_nmi_t *nmi = &info->nmis[i];
        if (nmi->uid != MADT_UID_ALL && nmi->uid != uid)
            continue;
        if (nmi->lint > 1)
            continue;

        uint32_t val = LAPIC_LVT_DELIVERY_NMI;
        if ((nmi->flags & MADT_INTI_POLARITY_MASK) == MADT_INTI_POLARITY_LOW)
            val |= LAPIC_LVT_POLARITY_LOW;
        if (((nmi->flags >> MADT_INTI_TRIGGER_SHIFT) & MADT_INTI_TRIGGER_MASK) ==
            MADT_INTI_TRIGGER_LEVEL)
            val |= LAPIC_LVT_TRIGGER_LEVEL;

        lapic_write(nmi->lint ? LAPIC_REG_LVT_LINT1 : LAPIC_REG_LVT_LINT0, val);
    }
}

static int lapic_cal_wait_pm_timer(void)
{
    uint16_t port = acpi_pm_timer_port();
    if (!port)
        return -1;

    const fadt_t *fadt = acpi_get_fadt();
    uint32_t mask = (fadt && (fadt->flags & FADT_FLAG_TMR_VAL_EXT))
                        ? 0xFFFFFFFFu
                        : 0x00FFFFFFu;

    uint32_t start = inl(port) & mask;
    for (uint32_t spin = 0; spin < LAPIC_CAL_SPIN_LIMIT; spin++) {
        uint32_t now = inl(port) & mask;
        if (((now - start) & mask) >= PM_TIMER_TICKS_10MS)
            return 0;
    }
    return -1;
}

/*
 * PIT channel 2 in mode 0 is used instead of channel 0 because channel 0 is
 * still driving the system tick at this point.
 */
static int lapic_cal_wait_pit(void)
{
    uint8_t saved_gate = inb(PIT_GATE_PORT);

    outb(PIT_GATE_PORT, (uint8_t)(saved_gate & ~0x03));
    outb(PIT_CMD_PORT, PIT_CH2_ONESHOT_CMD);
    outb(PIT_CH2_PORT, (uint8_t)(PIT_TICKS_10MS & 0xFF));
    outb(PIT_CH2_PORT, (uint8_t)(PIT_TICKS_10MS >> 8));
    outb(PIT_GATE_PORT, (uint8_t)((saved_gate & ~0x02) | 0x01));

    int rc = -1;
    for (uint32_t spin = 0; spin < LAPIC_CAL_SPIN_LIMIT; spin++) {
        if (inb(PIT_GATE_PORT) & 0x20) {
            rc = 0;
            break;
        }
    }

    outb(PIT_GATE_PORT, saved_gate);
    return rc;
}

int lapic_timer_calibrate(uint32_t *ticks_per_sec)
{
    if (!g_lapic)
        return -1;

    uint64_t sum = 0;
    uint32_t good = 0;

    /* The reference clocks are polled; an interrupt landing between the
     * threshold check and the counter read would inflate the result. */
    uint64_t flags = irq_save();

    lapic_write(LAPIC_REG_TIMER_DIV, LAPIC_TIMER_DIV_16);

    for (int run = 0; run < LAPIC_CAL_RUNS; run++) {
        lapic_write(LAPIC_REG_LVT_TIMER, LAPIC_LVT_MASKED | APIC_VECTOR_TIMER);
        lapic_write(LAPIC_REG_TIMER_INIT, 0xFFFFFFFFu);

        int rc = lapic_cal_wait_pm_timer();
        if (rc != 0)
            rc = lapic_cal_wait_pit();

        uint32_t remaining = lapic_read(LAPIC_REG_TIMER_CUR);
        lapic_write(LAPIC_REG_TIMER_INIT, 0);

        if (rc == 0) {
            sum += 0xFFFFFFFFu - remaining;
            good++;
        }
    }

    irq_restore(flags);

    if (!good)
        return -1;

    uint64_t hz = (sum / good) * 100u;
    if (hz < 100000u || hz > 0xFFFFFFFFu) {
        com_printf(COM1_PORT, "[LAPIC] calibration out of range: %u Hz\n",
                   (uint32_t)hz);
        return -1;
    }

    *ticks_per_sec = (uint32_t)hz;
    return 0;
}

void lapic_timer_start_periodic(uint32_t ticks_per_period, uint8_t vector)
{
    lapic_write(LAPIC_REG_TIMER_DIV, LAPIC_TIMER_DIV_16);
    lapic_write(LAPIC_REG_LVT_TIMER, vector | LAPIC_LVT_TIMER_PERIODIC);
    lapic_write(LAPIC_REG_TIMER_INIT, ticks_per_period);
}

void lapic_timer_stop(void)
{
    if (!g_lapic)
        return;
    lapic_write(LAPIC_REG_LVT_TIMER, LAPIC_LVT_MASKED | APIC_VECTOR_TIMER);
    lapic_write(LAPIC_REG_TIMER_INIT, 0);
}

static void lapic_icr_wait_idle(void)
{
    for (uint32_t spin = 0; spin < LAPIC_ICR_SPIN_LIMIT; spin++) {
        if (!(lapic_read(LAPIC_REG_ICR_LOW) & LAPIC_ICR_PENDING))
            return;
        __asm__ volatile("pause");
    }
}

void lapic_send_ipi(uint32_t dest_apic_id, uint8_t vector)
{
    if (!g_lapic)
        return;

    uint64_t flags = irq_save();
    lapic_icr_wait_idle();
    lapic_write(LAPIC_REG_ICR_HIGH, dest_apic_id << 24);
    lapic_write(LAPIC_REG_ICR_LOW, vector | LAPIC_ICR_ASSERT);
    /* Drain the posted ICR write and wait for the local APIC to accept it. */
    lapic_icr_wait_idle();
    irq_restore(flags);
}

void lapic_send_ipi_others(uint8_t vector)
{
    if (!g_lapic)
        return;

    uint64_t flags = irq_save();
    lapic_icr_wait_idle();
    lapic_write(LAPIC_REG_ICR_HIGH, 0);
    lapic_write(LAPIC_REG_ICR_LOW,
                vector | LAPIC_ICR_ASSERT | LAPIC_ICR_DEST_OTHERS);
    /* Drain the posted ICR write before this CPU resumes normal execution. */
    lapic_icr_wait_idle();
    irq_restore(flags);
}

static void lapic_send_icr(uint32_t dest_apic_id, uint32_t icr_low)
{
    lapic_icr_wait_idle();
    lapic_write(LAPIC_REG_ICR_HIGH, dest_apic_id << 24);
    lapic_write(LAPIC_REG_ICR_LOW, icr_low);
    lapic_icr_wait_idle();
}

void lapic_send_init_ipi(uint32_t dest_apic_id, int assert)
{
    if (!g_lapic)
        return;

    uint32_t icr = LAPIC_ICR_LEVEL_TRIGGER | LAPIC_ICR_DELIVERY_INIT;
    if (assert)
        icr |= LAPIC_ICR_LEVEL_ASSERT;

    uint64_t flags = irq_save();
    lapic_send_icr(dest_apic_id, icr);
    irq_restore(flags);
}

void lapic_send_startup_ipi(uint32_t dest_apic_id, uint8_t vector)
{
    if (!g_lapic)
        return;

    uint64_t flags = irq_save();
    lapic_send_icr(dest_apic_id, (uint32_t)vector | LAPIC_ICR_DELIVERY_SIPI);
    irq_restore(flags);
}
